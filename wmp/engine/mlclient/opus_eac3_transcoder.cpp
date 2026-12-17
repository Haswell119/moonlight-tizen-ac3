#include <atomic>
#include <cerrno>
extern "C" {
#include <libavfilter/avfilter.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
}
#ifdef MOONLIGHT_UPMIX_TESTING
static std::atomic<bool> s_testFailGraphConfig{false};
static std::atomic<int> s_testGraphConfigAvError{0};
static int TestAvfilterGraphConfig(AVFilterGraph* graph, AVDictionary** options);
#define avfilter_graph_config TestAvfilterGraphConfig
#endif
#include "opus_eac3_transcoder.hpp"
#ifdef MOONLIGHT_UPMIX_TESTING
#undef avfilter_graph_config
#endif
#include "surround_upmix.hpp"
#include <new>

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

// The FIFO is allocated once in Initialize() with room for the largest
// upmix staging window plus an encoder frame. Never resize it on the audio
// thread: av_audio_fifo_realloc() may also shrink it to the requested size.
static int WriteAudioFifoFrame(AVAudioFifo* fifo, AVFrame* frame, int samples) {
  if (samples <= 0) return 0;
  if (!fifo || !frame || !frame->extended_data ||
      av_audio_fifo_space(fifo) < samples) return -1;
  const int written = av_audio_fifo_write(
    fifo, reinterpret_cast<void**>(frame->extended_data), samples);
  return written == samples ? written : -1;
}

static bool WriteUpmixFifoFrame(AVAudioFifo* fifo, AVFrame* frame, int samples) {
  return samples <= 0 || WriteAudioFifoFrame(fifo, frame, samples) == samples;
}

OpusDolbyTranscoder::~OpusDolbyTranscoder() {
  Cleanup();
}

void OpusDolbyTranscoder::SetUpmixEnabled(bool enabled) {
  if (enabled && m_UpmixFailed.load(std::memory_order_acquire)) return;
  m_UpmixEnabled.store(enabled && m_Channels > 2, std::memory_order_release);
}

bool OpusDolbyTranscoder::Initialize(
  const void* opusConfiguration,
  int outputChannels,
  bool useBackSurround,
  bool eac3
) {
  Cleanup();
  m_UpmixFilter.ResetFailureDiagnostic();

  const auto* opusConfig =
    static_cast<const OPUS_MULTISTREAM_CONFIGURATION*>(opusConfiguration);
  if (opusConfig == nullptr ||
      (opusConfig->channelCount != 2 && opusConfig->channelCount != 6 && opusConfig->channelCount != 8) ||
      opusConfig->channelCount != outputChannels ||
      (outputChannels != 2 && outputChannels != 6 && outputChannels != 8) ||
      (outputChannels == 8 && !eac3) ||
      opusConfig->streams <= 0 ||
      opusConfig->coupledStreams < 0 ||
      opusConfig->coupledStreams > opusConfig->streams ||
      opusConfig->streams + opusConfig->coupledStreams > 255) {
    return false;
  }

  m_Channels = outputChannels;
  m_ChannelLayout = outputChannels == 2 ? AV_CH_LAYOUT_STEREO :
    (outputChannels == 8 ? AV_CH_LAYOUT_7POINT1 :
      (useBackSurround ? AV_CH_LAYOUT_5POINT1_BACK : AV_CH_LAYOUT_5POINT1));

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
  const int extradataSize = outputChannels == 2 ? 19 : 21 + outputChannels;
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
  head[9] = static_cast<uint8_t>(opusConfig->channelCount);
  head[10] = 0; // Pre-skip: RTP packets begin at the decoded stream start.
  head[11] = 0;
  head[12] = 0x80; // 48000 Hz, little-endian input sample rate.
  head[13] = 0xBB;
  head[14] = 0;
  head[15] = 0;
  head[16] = 0; // Output gain.
  head[17] = 0;
  head[18] = outputChannels == 2 ? 0 : 255;
  if (outputChannels > 2) {
    head[19] = static_cast<uint8_t>(opusConfig->streams);
    head[20] = static_cast<uint8_t>(opusConfig->coupledStreams);
    for (int i = 0; i < outputChannels; ++i) {
      head[21 + i] = opusConfig->mapping[i];
    }
  }

  m_DecoderContext->thread_count = 1;
  m_DecoderContext->sample_rate = 48000;
  if (avcodec_open2(m_DecoderContext, decoder, nullptr) < 0) {
    Cleanup();
    return false;
  }

  if (outputChannels == 6 && m_ChannelLayout != AV_CH_LAYOUT_5POINT1_BACK) {
    AVChannelLayout outputLayout = {};
    AVChannelLayout inputLayout = {};
    int layoutResult = av_channel_layout_from_mask(&outputLayout, m_ChannelLayout);
    if (layoutResult >= 0) {
      layoutResult = av_channel_layout_from_mask(&inputLayout, AV_CH_LAYOUT_5POINT1_BACK);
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

  // Reserve the complete worst-case transaction before entering Transcode():
  // residual FIFO (< one encoder frame) + maximum bypass staging + one packet.
  // The audio thread must never resize this FIFO.
  const int64_t fifoCapacity64 = outputChannels > 2
    ? std::max<int64_t>(
        static_cast<int64_t>(m_EncoderContext->frame_size) * 2,
        static_cast<int64_t>(m_EncoderContext->frame_size - 1) + 6336 + 5760)
    : static_cast<int64_t>(m_EncoderContext->frame_size) * 2;
  if (fifoCapacity64 <= 0 ||
      fifoCapacity64 > std::numeric_limits<int>::max()) {
    Cleanup();
    return false;
  }
  const int fifoCapacity = static_cast<int>(fifoCapacity64);
  m_AudioFifo = av_audio_fifo_alloc(
    m_EncoderContext->sample_fmt,
    outputChannels,
    fifoCapacity);
  if (m_AudioFifo == nullptr) {
    Cleanup();
    return false;
  }

  m_NextEncoderPts = 0;
  PrepareUpmixStaging();
  return true;
}


bool OpusDolbyTranscoder::PublishUpmixFailure(int code, int stage, int avError) {
  int expected = 0;
  if (!m_UpmixFailureCode.compare_exchange_strong(expected, code,
        std::memory_order_relaxed, std::memory_order_relaxed)) return false;
  m_UpmixFailureStage.store(stage, std::memory_order_relaxed);
  m_UpmixFailureAvError.store(avError, std::memory_order_relaxed);
  m_UpmixFailureCount.fetch_add(1, std::memory_order_relaxed);
  m_UpmixFailed.store(true, std::memory_order_release);
  return true;
}

void OpusDolbyTranscoder::MarkUpmixFailed(int code, int stage, int avError) {
  if (!PublishUpmixFailure(code, stage, avError)) return;
  m_UpmixEnabled.store(false, std::memory_order_release);
  m_UpmixFilter.Cleanup();
  m_UpmixStagedSamples = 0;
}

bool OpusDolbyTranscoder::PrepareUpmixStaging() {
  if (m_Channels <= 2) return true;
  m_MaxPacketFrames = 1;
  m_MaxPacketSamples = 5760;
  m_UpmixStagingFrame = av_frame_alloc();
  m_BypassStagingFrame = av_frame_alloc();
  if (!m_UpmixStagingFrame || !m_BypassStagingFrame) {
    MarkUpmixFailed(1, SurroundUpmixStages::TranscoderStagingAllocate, 0);
    av_frame_free(&m_UpmixStagingFrame);
    av_frame_free(&m_BypassStagingFrame);
    return false;
  }
  AVFrame* frames[] = {m_UpmixStagingFrame, m_BypassStagingFrame};
  for (AVFrame* frame : frames) {
    frame->format = AV_SAMPLE_FMT_FLTP;
    frame->sample_rate = 48000;
    frame->nb_samples = 6336;
    if (av_channel_layout_from_mask(&frame->ch_layout, m_ChannelLayout) < 0 ||
        av_frame_get_buffer(frame, 0) < 0) {
      MarkUpmixFailed(1, SurroundUpmixStages::TranscoderStagingAllocate, 0);
      av_frame_free(&m_UpmixStagingFrame);
      av_frame_free(&m_BypassStagingFrame);
      return false;
    }
  }
  return true;
}

bool OpusDolbyTranscoder::EnsureBypassShadow() {
#ifdef MOONLIGHT_UPMIX_TESTING
  s_TestEnsureBypassShadowCalls.fetch_add(1, std::memory_order_relaxed);
  if (SurroundUpmixFilter::ShouldInjectTestFailure(
        SurroundUpmixFilter::TestFailBypassShadow)) return false;
#endif
  if (m_BypassShadowPrepared) return true;
  if (!m_Resampler) {
    m_BypassShadowPrepared = true;
    return true;
  }
  if (swr_get_delay(m_Resampler, 48000) != 0) return false;

  AVChannelLayout outputLayout = {};
  AVChannelLayout inputLayout = {};
  int result = av_channel_layout_from_mask(&outputLayout, m_ChannelLayout);
  if (result >= 0)
    result = av_channel_layout_from_mask(&inputLayout, AV_CH_LAYOUT_5POINT1_BACK);
  if (result >= 0) {
    result = swr_alloc_set_opts2(&m_BypassResampler,
      &outputLayout, AV_SAMPLE_FMT_FLTP, 48000,
      &inputLayout, AV_SAMPLE_FMT_FLTP, 48000, 0, nullptr);
  }
  av_channel_layout_uninit(&outputLayout);
  av_channel_layout_uninit(&inputLayout);
  if (result < 0 || !m_BypassResampler || swr_init(m_BypassResampler) < 0) {
    swr_free(&m_BypassResampler);
    return false;
  }
  m_BypassShadowPrepared = true;
  return true;
}

bool OpusDolbyTranscoder::CanUpmixFrame(
  int currentFrames, int currentSamples, int nextSamples) const {
  return currentFrames < m_MaxPacketFrames && nextSamples > 0 &&
    currentSamples <= m_MaxPacketSamples - nextSamples;
}

bool OpusDolbyTranscoder::AppendBypassFrame(const AVFrame* frame) {
#ifdef MOONLIGHT_UPMIX_TESTING
  s_TestAppendBypassCalls.fetch_add(1, std::memory_order_relaxed);
#endif
  if (!m_BypassStagingFrame || !frame || frame->nb_samples <= 0) return false;
  const int capacity = m_BypassResampler
    ? swr_get_out_samples(m_BypassResampler, frame->nb_samples) : frame->nb_samples;
  if (capacity <= 0) return false;
  if (m_BypassStagedSamples < 0 || m_BypassStagedSamples > 6336 ||
      capacity > 6336 - m_BypassStagedSamples) {
    m_BypassStagingOverflow = true;
    return false;
  }
  if (m_BypassResampler) {
    uint8_t* output[8] = {};
    for (int channel = 0; channel < m_Channels; ++channel) {
      output[channel] = reinterpret_cast<uint8_t*>(
        m_BypassStagingFrame->extended_data[channel] +
        static_cast<size_t>(m_BypassStagedSamples) * sizeof(float));
    }
    const int converted = swr_convert(m_BypassResampler, output, capacity,
      const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
    if (converted <= 0 || converted > capacity) return false;
#ifdef MOONLIGHT_UPMIX_TESTING
    s_TestAppendBypassBytes.fetch_add(
      static_cast<uint64_t>(converted) * static_cast<uint64_t>(m_Channels) * sizeof(float),
      std::memory_order_relaxed);
    for (int channel = 0; channel < m_Channels; ++channel) {
      const uint8_t* bytes = m_BypassStagingFrame->extended_data[channel] +
        static_cast<size_t>(m_BypassStagedSamples) * sizeof(float);
      const size_t count = static_cast<size_t>(converted) * sizeof(float);
      for (size_t i = 0; i < count; ++i) {
        m_TestNormalBypassHash ^= bytes[i];
        m_TestNormalBypassHash *= 1099511628211ULL;
      }
      m_TestNormalBypassBytes += count;
    }
#endif
    m_BypassStagedSamples += converted;
  } else {
    for (int channel = 0; channel < m_Channels; ++channel) {
      std::memcpy(m_BypassStagingFrame->extended_data[channel] +
          static_cast<size_t>(m_BypassStagedSamples) * sizeof(float),
        frame->extended_data[channel],
        static_cast<size_t>(frame->nb_samples) * sizeof(float));
    }
#ifdef MOONLIGHT_UPMIX_TESTING
    s_TestAppendBypassBytes.fetch_add(
      static_cast<uint64_t>(frame->nb_samples) * static_cast<uint64_t>(m_Channels) * sizeof(float),
      std::memory_order_relaxed);
    for (int channel = 0; channel < m_Channels; ++channel) {
      const uint8_t* bytes = m_BypassStagingFrame->extended_data[channel] +
        static_cast<size_t>(m_BypassStagedSamples) * sizeof(float);
      const size_t count = static_cast<size_t>(frame->nb_samples) * sizeof(float);
      for (size_t i = 0; i < count; ++i) {
        m_TestNormalBypassHash ^= bytes[i];
        m_TestNormalBypassHash *= 1099511628211ULL;
      }
      m_TestNormalBypassBytes += count;
    }
#endif
    m_BypassStagedSamples += frame->nb_samples;
  }
  return true;
}

bool OpusDolbyTranscoder::AppendUpmixFrame(AVFrame* frame, int validSamples) {
#ifdef MOONLIGHT_UPMIX_TESTING
  if (SurroundUpmixFilter::ShouldInjectTestFailure(
        SurroundUpmixFilter::TestFailStagingBuffer)) return false;
#endif
  if (!m_UpmixStagingFrame || !frame || validSamples < 0) return false;
  if (validSamples == 0) return true;
  if (m_UpmixStagedSamples < 0 || m_UpmixStagedSamples > 6336 ||
      validSamples > 6336 - m_UpmixStagedSamples) return false;
  for (int channel = 0; channel < m_Channels; ++channel) {
    std::memcpy(m_UpmixStagingFrame->extended_data[channel] +
        static_cast<size_t>(m_UpmixStagedSamples) * sizeof(float),
      frame->extended_data[channel],
      static_cast<size_t>(validSamples) * sizeof(float));
  }
  m_UpmixStagedSamples += validSamples;
  return true;
}

bool OpusDolbyTranscoder::AppendNormalBypassFrame(AVFrame* frame) {
#ifdef MOONLIGHT_UPMIX_TESTING
  ++m_TestNormalBypassCalls;
  m_TestDirectBypassPendingSamples += static_cast<uint64_t>(m_BypassStagedSamples);
#endif
  auto writeDirect = [&]() {
#ifdef MOONLIGHT_UPMIX_TESTING
    for (int channel = 0; channel < m_Channels; ++channel) {
      const uint8_t* bytes = reinterpret_cast<const uint8_t*>(frame->extended_data[channel]);
      const size_t count = static_cast<size_t>(frame->nb_samples) * sizeof(float);
      for (size_t i = 0; i < count; ++i) {
        m_TestNormalBypassHash ^= bytes[i];
        m_TestNormalBypassHash *= 1099511628211ULL;
      }
      m_TestNormalBypassBytes += count;
    }
#endif
    return WriteUpmixFifoFrame(m_AudioFifo, frame, frame->nb_samples);
  };

  if (!m_BypassResampler && !m_Resampler) return writeDirect();
  if (!m_ResampledFrame) return false;

  while (true) {
    SwrContext* activeResampler = m_BypassResampler ? m_BypassResampler : m_Resampler;
    if (!activeResampler) return writeDirect();
    const bool usingShadow = m_BypassResampler != nullptr &&
      activeResampler == m_BypassResampler;
    const int maximumSamples = swr_get_out_samples(activeResampler, frame->nb_samples);
    if (maximumSamples <= 0) {
      if (usingShadow && m_Resampler) {
        // The shadow has failed; discard it and retry this untouched input
        // frame with the original context.
        swr_free(&m_BypassResampler);
        m_BypassShadowPrepared = false;
        continue;
      }
      return false;
    }

    av_frame_unref(m_ResampledFrame);
    m_ResampledFrame->format = AV_SAMPLE_FMT_FLTP;
    m_ResampledFrame->sample_rate = 48000;
    if (av_channel_layout_from_mask(&m_ResampledFrame->ch_layout, m_ChannelLayout) < 0)
      return false;
    m_ResampledFrame->nb_samples = maximumSamples;
    if (av_frame_get_buffer(m_ResampledFrame, 0) < 0) return false;
    const int converted = swr_convert(activeResampler, m_ResampledFrame->extended_data,
      maximumSamples, const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
    if (converted <= 0) {
      av_frame_unref(m_ResampledFrame);
      if (usingShadow && m_Resampler) {
        swr_free(&m_BypassResampler);
        m_BypassShadowPrepared = false;
        continue;
      }
      return false;
    }
    m_ResampledFrame->nb_samples = converted;
#ifdef MOONLIGHT_UPMIX_TESTING
    for (int channel = 0; channel < m_Channels; ++channel) {
      const uint8_t* bytes = reinterpret_cast<const uint8_t*>(m_ResampledFrame->extended_data[channel]);
      const size_t count = static_cast<size_t>(converted) * sizeof(float);
      for (size_t i = 0; i < count; ++i) {
        m_TestNormalBypassHash ^= bytes[i];
        m_TestNormalBypassHash *= 1099511628211ULL;
      }
      m_TestNormalBypassBytes += count;
    }
#endif
    const bool written = WriteUpmixFifoFrame(m_AudioFifo, m_ResampledFrame, converted);
    av_frame_unref(m_ResampledFrame);
    return written;
  }
}

int OpusDolbyTranscoder::CommitStagedFrame(AVFrame* frame, int samples) {
  return WriteAudioFifoFrame(m_AudioFifo, frame, samples);
}

bool OpusDolbyTranscoder::ConsumeBypassStaging(int samples) {
  if (samples < 0 || samples > m_BypassStagedSamples ||
      (samples > 0 && !m_BypassStagingFrame)) return false;
  if (samples == 0) return true;
  const int remaining = m_BypassStagedSamples - samples;
  for (int channel = 0; channel < m_Channels; ++channel) {
    float* plane = reinterpret_cast<float*>(
      m_BypassStagingFrame->extended_data[channel]);
    std::memmove(plane, plane + samples,
      static_cast<size_t>(remaining) * sizeof(float));
  }
  m_BypassStagedSamples = remaining;
  return true;
}

bool OpusDolbyTranscoder::CommitBypassStaging() {
  while (m_BypassStagedSamples > 0) {
    const int written = CommitStagedFrame(
      m_BypassStagingFrame, m_BypassStagedSamples);
    if (written <= 0 || !ConsumeBypassStaging(written)) return false;
  }
  return true;
}

bool OpusDolbyTranscoder::Transcode(
  const uint8_t* data,
  int size,
  std::vector<std::vector<uint8_t>>& encodedPackets,
  bool collectStats
) {
  const bool upmixEnabled = m_UpmixEnabled.load(std::memory_order_acquire);
  int exceptionStage = SurroundUpmixStages::TranscoderPacketInput;
  struct PacketGuard {
    AVPacket* packet;
    ~PacketGuard() { if (packet) av_packet_free(&packet); }
  };
  struct DecodedFrameGuard {
    AVFrame* frame;
    ~DecodedFrameGuard() { if (frame) av_frame_unref(frame); }
  } decodedFrameGuard{m_DecodedFrame};
  try {
#ifdef MOONLIGHT_UPMIX_TESTING
  m_TestLastTranscodeFailureStage = 0;
  m_TestLastFailureFifoSize = -1;
  m_TestLastFailureFifoSpace = -1;
  m_TestLastBypassStagedSamples = -1;
#endif
  encodedPackets.clear();
  const auto processingStart = collectStats
    ? std::chrono::steady_clock::now()
    : std::chrono::steady_clock::time_point{};
  if (m_DecoderContext == nullptr || m_EncoderContext == nullptr ||
      m_DecodedFrame == nullptr || m_AudioFifo == nullptr ||
      data == nullptr || size <= 0) {
    return false;
  }

  exceptionStage = SurroundUpmixStages::TranscoderPacketInput;
  PacketGuard inputPacket{av_packet_alloc()};
  if (inputPacket.packet == nullptr ||
      av_new_packet(inputPacket.packet, size) < 0) return false;
  std::memcpy(inputPacket.packet->data, data, static_cast<size_t>(size));

  exceptionStage = SurroundUpmixStages::TranscoderDecoderSend;
  const int sendResult = avcodec_send_packet(m_DecoderContext, inputPacket.packet);
  if (sendResult < 0) {
    return false;
  }

  bool filterRequested = false;
  if (upmixEnabled) {
    filterRequested = !m_UpmixFailed.load(std::memory_order_acquire) &&
      m_Channels > 2 && m_UpmixStagingFrame != nullptr &&
      m_BypassStagingFrame != nullptr;
  }
  bool flushRequested = !upmixEnabled &&
    !m_UpmixFailed.load(std::memory_order_acquire) && m_UpmixFilter.IsActive();
  bool useBypassStaging = filterRequested || flushRequested;
#ifdef MOONLIGHT_UPMIX_TESTING
  if (m_TestForceLegacyBypassStaging)
    useBypassStaging = m_BypassShadowPrepared;
#endif
  bool packetFailed = false;
  bool flushAttempted = false;
  int packetFrames = 0;
  int packetSamples = 0;
  m_UpmixStagedSamples = 0;
  m_BypassStagingOverflow = false;

  if (filterRequested || flushRequested) {
    if (EnsureBypassShadow()) {
      useBypassStaging = true;
    } else {
      MarkUpmixFailed(2, SurroundUpmixStages::TranscoderBypassShadow, 0); // Preserve the original SwrContext and bypass directly.
      swr_free(&m_BypassResampler);
      m_BypassShadowPrepared = false;
      if (!CommitBypassStaging()) return false;
      filterRequested = false;
      flushRequested = false;
      packetFailed = true;
      useBypassStaging = false;
    }
  }

  while (true) {
    exceptionStage = SurroundUpmixStages::TranscoderDecoderReceive;
    const int receiveResult = avcodec_receive_frame(m_DecoderContext, m_DecodedFrame);
    if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF) {
      break;
    }
    exceptionStage = SurroundUpmixStages::TranscoderDecodedFrameValidation;
    if (receiveResult < 0 ||
        m_DecodedFrame->format != AV_SAMPLE_FMT_FLTP ||
        m_DecodedFrame->ch_layout.nb_channels != m_Channels ||
        m_DecodedFrame->sample_rate != 48000 ||
        m_DecodedFrame->nb_samples <= 0) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }

    // Mapping family 255 preserves Moonlight's Opus channel order. Its 5.1 mapping
    // is back-surround ordered; swresample remaps it when side-surround is selected.
    const uint64_t inputLayout = m_Channels == 8 ? AV_CH_LAYOUT_7POINT1 :
      (m_Channels == 6 ? AV_CH_LAYOUT_5POINT1_BACK : AV_CH_LAYOUT_STEREO);
    exceptionStage = SurroundUpmixStages::TranscoderDecodedLayout;
    av_channel_layout_uninit(&m_DecodedFrame->ch_layout);
    if (av_channel_layout_from_mask(&m_DecodedFrame->ch_layout, inputLayout) < 0) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }

    if (useBypassStaging) {
      exceptionStage = SurroundUpmixStages::TranscoderBypassAppend;
      if (!AppendBypassFrame(m_DecodedFrame)) {
        const bool stagingOverflow = m_BypassStagingOverflow;
        if (stagingOverflow) {
          // The fixed staging bound was exceeded. Keep the healthy shadow
          // resampler, commit the retained prefix, then bypass this frame.
          MarkUpmixFailed(4, SurroundUpmixStages::TranscoderBypassAppend, 0);
        } else {
          // A shadow-resampler failure must not abort the stream. Its context
          // is discarded; the original resampler has remained untouched.
          MarkUpmixFailed(2, SurroundUpmixStages::TranscoderBypassAppend, 0);
          swr_free(&m_BypassResampler);
          m_BypassShadowPrepared = false;
        }
        packetFailed = true;
        filterRequested = false;
        flushRequested = false;
        if (!CommitBypassStaging()) {
          av_frame_unref(m_DecodedFrame);
          return false;
        }
        useBypassStaging = false;
        if (!AppendNormalBypassFrame(m_DecodedFrame)) {
          av_frame_unref(m_DecodedFrame);
          return false;
        }
        av_frame_unref(m_DecodedFrame);
        continue;
      }
    }

    if (filterRequested && !packetFailed) {
      if (!CanUpmixFrame(packetFrames, packetSamples, m_DecodedFrame->nb_samples)) {
        MarkUpmixFailed(3, SurroundUpmixStages::TranscoderUpmixPacketLimit, 0); // More than one AVFrame or more than 5760 samples.
        packetFailed = true;
        filterRequested = false;
      } else {
        ++packetFrames;
        packetSamples += m_DecodedFrame->nb_samples;
        m_UpmixFilter.SetOutputLayout(m_ChannelLayout);
        bool filtered = false;
        exceptionStage = SurroundUpmixStages::TranscoderUpmixProcess;
        try {
#ifdef MOONLIGHT_UPMIX_TESTING
          if (SurroundUpmixFilter::ShouldInjectTestFailure(
                SurroundUpmixFilter::TestFailTranscodeExceptionAfterBypassShadow))
            throw std::bad_alloc();
#endif
          filtered = m_UpmixFilter.Process(m_DecodedFrame,
            [&](AVFrame* upmixed, int validSamples) {
              return AppendUpmixFrame(upmixed, validSamples);
            });
        } catch (...) {
          MarkUpmixFailed(8, SurroundUpmixStages::TranscoderExceptionBypass, 0);
        }
        if (!filtered) {
          if (!m_UpmixFailed.load(std::memory_order_acquire))
            MarkUpmixFailed(6, m_UpmixFilter.GetFailureStage() != 0 ? m_UpmixFilter.GetFailureStage() : SurroundUpmixStages::TranscoderUpmixProcess, m_UpmixFilter.GetFailureAvError());
          packetFailed = true;
          filterRequested = false;
        }
      }
    } else if (flushRequested && !flushAttempted) {
      flushAttempted = true;
      exceptionStage = SurroundUpmixStages::TranscoderUpmixFlush;
      bool flushed = false;
      try {
        flushed = m_UpmixFilter.Flush([&](AVFrame* upmixed, int validSamples) {
          return AppendUpmixFrame(upmixed, validSamples);
        });
      } catch (...) {
        MarkUpmixFailed(8, SurroundUpmixStages::TranscoderExceptionBypass, 0);
      }
      if (!flushed) {
        MarkUpmixFailed(7, m_UpmixFilter.GetFailureStage() != 0 ? m_UpmixFilter.GetFailureStage() : SurroundUpmixStages::TranscoderUpmixFlush, m_UpmixFilter.GetFailureAvError());
        packetFailed = true;
        flushRequested = false;
      }
    }

    if (!useBypassStaging && !AppendNormalBypassFrame(m_DecodedFrame)) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }
    av_frame_unref(m_DecodedFrame);
  }

  if (useBypassStaging) {
    if ((filterRequested || (flushRequested && flushAttempted)) && !packetFailed) {
      exceptionStage = SurroundUpmixStages::TranscoderUpmixCommit;
      const int upmixSamples = m_UpmixStagedSamples;
      const int upmixWritten = CommitStagedFrame(m_UpmixStagingFrame, upmixSamples);
      if (upmixWritten > 0 && !ConsumeBypassStaging(upmixWritten))
        return false;
      if (upmixWritten != upmixSamples) {
        // A short/failed FIFO write is not a confirmed upmix transaction.
        // Retire only the prefix that really reached FIFO; preserve the rest
        // as original-channel bypass before latching FAILED.
        MarkUpmixFailed(9, SurroundUpmixStages::TranscoderUpmixCommit, 0);
        if (!CommitBypassStaging()) return false;
      } else if (flushRequested && flushAttempted) {
        // Flush drains the filter's retained samples. Any unmatched tail is
        // still original audio and must be committed after the confirmed prefix.
        if (!CommitBypassStaging()) return false;
      }
    } else if (!CommitBypassStaging()) {
#ifdef MOONLIGHT_UPMIX_TESTING
      m_TestLastTranscodeFailureStage = 13;
      m_TestLastFailureFifoSize = av_audio_fifo_size(m_AudioFifo);
      m_TestLastFailureFifoSpace = av_audio_fifo_space(m_AudioFifo);
      m_TestLastBypassStagedSamples = m_BypassStagedSamples;
#endif
      return false;
    }
  }

  while (av_audio_fifo_size(m_AudioFifo) >= m_EncoderContext->frame_size) {
    exceptionStage = SurroundUpmixStages::TranscoderEncoderLayout;
    av_frame_unref(m_EncodeFrame);
    m_EncodeFrame->format = m_EncoderContext->sample_fmt;
    m_EncodeFrame->sample_rate = m_EncoderContext->sample_rate;
    if (av_channel_layout_from_mask(&m_EncodeFrame->ch_layout, m_ChannelLayout) < 0) {
      return false;
    }
    m_EncodeFrame->nb_samples = m_EncoderContext->frame_size;
    m_EncodeFrame->pts = m_NextEncoderPts;
    exceptionStage = SurroundUpmixStages::TranscoderEncoderFrameBuffer;
    if (av_frame_get_buffer(m_EncodeFrame, 0) < 0) return false;
    exceptionStage = SurroundUpmixStages::TranscoderFifoRead;
    if (av_audio_fifo_read(
          m_AudioFifo,
          reinterpret_cast<void**>(m_EncodeFrame->extended_data),
          m_EncodeFrame->nb_samples) != m_EncodeFrame->nb_samples) return false;

#ifdef MOONLIGHT_UPMIX_TESTING
    if (SurroundUpmixFilter::ShouldInjectTestFailure(
          SurroundUpmixFilter::TestFailTranscodeExceptionAfterFifoRead))
      throw std::bad_alloc();
#endif
    exceptionStage = SurroundUpmixStages::TranscoderEncoderSend;
    const int encodeResult = avcodec_send_frame(m_EncoderContext, m_EncodeFrame);
    if (encodeResult < 0) {
      return false;
    }
    m_NextEncoderPts += m_EncodeFrame->nb_samples;

    exceptionStage = SurroundUpmixStages::TranscoderEncoderDrain;
    if (!DrainEncoder(encodedPackets)) {
      return false;
    }
  }

  if (collectStats) {
    const auto processingElapsed = std::chrono::steady_clock::now() - processingStart;
    const uint64_t processingTimeNs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(processingElapsed).count());
    m_ProcessingTimeNs.fetch_add(processingTimeNs, std::memory_order_relaxed);
    m_ProcessedPackets.fetch_add(1, std::memory_order_relaxed);
  }
  return true;
  } catch (const std::bad_alloc&) {
    if (upmixEnabled || m_UpmixFilter.IsActive() || m_BypassStagedSamples > 0)
      MarkUpmixFailed(8, exceptionStage != 0 ? exceptionStage : SurroundUpmixStages::TranscoderExceptionTerminal, 0);
    encodedPackets.clear();
    return false;
  } catch (...) {
    if (upmixEnabled || m_UpmixFilter.IsActive() || m_BypassStagedSamples > 0)
      MarkUpmixFailed(8, exceptionStage != 0 ? exceptionStage : SurroundUpmixStages::TranscoderExceptionTerminal, 0);
    encodedPackets.clear();
    return false;
  }
}

int OpusDolbyTranscoder::GetOutputFrameSamples() const {
  return m_EncoderContext != nullptr ? m_EncoderContext->frame_size : 0;
}

double OpusDolbyTranscoder::GetAverageProcessingLatencyMs() const {
  const uint64_t packetCount = m_ProcessedPackets.load(std::memory_order_relaxed);
  if (packetCount == 0) {
    return 0.0;
  }
  const uint64_t totalNs = m_ProcessingTimeNs.load(std::memory_order_relaxed);
  return static_cast<double>(totalNs) / static_cast<double>(packetCount) / 1000000.0;
}

int OpusDolbyTranscoder::GetUpmixFailureCode() const {
  if (!m_UpmixFailed.load(std::memory_order_acquire)) return 0;
  return m_UpmixFailureCode.load(std::memory_order_relaxed);
}

uint32_t OpusDolbyTranscoder::GetUpmixFailureCount() const {
  return m_UpmixFailureCount.load(std::memory_order_acquire);
}

void OpusDolbyTranscoder::GetUpmixFailureDiagnostic(
    int* failureCode, int* failureStage, int* failureAvError) const {
  const bool failed = m_UpmixFailed.load(std::memory_order_acquire);
  if (failureCode) *failureCode = failed
    ? m_UpmixFailureCode.load(std::memory_order_relaxed) : 0;
  if (failureStage) *failureStage = failed
    ? m_UpmixFailureStage.load(std::memory_order_relaxed) : 0;
  if (failureAvError) *failureAvError = failed
    ? m_UpmixFailureAvError.load(std::memory_order_relaxed) : 0;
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
  m_UpmixFilter.Cleanup();
  av_audio_fifo_free(m_AudioFifo);
  m_AudioFifo = nullptr;
  swr_free(&m_Resampler);
  swr_free(&m_BypassResampler);
  av_frame_free(&m_UpmixStagingFrame);
  av_frame_free(&m_BypassStagingFrame);
  av_packet_free(&m_EncodedPacket);
  av_frame_free(&m_EncodeFrame);
  av_frame_free(&m_ResampledFrame);
  av_frame_free(&m_DecodedFrame);
  avcodec_free_context(&m_EncoderContext);
  avcodec_free_context(&m_DecoderContext);
  m_ChannelLayout = 0;
  m_Channels = 0;
  m_NextEncoderPts = 0;
  m_UpmixEnabled.store(false, std::memory_order_relaxed);
  m_UpmixFailureCode.store(0, std::memory_order_relaxed);
  m_UpmixFailureStage.store(0, std::memory_order_relaxed);
  m_UpmixFailureAvError.store(0, std::memory_order_relaxed);
  m_UpmixFailureCount.store(0, std::memory_order_relaxed);
  m_UpmixFailed.store(false, std::memory_order_release);
  m_BypassShadowPrepared = false;
  m_BypassStagingOverflow = false;
  m_UpmixStagedSamples = m_BypassStagedSamples = 0;
  m_MaxPacketFrames = m_MaxPacketSamples = 0;
  m_ProcessingTimeNs.store(0, std::memory_order_relaxed);
  m_ProcessedPackets.store(0, std::memory_order_relaxed);
}


/* Native WMP C ABI. Allocate C++ state on demand: libmlengine is manually
 * mapped by the managed host, so do not rely on global C++ constructors. */
static OpusDolbyTranscoder* s_nativeTranscoder;
static std::vector<std::vector<uint8_t>>* s_nativeEncodedPackets;

#ifdef MOONLIGHT_UPMIX_TESTING
static int TestAvfilterGraphConfig(AVFilterGraph* graph, AVDictionary** options)
{
    if (s_testFailGraphConfig.exchange(false, std::memory_order_acq_rel)) {
        const int error = AVERROR(EINVAL);
        s_testGraphConfigAvError.store(error, std::memory_order_release);
        return error;
    }
    return avfilter_graph_config(graph, options);
}

extern "C" void opus_eac3_transcoder_test_fail_graph_config(void)
{
    s_testGraphConfigAvError.store(0, std::memory_order_relaxed);
    s_testFailGraphConfig.store(true, std::memory_order_release);
}

extern "C" int opus_eac3_transcoder_test_graph_config_error(void)
{
    return s_testGraphConfigAvError.load(std::memory_order_acquire);
}

extern "C" int opus_eac3_transcoder_test_last_failure_stage(void)
{
    return s_nativeTranscoder != nullptr
        ? s_nativeTranscoder->GetTestLastTranscodeFailureStage() : -1;
}

extern "C" void opus_eac3_transcoder_test_last_failure_details(
    int* fifoSize, int* fifoSpace, int* bypassSamples)
{
    if (s_nativeTranscoder != nullptr)
        s_nativeTranscoder->GetTestLastFailureDetails(fifoSize, fifoSpace, bypassSamples);
}
#endif

extern "C" int opus_eac3_transcoder_init(const void* opusConfiguration, int channels)
{
    opus_eac3_transcoder_cleanup();
    s_nativeTranscoder = new (std::nothrow) OpusDolbyTranscoder();
    s_nativeEncodedPackets = new (std::nothrow) std::vector<std::vector<uint8_t>>();
    if (s_nativeTranscoder == nullptr || s_nativeEncodedPackets == nullptr) {
        opus_eac3_transcoder_cleanup();
        return -1;
    }
    if (!s_nativeTranscoder->Initialize(opusConfiguration, channels, true, true)) {
        opus_eac3_transcoder_cleanup();
        return -1;
    }
    return 0;
}

extern "C" int opus_eac3_transcoder_set_upmix_enabled(int enabled)
{
    if (s_nativeTranscoder == nullptr) return -1;
    s_nativeTranscoder->SetUpmixEnabled(enabled != 0);
    return 0;
}

extern "C" int opus_eac3_transcoder_process(
    const uint8_t* data, int size, int collectStats,
    const uint8_t** packetData, int* packetSizes,
    int packetCapacity, int* packetCount)
{
    if (packetCount == nullptr || packetData == nullptr || packetSizes == nullptr ||
        packetCapacity <= 0 || s_nativeTranscoder == nullptr ||
        s_nativeEncodedPackets == nullptr) {
        return -1;
    }
    *packetCount = 0;
    s_nativeEncodedPackets->clear();
    if (!s_nativeTranscoder->Transcode(data, size, *s_nativeEncodedPackets, collectStats != 0)) {
        return -1;
    }
    if (s_nativeEncodedPackets->size() > static_cast<size_t>(packetCapacity)) {
        s_nativeEncodedPackets->clear();
        return -1;
    }
    for (size_t i = 0; i < s_nativeEncodedPackets->size(); ++i) {
        packetData[i] = (*s_nativeEncodedPackets)[i].data();
        packetSizes[i] = static_cast<int>((*s_nativeEncodedPackets)[i].size());
    }
    *packetCount = static_cast<int>(s_nativeEncodedPackets->size());
    return 0;
}

extern "C" int opus_eac3_transcoder_frame_samples(void)
{
    return s_nativeTranscoder != nullptr
        ? s_nativeTranscoder->GetOutputFrameSamples() : 0;
}

extern "C" int opus_eac3_transcoder_get_upmix_failure(
    int* failureCode, uint32_t* failureCount)
{
    if (s_nativeTranscoder == nullptr || failureCode == nullptr || failureCount == nullptr)
        return -1;
    *failureCode = s_nativeTranscoder->GetUpmixFailureCode();
    *failureCount = s_nativeTranscoder->GetUpmixFailureCount();
    return 0;
}

extern "C" int opus_eac3_transcoder_get_upmix_failure_diagnostic(
    int* failureCode, int* failureStage, int* failureAvError)
{
    if (s_nativeTranscoder == nullptr || failureCode == nullptr ||
        failureStage == nullptr || failureAvError == nullptr) return -1;
    s_nativeTranscoder->GetUpmixFailureDiagnostic(
      failureCode, failureStage, failureAvError);
    return 0;
}

extern "C" uint32_t opus_eac3_transcoder_average_latency_us(void)
{
    if (s_nativeTranscoder == nullptr) return 0;
    const double milliseconds = s_nativeTranscoder->GetAverageProcessingLatencyMs();
    if (!(milliseconds > 0.0)) return 0;
    const double microseconds = milliseconds * 1000.0;
    return microseconds >= 4294967295.0 ? 0xffffffffu : static_cast<uint32_t>(microseconds + 0.5);
}

extern "C" void opus_eac3_transcoder_cleanup(void)
{
    if (s_nativeTranscoder != nullptr) {
        s_nativeTranscoder->Cleanup();
        delete s_nativeTranscoder;
        s_nativeTranscoder = nullptr;
    }
    if (s_nativeEncodedPackets != nullptr) {
        delete s_nativeEncodedPackets;
        s_nativeEncodedPackets = nullptr;
    }
}
