#include "dolby_decoder.hpp"
#include "surround_upmix.hpp"
#include "surround_upmix_mode.hpp"
#include "surround_upmix_matrix_avframe.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cerrno>
#include <cstring>

DolbySoftwareDecoder::~DolbySoftwareDecoder() {
  Cleanup();
}

void DolbySoftwareDecoder::SetUpmixEnabled(bool enabled) {
  const bool wasEnabled = m_UpmixEnabled.load(std::memory_order_acquire);
  if (enabled && !wasEnabled) {
    // Publish the reset before enabling so AudioRecv observes both atomics in order.
    m_MatrixResetRequested.store(true, std::memory_order_release);
  }
  m_UpmixEnabled.store(enabled, std::memory_order_release);
}

bool DolbySoftwareDecoder::InitializeOpus(
  int sampleRate, int inputChannels, int outputChannels, int streams,
  int coupledStreams, const uint8_t* mapping,
  DolbyOpusOutputLayout outputLayout
) {
  const bool upmixEnabled = m_UpmixEnabled.load(std::memory_order_acquire);
  Cleanup();
  m_UpmixEnabled.store(upmixEnabled, std::memory_order_release);
  if ((inputChannels != 2 && inputChannels != 6 && inputChannels != 8) ||
      (outputChannels != 2 && outputChannels != 3 && outputChannels != 4 &&
       outputChannels != 6 && outputChannels != 8) ||
      sampleRate <= 0 || streams <= 0 || coupledStreams < 0 ||
      coupledStreams > streams || streams + coupledStreams > 255 ||
      (inputChannels > 2 && mapping == nullptr)) return false;

  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  if (!codec) return false;
  m_CodecContext = avcodec_alloc_context3(codec);
  m_Frame = av_frame_alloc();
  if (!m_CodecContext || !m_Frame) { Cleanup(); return false; }

  const int extraSize = inputChannels == 2 ? 19 : 21 + inputChannels;
  m_CodecContext->extradata = static_cast<uint8_t*>(
    av_mallocz(static_cast<size_t>(extraSize) + AV_INPUT_BUFFER_PADDING_SIZE));
  if (!m_CodecContext->extradata) { Cleanup(); return false; }
  m_CodecContext->extradata_size = extraSize;
  uint8_t* head = m_CodecContext->extradata;
  std::memcpy(head, "OpusHead", 8);
  head[8] = 1;
  head[9] = static_cast<uint8_t>(inputChannels);
  head[10] = head[11] = 0;
  head[12] = static_cast<uint8_t>(sampleRate & 0xff);
  head[13] = static_cast<uint8_t>((sampleRate >> 8) & 0xff);
  head[14] = static_cast<uint8_t>((sampleRate >> 16) & 0xff);
  head[15] = static_cast<uint8_t>((sampleRate >> 24) & 0xff);
  head[16] = head[17] = 0;
  head[18] = inputChannels == 2 ? 0 : 255;
  if (inputChannels > 2) {
    head[19] = static_cast<uint8_t>(streams);
    head[20] = static_cast<uint8_t>(coupledStreams);
    for (int i = 0; i < inputChannels; ++i) head[21 + i] = mapping[i];
  }

  m_CodecContext->thread_count = 1;
  m_CodecContext->sample_rate = sampleRate;
  if (avcodec_open2(m_CodecContext, codec, nullptr) < 0) { Cleanup(); return false; }

  m_OpusInputChannelLayout = inputChannels == 2 ? AV_CH_LAYOUT_STEREO :
    (inputChannels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1_BACK);

  switch (outputLayout) {
    case DolbyOpusOutputLayout::Stereo:
      m_OutputChannelLayout = AV_CH_LAYOUT_STEREO;
      break;
    case DolbyOpusOutputLayout::Surround:
      m_OutputChannelLayout = AV_CH_LAYOUT_SURROUND;
      break;
    case DolbyOpusOutputLayout::ThreeOne:
      m_OutputChannelLayout = AV_CH_LAYOUT_3POINT1;
      break;
    case DolbyOpusOutputLayout::FiveOne:
      m_OutputChannelLayout = AV_CH_LAYOUT_5POINT1;
      break;
    case DolbyOpusOutputLayout::FiveOneBack:
      m_OutputChannelLayout = AV_CH_LAYOUT_5POINT1_BACK;
      break;
    case DolbyOpusOutputLayout::SevenOne:
      m_OutputChannelLayout = AV_CH_LAYOUT_7POINT1;
      break;
    case DolbyOpusOutputLayout::Discrete:
      m_OutputChannelLayout = m_OpusInputChannelLayout;
      break;
  }

  m_OutputChannels = outputChannels;
  m_IsOpus = true;
  surround_matrix_init(&m_MatrixState, 48000);
  m_MatrixResetRequested.store(false, std::memory_order_relaxed);
  // The Opus input layout is only known from the decoded packet configuration.
  // Configure the resampler on the first decoded frame, not with an output-layout
  // scratch frame.
  return true;
}

bool DolbySoftwareDecoder::Initialize(bool eac3, int outputChannels, bool useBackSurround) {
  const bool upmixEnabled = m_UpmixEnabled.load(std::memory_order_acquire);
  Cleanup();
  m_UpmixEnabled.store(upmixEnabled, std::memory_order_release);

  if (outputChannels != 2 && outputChannels != 6 && outputChannels != 8) {
    return false;
  }

  const AVCodecID codecId = eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3;
  const AVCodec* codec = avcodec_find_decoder(codecId);
  if (codec == nullptr) {
    return false;
  }

  m_CodecContext = avcodec_alloc_context3(codec);
  m_Frame = av_frame_alloc();
  if (m_CodecContext == nullptr || m_Frame == nullptr) {
    Cleanup();
    return false;
  }

  // Keep decoding on the existing audio receive thread. This is a manual fallback path,
  // not a latency-sensitive hardware replacement.
  m_CodecContext->thread_count = 1;
  m_CodecContext->sample_rate = 48000;
  if (avcodec_open2(m_CodecContext, codec, nullptr) < 0) {
    Cleanup();
    return false;
  }

  m_OutputChannels = outputChannels;
  switch (outputChannels) {
    case 2:
      m_OutputChannelLayout = AV_CH_LAYOUT_STEREO;
      break;
    case 6:
      m_OutputChannelLayout = useBackSurround
        ? AV_CH_LAYOUT_5POINT1_BACK
        : AV_CH_LAYOUT_5POINT1;
      break;
    case 8:
      m_OutputChannelLayout = AV_CH_LAYOUT_7POINT1;
      break;
  }

  surround_matrix_init(&m_MatrixState, 48000);
  if (EnsureMatrixFrame()) ConfigureResampler(m_MatrixFrame);
  return true;
}

bool DolbySoftwareDecoder::EnsureMatrixFrame() {
  if (m_MatrixFrame != nullptr) return true;
  if (m_OutputChannels != 6 && m_OutputChannels != 8) return false;

  m_MatrixFrame = av_frame_alloc();
  if (m_MatrixFrame == nullptr) return false;
  m_MatrixFrame->format = AV_SAMPLE_FMT_FLTP;
  m_MatrixFrame->sample_rate = 48000;
  m_MatrixFrame->nb_samples = 8192;
  if (av_channel_layout_from_mask(&m_MatrixFrame->ch_layout,
        m_OutputChannelLayout) < 0 ||
      av_frame_get_buffer(m_MatrixFrame, 0) < 0) {
    av_frame_free(&m_MatrixFrame);
    return false;
  }
  return true;
}

bool DolbySoftwareDecoder::AppendUpmixedFrame(AVFrame* frame, int validSamples,
  std::vector<int16_t>& pcm, int& samplesPerChannel) {
  if (!ConfigureResampler(frame)) return false;
  const int capacity = swr_get_out_samples(m_Resampler, validSamples);
  if (capacity <= 0) return false;
  const size_t oldSize = pcm.size();
  pcm.resize(oldSize + static_cast<size_t>(capacity) * m_OutputChannels);
  uint8_t* output[] = { reinterpret_cast<uint8_t*>(pcm.data() + oldSize) };
  const int converted = swr_convert(m_Resampler, output, capacity,
    const_cast<const uint8_t**>(frame->extended_data), validSamples);
  if (converted < 0) return false;
  pcm.resize(oldSize + static_cast<size_t>(converted) * m_OutputChannels);
  samplesPerChannel += converted;
  return true;
}

bool DolbySoftwareDecoder::ConfigureResampler(const AVFrame* frame) {
  const int sampleRate = frame->sample_rate > 0
    ? frame->sample_rate
    : m_CodecContext->sample_rate;
  const int inputChannels = frame->ch_layout.nb_channels;
  if (sampleRate <= 0 || inputChannels <= 0) {
    return false;
  }

  AVChannelLayout inputLayout = {};
  AVChannelLayout outputLayout = {};
  int layoutResult = 0;
  if (frame->ch_layout.nb_channels > 0) {
    layoutResult = av_channel_layout_copy(&inputLayout, &frame->ch_layout);
  } else {
    av_channel_layout_default(&inputLayout, inputChannels);
  }
  if (layoutResult >= 0) {
    layoutResult = av_channel_layout_from_mask(&outputLayout, m_OutputChannelLayout);
  }
  if (layoutResult < 0) {
    av_channel_layout_uninit(&inputLayout);
    av_channel_layout_uninit(&outputLayout);
    return false;
  }

  const uint64_t inputChannelMask =
    inputLayout.order == AV_CHANNEL_ORDER_NATIVE ? inputLayout.u.mask : 0;
  const auto sampleFormat = static_cast<AVSampleFormat>(frame->format);
  const bool useUpmixMatrix = m_IsOpus &&
    m_UpmixEnabled.load(std::memory_order_acquire) &&
    ((inputChannels == 2 && (m_OutputChannels == 6 || m_OutputChannels == 8)) ||
     (inputChannels == 6 && m_OutputChannels == 8));
  if (m_Resampler != nullptr &&
      m_InputChannels == inputChannels &&
      m_InputSampleRate == sampleRate &&
      m_InputSampleFormat == frame->format &&
      m_InputChannelLayout == inputChannelMask &&
      m_ResamplerUpmixMatrixEnabled == useUpmixMatrix) {
    av_channel_layout_uninit(&inputLayout);
    av_channel_layout_uninit(&outputLayout);
    return true;
  }

  swr_free(&m_Resampler);
  const int allocResult = swr_alloc_set_opts2(
    &m_Resampler,
    &outputLayout,
    AV_SAMPLE_FMT_S16,
    48000,
    &inputLayout,
    sampleFormat,
    sampleRate,
    0,
    nullptr
  );
  av_channel_layout_uninit(&inputLayout);
  av_channel_layout_uninit(&outputLayout);
  if (allocResult < 0 || m_Resampler == nullptr) {
    swr_free(&m_Resampler);
    return false;
  }

  // libswresample performs the channel conversion for the Opus -> PCM route.
  // Its default matrix handles ordinary layout remapping and downmixing. For
  // explicit surround upmix requests, provide the same speaker-aware routing
  // here rather than sending Opus through the separate AVFilter/matrix path.
  if (useUpmixMatrix) {
    double matrix[8 * 8] = {};
    if (inputChannels == 2) {
      // Input order: FL, FR. Output order follows m_OutputChannelLayout.
      matrix[0 * inputChannels + 0] = 1.0;
      matrix[1 * inputChannels + 1] = 1.0;
      matrix[2 * inputChannels + 0] = 0.3535533905932738;
      matrix[2 * inputChannels + 1] = 0.3535533905932738;
      matrix[4 * inputChannels + 0] = 0.5;
      matrix[4 * inputChannels + 1] = -0.5;
      matrix[5 * inputChannels + 0] = 0.5;
      matrix[5 * inputChannels + 1] = -0.5;
      if (m_OutputChannels == 8) {
        matrix[6 * inputChannels + 0] = 0.5;
        matrix[6 * inputChannels + 1] = -0.5;
        matrix[7 * inputChannels + 0] = 0.5;
        matrix[7 * inputChannels + 1] = -0.5;
      }
    } else {
      // Expand 5.1 Back to 7.1 by retaining the original six channels and
      // duplicating the back pair into the additional side pair.
      for (int channel = 0; channel < inputChannels; ++channel) {
        matrix[channel * inputChannels + channel] = 1.0;
      }
      matrix[6 * inputChannels + 4] = 1.0;
      matrix[7 * inputChannels + 5] = 1.0;
    }
    if (swr_set_matrix(m_Resampler, matrix, inputChannels) < 0) {
      swr_free(&m_Resampler);
      return false;
    }
  }

  if (swr_init(m_Resampler) < 0) {
    swr_free(&m_Resampler);
    return false;
  }

  m_InputChannels = inputChannels;
  m_InputSampleRate = sampleRate;
  m_InputSampleFormat = frame->format;
  m_InputChannelLayout = inputChannelMask;
  m_ResamplerUpmixMatrixEnabled = useUpmixMatrix;
  return true;
}

bool DolbySoftwareDecoder::Decode(
  const uint8_t* data,
  int size,
  std::vector<int16_t>& pcm,
  int& samplesPerChannel
) {
  pcm.clear();
  samplesPerChannel = 0;
  if (m_CodecContext == nullptr || m_Frame == nullptr || data == nullptr || size <= 0) {
    return false;
  }

  AVPacket* packet = av_packet_alloc();
  if (packet == nullptr || av_new_packet(packet, size) < 0) {
    av_packet_free(&packet);
    return false;
  }
  std::memcpy(packet->data, data, static_cast<size_t>(size));

  const int sendResult = avcodec_send_packet(m_CodecContext, packet);
  av_packet_free(&packet);
  if (sendResult < 0) {
    return false;
  }

  while (true) {
    const int receiveResult = avcodec_receive_frame(m_CodecContext, m_Frame);
    if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF) {
      break;
    }
    if (receiveResult < 0) {
      av_frame_unref(m_Frame);
      return false;
    }
    if (m_IsOpus) {
      av_channel_layout_uninit(&m_Frame->ch_layout);
      if (av_channel_layout_from_mask(&m_Frame->ch_layout, m_OpusInputChannelLayout) < 0) {
        av_frame_unref(m_Frame);
        return false;
      }
    }

    if (!m_IsOpus && m_UpmixEnabled.load(std::memory_order_acquire) &&
        (m_OutputChannels == 6 || m_OutputChannels == 8)) {
#if MOONLIGHT_SURROUND_UPMIX_USE_MATRIX
      if (m_MatrixResetRequested.exchange(false, std::memory_order_acq_rel)) {
        surround_matrix_init(&m_MatrixState, 48000);
      }
      if (!EnsureMatrixFrame() ||
          !ApplySurroundUpmixMatrix(&m_MatrixState, m_Frame, m_MatrixFrame,
            m_OutputChannelLayout) ||
          !AppendUpmixedFrame(m_MatrixFrame, m_Frame->nb_samples,
            pcm, samplesPerChannel)) {
        av_frame_unref(m_Frame);
        return false;
      }
#else
      m_UpmixFilter.SetOutputLayout(m_OutputChannelLayout);
      if (!m_UpmixFilter.Process(m_Frame, [&](AVFrame* upmixed, int validSamples) {
            return AppendUpmixedFrame(upmixed, validSamples, pcm, samplesPerChannel);
          })) {
        av_frame_unref(m_Frame);
        return false;
      }
#endif
      av_frame_unref(m_Frame);
      continue;
    }

#if MOONLIGHT_SURROUND_UPMIX_USE_MATRIX
    if (!ConfigureResampler(m_Frame)) {
#else
    if (!m_UpmixFilter.Flush([&](AVFrame* upmixed, int validSamples) {
          return AppendUpmixedFrame(upmixed, validSamples, pcm, samplesPerChannel);
        }) || !ConfigureResampler(m_Frame)) {
#endif
      av_frame_unref(m_Frame);
      return false;
    }

    const int maximumSamples = swr_get_out_samples(m_Resampler, m_Frame->nb_samples);
    if (maximumSamples < 0) {
      av_frame_unref(m_Frame);
      return false;
    }

    const size_t oldSize = pcm.size();
    pcm.resize(oldSize + static_cast<size_t>(maximumSamples) * m_OutputChannels);
    uint8_t* output[] = {
      reinterpret_cast<uint8_t*>(pcm.data() + oldSize)
    };
    const int convertedSamples = swr_convert(
      m_Resampler,
      output,
      maximumSamples,
      const_cast<const uint8_t**>(m_Frame->extended_data),
      m_Frame->nb_samples
    );
    av_frame_unref(m_Frame);

    if (convertedSamples < 0) {
      pcm.resize(oldSize);
      return false;
    }

    pcm.resize(oldSize + static_cast<size_t>(convertedSamples) * m_OutputChannels);
    samplesPerChannel += convertedSamples;
  }

  // A valid Opus packet may produce no output yet while the surround filter
  // accumulates its first 512-sample processing hop. The caller handles empty PCM.
  return true;
}

void DolbySoftwareDecoder::Cleanup() {
  m_UpmixEnabled.store(false, std::memory_order_release);
  m_UpmixFilter.Cleanup();
  av_frame_free(&m_MatrixFrame);
  swr_free(&m_Resampler);
  av_frame_free(&m_Frame);
  avcodec_free_context(&m_CodecContext);
  m_OutputChannels = 0;
  m_InputChannels = 0;
  m_InputSampleRate = 0;
  m_InputSampleFormat = -1;
  m_InputChannelLayout = 0;
  m_ResamplerUpmixMatrixEnabled = false;
  m_OutputChannelLayout = 0;
  m_OpusInputChannelLayout = 0;
  m_IsOpus = false;
}
