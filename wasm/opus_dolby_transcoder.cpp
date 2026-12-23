#include "opus_dolby_transcoder.hpp"
#include "surround_upmix.hpp"
#include "surround_upmix_mode.hpp"
#include "surround_upmix_matrix_avframe.hpp"

extern "C" {
#include "Limelight.h"
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <chrono>
#include <cstring>
#include <limits>

static bool WriteUpmixFifoFrame(AVAudioFifo* fifo, AVFrame* frame, int samples) {
  if (samples <= 0) return true;
  return av_audio_fifo_realloc(fifo, av_audio_fifo_size(fifo) + samples) >= 0 &&
    av_audio_fifo_write(fifo, reinterpret_cast<void**>(frame->extended_data), samples) == samples;
}

OpusDolbyTranscoder::~OpusDolbyTranscoder() {
  Cleanup();
}

void OpusDolbyTranscoder::SetUpmixEnabled(bool enabled) {
  const bool wasEnabled = m_UpmixEnabled.load(std::memory_order_acquire);
  if (enabled && !wasEnabled) {
    // Publish the reset before enabling so AudioRecv observes both atomics in order.
    m_MatrixResetRequested.store(true, std::memory_order_release);
  }
  m_UpmixEnabled.store(enabled, std::memory_order_release);
}

bool OpusDolbyTranscoder::Initialize(
  const void* opusConfiguration,
  int outputChannels,
  bool useBackSurround,
  bool eac3
) {
  Cleanup();

  const auto* opusConfig =
    static_cast<const OPUS_MULTISTREAM_CONFIGURATION*>(opusConfiguration);
  if (opusConfig == nullptr ||
      (opusConfig->channelCount != 2 && opusConfig->channelCount != 6 && opusConfig->channelCount != 8) ||
      (outputChannels != 2 && outputChannels != 6) ||
      (eac3 && outputChannels > 6) ||
      outputChannels > opusConfig->channelCount ||
      opusConfig->streams <= 0 ||
      opusConfig->coupledStreams < 0 ||
      opusConfig->coupledStreams > opusConfig->streams ||
      opusConfig->streams + opusConfig->coupledStreams > 255) {
    return false;
  }

  // The Opus decoder follows the negotiated input stream layout. Dolby encoders
  // are configured independently: the E-AC-3 path is limited to stereo or 5.1,
  // so an unexpected 7.1 Opus stream is downmixed before encoding.
  m_InputChannels = opusConfig->channelCount;
  m_InputChannelLayout = m_InputChannels == 2 ? AV_CH_LAYOUT_STEREO :
    (m_InputChannels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1_BACK);
  m_Channels = outputChannels;
  m_ChannelLayout = outputChannels == 2 ? AV_CH_LAYOUT_STEREO :
    (useBackSurround ? AV_CH_LAYOUT_5POINT1_BACK : AV_CH_LAYOUT_5POINT1);

  const AVCodec* decoder = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  const AVCodec* encoder = avcodec_find_encoder(eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3);
  if (decoder == nullptr || encoder == nullptr) {
    Cleanup();
    return false;
  }

  m_DecoderContext = avcodec_alloc_context3(decoder);
  m_DecodedFrame = av_frame_alloc();
  if (m_DecoderContext == nullptr || m_DecodedFrame == nullptr) {
    Cleanup();
    return false;
  }

  // FFmpeg's Opus decoder needs an OpusHead for multistream input. Mapping family 255
  // preserves Moonlight's already-normalized channel order without a second reordering.
  const int extradataSize = m_InputChannels == 2 ? 19 : 21 + m_InputChannels;
  m_DecoderContext->extradata = static_cast<uint8_t*>(
    av_mallocz(static_cast<size_t>(extradataSize) + AV_INPUT_BUFFER_PADDING_SIZE));
  if (m_DecoderContext->extradata == nullptr) {
    Cleanup();
    return false;
  }
  m_DecoderContext->extradata_size = extradataSize;
  uint8_t* head = m_DecoderContext->extradata;
  std::memcpy(head, "OpusHead", 8);
  head[8] = 1;
  head[9] = static_cast<uint8_t>(m_InputChannels);
  head[10] = 0; // Pre-skip: RTP packets begin at the decoded stream start.
  head[11] = 0;
  head[12] = 0x80; // 48000 Hz, little-endian input sample rate.
  head[13] = 0xBB;
  head[14] = 0;
  head[15] = 0;
  head[16] = 0; // Output gain.
  head[17] = 0;
  head[18] = m_InputChannels == 2 ? 0 : 255;
  if (m_InputChannels > 2) {
    head[19] = static_cast<uint8_t>(opusConfig->streams);
    head[20] = static_cast<uint8_t>(opusConfig->coupledStreams);
    for (int i = 0; i < m_InputChannels; ++i) {
      head[21 + i] = opusConfig->mapping[i];
    }
  }

  m_DecoderContext->thread_count = 1;
  m_DecoderContext->sample_rate = 48000;
  if (avcodec_open2(m_DecoderContext, decoder, nullptr) < 0) {
    Cleanup();
    return false;
  }

  if (m_InputChannelLayout != m_ChannelLayout) {
    AVChannelLayout outputLayout = {};
    AVChannelLayout inputLayout = {};
    int layoutResult = av_channel_layout_from_mask(&outputLayout, m_ChannelLayout);
    if (layoutResult >= 0) {
      layoutResult = av_channel_layout_from_mask(&inputLayout, m_InputChannelLayout);
    }
    if (layoutResult >= 0) {
      layoutResult = swr_alloc_set_opts2(
        &m_Resampler,
        &outputLayout, AV_SAMPLE_FMT_FLTP, 48000,
        &inputLayout, AV_SAMPLE_FMT_FLTP, 48000,
        0, nullptr);
    }
    av_channel_layout_uninit(&outputLayout);
    av_channel_layout_uninit(&inputLayout);
    if (layoutResult < 0 || m_Resampler == nullptr || swr_init(m_Resampler) < 0) {
      Cleanup();
      return false;
    }
  }

  m_EncoderContext = avcodec_alloc_context3(encoder);
  m_EncodeFrame = av_frame_alloc();
  m_ResampledFrame = m_Resampler != nullptr ? av_frame_alloc() : nullptr;
  m_EncodedPacket = av_packet_alloc();
  if (m_EncoderContext == nullptr || m_EncodeFrame == nullptr ||
      (m_Resampler != nullptr && m_ResampledFrame == nullptr) ||
      m_EncodedPacket == nullptr) {
    Cleanup();
    return false;
  }

  m_EncoderContext->sample_fmt = AV_SAMPLE_FMT_FLTP;
  m_EncoderContext->sample_rate = 48000;
  if (av_channel_layout_from_mask(&m_EncoderContext->ch_layout, m_ChannelLayout) < 0) {
    Cleanup();
    return false;
  }
  m_EncoderContext->time_base = AVRational{1, 48000};
  // Use 640 kbps for both AC-3 and E-AC-3, regardless of whether the output
  // is stereo or 5.1. For E-AC-3 this selects six blocks per frame
  // (1536 samples / 32 ms at 48 kHz), reducing encoder and packet-delivery
  // frequency compared with the previous 6144 kbps / one-block configuration.
  m_EncoderContext->bit_rate = 640000;
  m_EncoderContext->thread_count = 1;
  if (avcodec_open2(m_EncoderContext, encoder, nullptr) < 0 ||
      m_EncoderContext->frame_size <= 0) {
    Cleanup();
    return false;
  }

  m_AudioFifo = av_audio_fifo_alloc(
    m_EncoderContext->sample_fmt,
    outputChannels,
    m_EncoderContext->frame_size * 2);
  if (m_AudioFifo == nullptr) {
    Cleanup();
    return false;
  }

  m_NextEncoderPts = 0;
  surround_matrix_init(&m_MatrixState, 48000);
  m_MatrixResetRequested.store(false, std::memory_order_relaxed);
  EnsureMatrixFrame();
  return true;
}

bool OpusDolbyTranscoder::EnsureMatrixFrame() {
  if (m_MatrixFrame != nullptr) return true;
  if (m_Channels != 6 && m_Channels != 8) return false;

  m_MatrixFrame = av_frame_alloc();
  if (m_MatrixFrame == nullptr) return false;
  m_MatrixFrame->format = AV_SAMPLE_FMT_FLTP;
  m_MatrixFrame->sample_rate = 48000;
  m_MatrixFrame->nb_samples = 8192;
  if (av_channel_layout_from_mask(&m_MatrixFrame->ch_layout, m_ChannelLayout) < 0 ||
      av_frame_get_buffer(m_MatrixFrame, 0) < 0) {
    av_frame_free(&m_MatrixFrame);
    return false;
  }
  return true;
}

bool OpusDolbyTranscoder::Transcode(
  const uint8_t* data,
  int size,
  std::vector<std::vector<uint8_t>>& encodedPackets,
  bool measurePerformance
) {
  encodedPackets.clear();
  const auto processingStart = measurePerformance
    ? std::chrono::steady_clock::now()
    : std::chrono::steady_clock::time_point{};
  if (m_DecoderContext == nullptr || m_EncoderContext == nullptr ||
      m_DecodedFrame == nullptr || m_AudioFifo == nullptr ||
      data == nullptr || size <= 0) {
    return false;
  }

  AVPacket* inputPacket = av_packet_alloc();
  if (inputPacket == nullptr || av_new_packet(inputPacket, size) < 0) {
    av_packet_free(&inputPacket);
    return false;
  }
  std::memcpy(inputPacket->data, data, static_cast<size_t>(size));

  const int sendResult = avcodec_send_packet(m_DecoderContext, inputPacket);
  av_packet_free(&inputPacket);
  if (sendResult < 0) {
    return false;
  }

  while (true) {
    const int receiveResult = avcodec_receive_frame(m_DecoderContext, m_DecodedFrame);
    if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF) {
      break;
    }
    if (receiveResult < 0 ||
        m_DecodedFrame->format != AV_SAMPLE_FMT_FLTP ||
        m_DecodedFrame->ch_layout.nb_channels != m_InputChannels ||
        m_DecodedFrame->sample_rate != 48000 ||
        m_DecodedFrame->nb_samples <= 0) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }

    // Mapping family 255 preserves Moonlight's Opus channel order. Its 5.1 mapping
    // is back-surround ordered; swresample remaps it when the selected Dolby layout
    // requests conventional side-surround channels.
    const uint64_t inputLayout = m_InputChannelLayout;
    av_channel_layout_uninit(&m_DecodedFrame->ch_layout);
    if (av_channel_layout_from_mask(&m_DecodedFrame->ch_layout, inputLayout) < 0) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }

    if (m_UpmixEnabled.load(std::memory_order_acquire) && m_Channels > 2) {
#if MOONLIGHT_SURROUND_UPMIX_USE_MATRIX
      if (m_MatrixResetRequested.exchange(false, std::memory_order_acq_rel)) {
        surround_matrix_init(&m_MatrixState, 48000);
      }
      if (!EnsureMatrixFrame() ||
          !ApplySurroundUpmixMatrix(&m_MatrixState, m_DecodedFrame,
            m_MatrixFrame, m_ChannelLayout) ||
          !WriteUpmixFifoFrame(m_AudioFifo, m_MatrixFrame,
            m_DecodedFrame->nb_samples)) {
        av_frame_unref(m_DecodedFrame);
        return false;
      }
#else
      m_UpmixFilter.SetOutputLayout(m_ChannelLayout);
      if (!m_UpmixFilter.Process(m_DecodedFrame, [&](AVFrame* upmixed, int validSamples) {
            return WriteUpmixFifoFrame(m_AudioFifo, upmixed, validSamples);
          })) {
        av_frame_unref(m_DecodedFrame);
        return false;
      }
#endif
      av_frame_unref(m_DecodedFrame);
      continue;
    }

#if !MOONLIGHT_SURROUND_UPMIX_USE_MATRIX
    if (!m_UpmixFilter.Flush([&](AVFrame* upmixed, int validSamples) {
          return WriteUpmixFifoFrame(m_AudioFifo, upmixed, validSamples);
        })) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }
#endif

    AVFrame* fifoFrame = m_DecodedFrame;
    if (m_Resampler != nullptr) {
      const int maximumSamples = swr_get_out_samples(m_Resampler, m_DecodedFrame->nb_samples);
      if (maximumSamples <= 0) {
        av_frame_unref(m_DecodedFrame);
        return false;
      }
      av_frame_unref(m_ResampledFrame);
      m_ResampledFrame->format = AV_SAMPLE_FMT_FLTP;
      m_ResampledFrame->sample_rate = 48000;
      if (av_channel_layout_from_mask(&m_ResampledFrame->ch_layout, m_ChannelLayout) < 0) {
        av_frame_unref(m_DecodedFrame);
        return false;
      }
      m_ResampledFrame->nb_samples = maximumSamples;
      if (av_frame_get_buffer(m_ResampledFrame, 0) < 0) {
        av_frame_unref(m_DecodedFrame);
        return false;
      }
      const int convertedSamples = swr_convert(
        m_Resampler,
        m_ResampledFrame->extended_data,
        maximumSamples,
        const_cast<const uint8_t**>(m_DecodedFrame->extended_data),
        m_DecodedFrame->nb_samples);
      if (convertedSamples <= 0) {
        av_frame_unref(m_ResampledFrame);
        av_frame_unref(m_DecodedFrame);
        return false;
      }
      m_ResampledFrame->nb_samples = convertedSamples;
      fifoFrame = m_ResampledFrame;
    }

    if (!WriteUpmixFifoFrame(m_AudioFifo, fifoFrame, fifoFrame->nb_samples)) {
      if (fifoFrame == m_ResampledFrame) {
        av_frame_unref(m_ResampledFrame);
      }
      av_frame_unref(m_DecodedFrame);
      return false;
    }
    if (fifoFrame == m_ResampledFrame) {
      av_frame_unref(m_ResampledFrame);
    }
    av_frame_unref(m_DecodedFrame);
  }

  while (av_audio_fifo_size(m_AudioFifo) >= m_EncoderContext->frame_size) {
    av_frame_unref(m_EncodeFrame);
    m_EncodeFrame->format = m_EncoderContext->sample_fmt;
    m_EncodeFrame->sample_rate = m_EncoderContext->sample_rate;
    if (av_channel_layout_from_mask(&m_EncodeFrame->ch_layout, m_ChannelLayout) < 0) {
      return false;
    }
    m_EncodeFrame->nb_samples = m_EncoderContext->frame_size;
    m_EncodeFrame->pts = m_NextEncoderPts;
    if (av_frame_get_buffer(m_EncodeFrame, 0) < 0 ||
        av_audio_fifo_read(
          m_AudioFifo,
          reinterpret_cast<void**>(m_EncodeFrame->extended_data),
          m_EncodeFrame->nb_samples) != m_EncodeFrame->nb_samples) {
      return false;
    }

    const int encodeResult = avcodec_send_frame(m_EncoderContext, m_EncodeFrame);
    if (encodeResult < 0) {
      return false;
    }
    m_NextEncoderPts += m_EncodeFrame->nb_samples;

    if (!DrainEncoder(encodedPackets)) {
      return false;
    }
  }

  if (measurePerformance) {
    const auto processingElapsed = std::chrono::steady_clock::now() - processingStart;
    const uint64_t processingTimeUs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(processingElapsed).count());
    const uint32_t boundedProcessingTimeUs = processingTimeUs > std::numeric_limits<uint32_t>::max()
      ? std::numeric_limits<uint32_t>::max()
      : static_cast<uint32_t>(processingTimeUs);
    SaturatingAtomicAdd(m_ProcessingTimeUs, boundedProcessingTimeUs);
    SaturatingAtomicAdd(m_ProcessedPackets, 1);
  }
  return true;
}

int OpusDolbyTranscoder::GetOutputFrameSamples() const {
  return m_EncoderContext != nullptr ? m_EncoderContext->frame_size : 0;
}

double OpusDolbyTranscoder::GetAverageProcessingLatencyMs() const {
  const uint32_t packetCount = m_ProcessedPackets.load(std::memory_order_relaxed);
  if (packetCount == 0) {
    return 0.0;
  }
  const uint32_t totalUs = m_ProcessingTimeUs.load(std::memory_order_relaxed);
  return static_cast<double>(totalUs) / static_cast<double>(packetCount) / 1000.0;
}


bool OpusDolbyTranscoder::DrainEncoder(
  std::vector<std::vector<uint8_t>>& encodedPackets
) {
  while (true) {
    const int result = avcodec_receive_packet(m_EncoderContext, m_EncodedPacket);
    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
      return true;
    }
    if (result < 0 || m_EncodedPacket->size <= 0) {
      av_packet_unref(m_EncodedPacket);
      return false;
    }

    encodedPackets.emplace_back(
      m_EncodedPacket->data,
      m_EncodedPacket->data + m_EncodedPacket->size);
    av_packet_unref(m_EncodedPacket);
  }
}

void OpusDolbyTranscoder::Cleanup() {
  m_UpmixEnabled.store(false, std::memory_order_release);
  m_UpmixFilter.Cleanup();
  av_frame_free(&m_MatrixFrame);
  av_audio_fifo_free(m_AudioFifo);
  m_AudioFifo = nullptr;
  swr_free(&m_Resampler);
  av_packet_free(&m_EncodedPacket);
  av_frame_free(&m_EncodeFrame);
  av_frame_free(&m_ResampledFrame);
  av_frame_free(&m_DecodedFrame);
  avcodec_free_context(&m_EncoderContext);
  avcodec_free_context(&m_DecoderContext);
  m_InputChannelLayout = 0;
  m_ChannelLayout = 0;
  m_InputChannels = 0;
  m_Channels = 0;
  m_NextEncoderPts = 0;
  m_ProcessingTimeUs.store(0, std::memory_order_relaxed);
  m_ProcessedPackets.store(0, std::memory_order_relaxed);
}
