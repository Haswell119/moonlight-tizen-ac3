#include "dolby_pcm_decoder.h"
#include "surround_upmix.hpp"
#include "Limelight.h"
#include <chrono>
#include <cstdint>
#include <limits>
#include <new>
#include <vector>
#include <atomic>
#include <cstring>
static void SaturatingAdd32(std::atomic<uint32_t>& counter, uint32_t increment) {
  uint32_t current = counter.load(std::memory_order_relaxed);
  while (current != std::numeric_limits<uint32_t>::max()) {
    const uint32_t remaining = std::numeric_limits<uint32_t>::max() - current;
    const uint32_t next = increment > remaining
      ? std::numeric_limits<uint32_t>::max()
      : current + increment;
    if (counter.compare_exchange_weak(
          current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
      return;
    }
  }
}

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

class DolbyPcmDecoder {
public:
  ~DolbyPcmDecoder() { Cleanup(); }

  void SetUpmixEnabled(bool enabled) {
    if (enabled && m_UpmixFailed.load(std::memory_order_acquire)) return;
    m_UpmixEnabled.store(enabled && m_Channels > 2, std::memory_order_release);
  }

  int UpmixFailureCode() const {
    if (!m_UpmixFailed.load(std::memory_order_acquire)) return kFailureNone;
    return m_UpmixFailureCode.load(std::memory_order_relaxed);
  }
  uint32_t UpmixFailureCount() const {
    return m_UpmixFailureCount.load(std::memory_order_acquire);
  }

  bool InitializeOpus(const OPUS_MULTISTREAM_CONFIGURATION* config, int channels) {
    return InitializeOpus(config, channels, 48000, true);
  }

  bool InitializeOpus(const OPUS_MULTISTREAM_CONFIGURATION* config, int channels,
                      int outputSampleRate, bool prepareUpmix) {
    Cleanup();
    if (!config || channels != config->channelCount ||
        (channels != 1 && channels != 2 && channels != 6 && channels != 8) ||
        outputSampleRate < 8000 || outputSampleRate > 192000 ||
        config->streams <= 0 || config->coupledStreams < 0 ||
        config->coupledStreams > config->streams ||
        config->streams + config->coupledStreams > 255) return false;
    const AVCodec* decoder = avcodec_find_decoder(AV_CODEC_ID_OPUS);
    if (!decoder) return false;
    m_Context = avcodec_alloc_context3(decoder);
    m_Frame = av_frame_alloc();
    if (!m_Context || !m_Frame) { Cleanup(); return false; }
    const int extraSize = channels <= 2 ? 19 : 21 + channels;
    m_Context->extradata = static_cast<uint8_t*>(
      av_mallocz(static_cast<size_t>(extraSize) + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!m_Context->extradata) { Cleanup(); return false; }
    m_Context->extradata_size = extraSize;
    uint8_t* head = m_Context->extradata;
    std::memcpy(head, "OpusHead", 8);
    head[8] = 1; head[9] = static_cast<uint8_t>(channels);
    head[10] = head[11] = 0;
    head[12] = 0x80; head[13] = 0xBB; head[14] = head[15] = 0;
    head[16] = head[17] = 0;
    head[18] = channels <= 2 ? 0 : 255;
    if (channels > 2) {
      head[19] = static_cast<uint8_t>(config->streams);
      head[20] = static_cast<uint8_t>(config->coupledStreams);
      for (int i = 0; i < channels; ++i) head[21 + i] = config->mapping[i];
    }
    m_Context->thread_count = 1;
    m_Context->sample_rate = 48000;
    m_Channels = channels;
    m_OutputSampleRate = outputSampleRate;
    m_OutputLayout = channels == 1 ? AV_CH_LAYOUT_MONO :
      (channels == 2 ? AV_CH_LAYOUT_STEREO :
       (channels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1));
    m_OpusInputLayout = channels == 1 ? AV_CH_LAYOUT_MONO :
      (channels == 2 ? AV_CH_LAYOUT_STEREO :
       (channels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1_BACK));
    if (avcodec_open2(m_Context, decoder, nullptr) < 0) { Cleanup(); return false; }
    m_IsOpus = true;
    if (prepareUpmix) PrepareUpmix();
    return true;
  }

  bool Initialize(bool eac3, int channels) {
    return Initialize(eac3, channels, 48000, true);
  }

  bool Initialize(bool eac3, int channels, int outputSampleRate, bool prepareUpmix) {
    Cleanup();
    if ((channels != 1 && channels != 2 && channels != 6 && channels != 8) ||
        outputSampleRate < 8000 || outputSampleRate > 192000) return false;
    const AVCodec* decoder = avcodec_find_decoder(eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3);
    if (!decoder) return false;
    m_Context = avcodec_alloc_context3(decoder);
    m_Frame = av_frame_alloc();
    if (!m_Context || !m_Frame) { Cleanup(); return false; }
    m_Context->thread_count = 1;
    m_Context->sample_rate = 48000;
    m_Channels = channels;
    m_OutputSampleRate = outputSampleRate;
    m_OutputLayout = channels == 1 ? AV_CH_LAYOUT_MONO :
      (channels == 2 ? AV_CH_LAYOUT_STEREO :
       (channels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1));
    if (avcodec_open2(m_Context, decoder, nullptr) < 0) { Cleanup(); return false; }
    if (prepareUpmix) PrepareUpmix();
    return true;
  }

  bool Decode(const uint8_t* data, int size, std::vector<int16_t>& pcm,
              int& samples, bool stats) {
    const bool upmixEnabled = m_UpmixEnabled.load(std::memory_order_acquire);
    pcm.clear();
    samples = 0;
    if (!m_Context || !m_Frame || !data || size <= 0) return false;
    const auto start = stats ? std::chrono::steady_clock::now() :
      std::chrono::steady_clock::time_point{};

    AVPacket* packet = av_packet_alloc();
    if (!packet || av_new_packet(packet, size) < 0) {
      av_packet_free(&packet);
      return false;
    }
    std::memcpy(packet->data, data, static_cast<size_t>(size));
    const int sent = avcodec_send_packet(m_Context, packet);
    av_packet_free(&packet);
    if (sent < 0) return false;

    bool filterRequested = false;
    if (upmixEnabled) {
      filterRequested = !m_UpmixFailed.load(std::memory_order_acquire) &&
        m_UpmixResampler != nullptr && m_Channels > 2;
    }
    bool flushRequested = !upmixEnabled && !m_UpmixFailed.load(std::memory_order_acquire) &&
      m_UpmixFilter.IsActive();
    bool useBypassShadow = m_BypassResampler != nullptr;
    bool packetFailed = false;
    bool flushAttempted = false;
    int packetFrames = 0;
    int packetSamples = 0;
    m_BypassStagingOverflow = false;
    m_UpmixStagedSamples = 0;
    m_BypassStagedSamples = 0;

    for (;;) {
      const int received = avcodec_receive_frame(m_Context, m_Frame);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) break;
      if (received < 0 || m_Frame->nb_samples <= 0) {
        av_frame_unref(m_Frame);
        return false;
      }
      if (m_IsOpus) {
        av_channel_layout_uninit(&m_Frame->ch_layout);
        if (av_channel_layout_from_mask(&m_Frame->ch_layout, m_OpusInputLayout) < 0) {
          av_frame_unref(m_Frame);
          return false;
        }
      }

      if ((filterRequested || flushRequested) && !useBypassShadow) {
        if (EnsureBypassShadow(m_Frame)) {
          useBypassShadow = true;
        } else {
          MarkUpmixFailed(kFailureResamplerShadow);
          filterRequested = false;
          flushRequested = false;
          packetFailed = true;
        }
      }

      if (useBypassShadow) {
        if (!AppendBypassStaging(m_Frame, m_Frame->nb_samples)) {
          if (!m_BypassStagingOverflow) {
            // A swresample failure is not recoverable by the optional filter.
            av_frame_unref(m_Frame);
            return false;
          }
          // The packet exceeded the fixed transaction buffer. The filter is
          // now permanently failed; commit the already converted prefix and
          // stream the remainder through the same bypass shadow in order.
          MarkUpmixFailed(kFailureBypassStaging);
          packetFailed = true;
          filterRequested = false;
          flushRequested = false;
          try {
            CommitStaging(m_BypassPcmStaging, m_BypassStagedSamples, pcm);
          } catch (...) {
            av_frame_unref(m_Frame);
            return false;
          }
          m_BypassStagedSamples = 0;
          useBypassShadow = false;
          if (!AppendPcm(m_Frame, m_Frame->nb_samples, pcm)) {
            av_frame_unref(m_Frame);
            return false;
          }
          av_frame_unref(m_Frame);
          continue;
        }
      }

      if (filterRequested && !packetFailed) {
        if (!CanUpmixFrame(packetFrames, packetSamples, m_Frame->nb_samples)) {
          MarkUpmixFailed(kFailurePacketCapacity);
          packetFailed = true;
          filterRequested = false;
        } else {
          ++packetFrames;
          packetSamples += m_Frame->nb_samples;
          m_UpmixFilter.SetOutputLayout(m_OutputLayout);
          bool processed = false;
          try {
            processed = m_UpmixFilter.Process(m_Frame,
              [&](AVFrame* upmixed, int validSamples) {
                return AppendUpmixStaging(upmixed, validSamples);
              });
          } catch (...) {
            processed = false;
            MarkUpmixFailed(kFailureException);
          }
          if (!processed) {
            MarkUpmixFailed(kFailureFilterProcess);
            packetFailed = true;
            filterRequested = false;
          }
        }
      } else if (flushRequested && !flushAttempted) {
        flushAttempted = true;
        bool flushed = false;
        try {
          flushed = m_UpmixFilter.Flush([&](AVFrame* upmixed, int validSamples) {
            return AppendUpmixStaging(upmixed, validSamples);
          });
        } catch (...) {
          flushed = false;
          MarkUpmixFailed(kFailureException);
        }
        if (!flushed) {
          MarkUpmixFailed(kFailureFilterFlush);
          packetFailed = true;
          flushRequested = false;
        }
      }

      if (!useBypassShadow) {
        if (!AppendPcm(m_Frame, m_Frame->nb_samples, pcm)) {
          av_frame_unref(m_Frame);
          return false;
        }
      }
      av_frame_unref(m_Frame);
    }

    try {
      if (useBypassShadow) {
        if (filterRequested && !packetFailed) {
          CommitStaging(m_UpmixPcmStaging, m_UpmixStagedSamples, pcm);
        } else if (flushRequested && flushAttempted && !packetFailed) {
          CommitStaging(m_UpmixPcmStaging, m_UpmixStagedSamples, pcm);
          CommitStaging(m_BypassPcmStaging, m_BypassStagedSamples, pcm);
        } else {
          CommitStaging(m_BypassPcmStaging, m_BypassStagedSamples, pcm);
        }
      }
    } catch (...) {
      return false;
    }

    if (m_Channels <= 0 ||
        pcm.size() % static_cast<size_t>(m_Channels) != 0) return false;
    samples = static_cast<int>(pcm.size() / static_cast<size_t>(m_Channels));
    if (stats) {
      const auto elapsed = std::chrono::steady_clock::now() - start;
      const uint64_t elapsedUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
      const uint32_t boundedElapsedUs = elapsedUs > std::numeric_limits<uint32_t>::max()
        ? std::numeric_limits<uint32_t>::max()
        : static_cast<uint32_t>(elapsedUs);
      SaturatingAdd32(m_TimeUs, boundedElapsedUs);
      SaturatingAdd32(m_Count, 1);
    }
    return true;
  }

  uint32_t AverageUs() const {
    const uint32_t count = m_Count.load(std::memory_order_relaxed);
    if (!count) return 0;
    return m_TimeUs.load(std::memory_order_relaxed) / count;
  }

  void Cleanup() {
    m_UpmixFilter.Cleanup();
    swr_free(&m_Resampler);
    swr_free(&m_BypassResampler);
    swr_free(&m_UpmixResampler);
    if (m_InputLayout) {
      av_channel_layout_uninit(m_InputLayout);
      av_freep(&m_InputLayout);
    }
    if (m_BypassInputLayout) {
      av_channel_layout_uninit(m_BypassInputLayout);
      av_freep(&m_BypassInputLayout);
    }
    av_frame_free(&m_Frame);
    avcodec_free_context(&m_Context);
    m_UpmixPcmStaging.clear();
    m_BypassPcmStaging.clear();
    m_UpmixStagedSamples = m_BypassStagedSamples = 0;
    m_MaxPacketFrames = m_MaxPacketSamples = 0;
    m_UpmixEnabled.store(false, std::memory_order_relaxed);
    m_UpmixFailureCode.store(kFailureNone, std::memory_order_relaxed);
    m_UpmixFailureCount.store(0, std::memory_order_relaxed);
    m_UpmixFailed.store(false, std::memory_order_release);
    m_Channels = 0;
    m_OutputSampleRate = 48000;
    m_InputFormat = m_BypassInputFormat = AV_SAMPLE_FMT_NONE;
    m_InputRate = m_BypassInputRate = 0;
    m_IsOpus = false;
    m_OpusInputLayout = 0;
    m_TimeUs.store(0, std::memory_order_relaxed);
    m_Count.store(0, std::memory_order_relaxed);
  }

private:
  static constexpr int kFailureNone = 0;
  static constexpr int kFailureAllocation = 1;
  static constexpr int kFailureResamplerShadow = 2;
  static constexpr int kFailurePacketCapacity = 3;
  static constexpr int kFailureBypassStaging = 4;
  static constexpr int kFailureUpmixStaging = 5;
  static constexpr int kFailureFilterProcess = 6;
  static constexpr int kFailureFilterFlush = 7;
  static constexpr int kFailureException = 8;

  bool CanUpmixFrame(int currentFrames, int currentSamples, int nextSamples) const {
    return currentFrames < m_MaxPacketFrames && nextSamples > 0 &&
      currentSamples <= m_MaxPacketSamples - nextSamples;
  }

  // Atomic-only publication path: the code CAS elects one writer, then the
  // release flag makes the already-published reason visible to readers.
  bool PublishUpmixFailure(int code) {
    int expected = kFailureNone;
    if (!m_UpmixFailureCode.compare_exchange_strong(expected, code,
          std::memory_order_relaxed, std::memory_order_relaxed)) return false;
    m_UpmixFailureCount.fetch_add(1, std::memory_order_relaxed);
    m_UpmixFailed.store(true, std::memory_order_release);
    return true;
  }

  void MarkUpmixFailed(int code) {
    if (!PublishUpmixFailure(code)) return;
    m_UpmixEnabled.store(false, std::memory_order_release);
    m_UpmixFilter.Cleanup();
    swr_free(&m_UpmixResampler);
    m_UpmixStagedSamples = 0;
  }

  void PrepareUpmix() {
    if (m_Channels <= 2) return;
    m_MaxPacketFrames = m_IsOpus ? 1 : 8;
    m_MaxPacketSamples = m_IsOpus ? 5760 : 2048;
    const size_t stagingSamples = static_cast<size_t>(m_MaxPacketSamples + 512 + 64);
    try {
      m_UpmixPcmStaging.resize(stagingSamples * static_cast<size_t>(m_Channels));
      m_BypassPcmStaging.resize(stagingSamples * static_cast<size_t>(m_Channels));
    } catch (...) {
      MarkUpmixFailed(kFailureAllocation);
      return;
    }

    AVChannelLayout layout = {};
    if (av_channel_layout_from_mask(&layout, m_OutputLayout) < 0) {
      MarkUpmixFailed(kFailureAllocation);
      return;
    }
    const int result = swr_alloc_set_opts2(&m_UpmixResampler,
      &layout, AV_SAMPLE_FMT_S16, 48000,
      &layout, AV_SAMPLE_FMT_FLTP, 48000, 0, nullptr);
    av_channel_layout_uninit(&layout);
    if (result < 0 || !m_UpmixResampler || swr_init(m_UpmixResampler) < 0) {
      MarkUpmixFailed(kFailureAllocation);
    }
  }

  bool ConfigureContext(SwrContext*& resampler,
      AVChannelLayout*& cachedLayout, AVSampleFormat& cachedFormat, int& cachedRate,
      const AVChannelLayout& input, AVSampleFormat format, int rate) {
    if (resampler && cachedLayout &&
        av_channel_layout_compare(cachedLayout, &input) == 0 &&
        cachedFormat == format && cachedRate == rate) return true;
    swr_free(&resampler);
    if (cachedLayout) {
      av_channel_layout_uninit(cachedLayout);
      av_freep(&cachedLayout);
    }
    AVChannelLayout output = {};
    if (av_channel_layout_from_mask(&output, m_OutputLayout) < 0) return false;
    const int result = swr_alloc_set_opts2(&resampler, &output, AV_SAMPLE_FMT_S16, m_OutputSampleRate,
      &input, format, rate, 0, nullptr);
    av_channel_layout_uninit(&output);
    if (result < 0 || !resampler || swr_init(resampler) < 0) {
      swr_free(&resampler);
      return false;
    }
    cachedLayout = static_cast<AVChannelLayout*>(av_mallocz(sizeof(AVChannelLayout)));
    if (!cachedLayout || av_channel_layout_copy(cachedLayout, &input) < 0) {
      if (cachedLayout) av_freep(&cachedLayout);
      swr_free(&resampler);
      return false;
    }
    cachedFormat = format;
    cachedRate = rate;
    return true;
  }

  bool EnsureBypassShadow(AVFrame* frame) {
    AVChannelLayout input = {};
    if (frame->ch_layout.nb_channels > 0) {
      if (av_channel_layout_copy(&input, &frame->ch_layout) < 0) return false;
    } else {
      av_channel_layout_default(&input, m_Channels);
    }
    const int rate = frame->sample_rate > 0 ? frame->sample_rate : m_Context->sample_rate;
    if (rate <= 0) {
      av_channel_layout_uninit(&input);
      return false;
    }
    if (!m_BypassResampler && m_Resampler && m_InputRate > 0 &&
        swr_get_delay(m_Resampler, m_InputRate) != 0) {
      av_channel_layout_uninit(&input);
      return false;
    }
    const bool ready = ConfigureContext(m_BypassResampler, m_BypassInputLayout,
      m_BypassInputFormat, m_BypassInputRate, input,
      static_cast<AVSampleFormat>(frame->format), rate);
    av_channel_layout_uninit(&input);
    return ready;
  }

  bool AppendBypassStaging(AVFrame* frame, int validSamples) {
    if (!EnsureBypassShadow(frame)) return false;
    const int capacity = swr_get_out_samples(m_BypassResampler, validSamples);
    if (capacity <= 0) return false;
    if (m_BypassStagedSamples + capacity >
        static_cast<int>(m_BypassPcmStaging.size() / static_cast<size_t>(m_Channels))) {
      m_BypassStagingOverflow = true;
      return false;
    }
    uint8_t* output[] = { reinterpret_cast<uint8_t*>(
      m_BypassPcmStaging.data() +
      static_cast<size_t>(m_BypassStagedSamples) * static_cast<size_t>(m_Channels)) };
    const int converted = swr_convert(m_BypassResampler, output, capacity,
      const_cast<const uint8_t**>(frame->extended_data), validSamples);
    if (converted < 0) {
      MarkUpmixFailed(kFailureBypassStaging);
      return false;
    }
    m_BypassStagedSamples += converted;
    return true;
  }

  bool AppendUpmixStaging(AVFrame* frame, int validSamples) {
#ifdef MOONLIGHT_UPMIX_TESTING
    if (SurroundUpmixFilter::ShouldInjectTestFailure(
          SurroundUpmixFilter::TestFailStagingBuffer)) return false;
#endif
    if (!m_UpmixResampler || validSamples <= 0) return validSamples == 0;
    const int capacity = swr_get_out_samples(m_UpmixResampler, validSamples);
    if (capacity <= 0 ||
        m_UpmixStagedSamples + capacity >
          static_cast<int>(m_UpmixPcmStaging.size() / static_cast<size_t>(m_Channels))) {
      return false;
    }
    uint8_t* output[] = { reinterpret_cast<uint8_t*>(
      m_UpmixPcmStaging.data() +
      static_cast<size_t>(m_UpmixStagedSamples) * static_cast<size_t>(m_Channels)) };
    const int converted = swr_convert(m_UpmixResampler, output, capacity,
      const_cast<const uint8_t**>(frame->extended_data), validSamples);
    if (converted < 0) return false;
    m_UpmixStagedSamples += converted;
    return true;
  }

  void CommitStaging(const std::vector<int16_t>& staging, int stagedSamples,
                     std::vector<int16_t>& pcm) {
    const size_t count = static_cast<size_t>(stagedSamples) *
      static_cast<size_t>(m_Channels);
    pcm.insert(pcm.end(), staging.begin(), staging.begin() + count);
  }

  bool AppendPcm(AVFrame* frame, int validSamples, std::vector<int16_t>& pcm) {
    AVChannelLayout input = {};
    if (frame->ch_layout.nb_channels > 0) {
      if (av_channel_layout_copy(&input, &frame->ch_layout) < 0) return false;
    } else {
      av_channel_layout_default(&input, m_Channels);
    }
    const int rate = frame->sample_rate > 0 ? frame->sample_rate : m_Context->sample_rate;
    SwrContext*& activeResampler = m_BypassResampler ? m_BypassResampler : m_Resampler;
    AVChannelLayout*& activeLayout = m_BypassResampler ? m_BypassInputLayout : m_InputLayout;
    AVSampleFormat& activeFormat = m_BypassResampler ? m_BypassInputFormat : m_InputFormat;
    int& activeRate = m_BypassResampler ? m_BypassInputRate : m_InputRate;
    const bool ready = rate > 0 && ConfigureContext(activeResampler,
      activeLayout, activeFormat, activeRate, input,
      static_cast<AVSampleFormat>(frame->format), rate);
    av_channel_layout_uninit(&input);
    if (!ready) return false;
    const int capacity = swr_get_out_samples(activeResampler, validSamples);
    if (capacity <= 0) return false;
    const size_t offset = pcm.size();
    pcm.resize(offset + static_cast<size_t>(capacity) * static_cast<size_t>(m_Channels));
    uint8_t* output[] = { reinterpret_cast<uint8_t*>(pcm.data() + offset) };
    const int converted = swr_convert(activeResampler, output, capacity,
      const_cast<const uint8_t**>(frame->extended_data), validSamples);
    if (converted < 0) return false;
    pcm.resize(offset + static_cast<size_t>(converted) * static_cast<size_t>(m_Channels));
    return true;
  }

  SurroundUpmixFilter m_UpmixFilter;
  std::atomic<bool> m_UpmixEnabled{false};
  std::atomic<bool> m_UpmixFailed{false};
  std::atomic<int> m_UpmixFailureCode{kFailureNone};
  std::atomic<uint32_t> m_UpmixFailureCount{0};
  AVCodecContext* m_Context = nullptr;
  AVFrame* m_Frame = nullptr;
  SwrContext* m_Resampler = nullptr; // Original bypass context; never touched by upmix.
  SwrContext* m_BypassResampler = nullptr; // Independent context used after upmix starts.
  SwrContext* m_UpmixResampler = nullptr;
  AVChannelLayout* m_InputLayout = nullptr;
  AVChannelLayout* m_BypassInputLayout = nullptr;
  AVSampleFormat m_InputFormat = AV_SAMPLE_FMT_NONE;
  AVSampleFormat m_BypassInputFormat = AV_SAMPLE_FMT_NONE;
  int m_InputRate = 0, m_BypassInputRate = 0, m_Channels = 0;
  int m_OutputSampleRate = 48000;
  uint64_t m_OutputLayout = 0;
  uint64_t m_OpusInputLayout = 0;
  bool m_IsOpus = false;
  int m_MaxPacketFrames = 0, m_MaxPacketSamples = 0;
  std::vector<int16_t> m_UpmixPcmStaging;
  std::vector<int16_t> m_BypassPcmStaging;
  int m_UpmixStagedSamples = 0, m_BypassStagedSamples = 0;
  bool m_BypassStagingOverflow = false;
  std::atomic<uint32_t> m_TimeUs{0}, m_Count{0};
};
/* The manually mapped host does not run C++ global constructors. */
static DolbyPcmDecoder* s_decoder;
static std::vector<int16_t>* s_pcm;
extern "C" int dolby_pcm_decoder_init_opus(const void* opusConfiguration, int channels) {
  dolby_pcm_decoder_cleanup();
  s_decoder = new (std::nothrow) DolbyPcmDecoder();
  s_pcm = new (std::nothrow) std::vector<int16_t>();
  if (!s_decoder || !s_pcm ||
      !s_decoder->InitializeOpus(
        static_cast<const OPUS_MULTISTREAM_CONFIGURATION*>(opusConfiguration), channels)) {
    dolby_pcm_decoder_cleanup(); return -1;
  }
  return 0;
}
extern "C" int dolby_pcm_decoder_init(int eac3, int channels) {
  dolby_pcm_decoder_cleanup();
  s_decoder = new (std::nothrow) DolbyPcmDecoder();
  s_pcm = new (std::nothrow) std::vector<int16_t>();
  if (!s_decoder || !s_pcm || !s_decoder->Initialize(eac3 != 0, channels)) {
    dolby_pcm_decoder_cleanup(); return -1;
  }
  return 0;
}
extern "C" int dolby_pcm_decoder_init_pulseaudio_opus(
    const void* opusConfiguration, int channels, int outputSampleRate) {
  dolby_pcm_decoder_cleanup();
  s_decoder = new (std::nothrow) DolbyPcmDecoder();
  s_pcm = new (std::nothrow) std::vector<int16_t>();
  if (!s_decoder || !s_pcm ||
      !s_decoder->InitializeOpus(
        static_cast<const OPUS_MULTISTREAM_CONFIGURATION*>(opusConfiguration),
        channels, outputSampleRate, true)) {
    dolby_pcm_decoder_cleanup(); return -1;
  }
  return 0;
}
extern "C" int dolby_pcm_decoder_init_pulseaudio(
    int eac3, int channels, int outputSampleRate) {
  dolby_pcm_decoder_cleanup();
  s_decoder = new (std::nothrow) DolbyPcmDecoder();
  s_pcm = new (std::nothrow) std::vector<int16_t>();
  if (!s_decoder || !s_pcm ||
      !s_decoder->Initialize(eac3 != 0, channels, outputSampleRate, true)) {
    dolby_pcm_decoder_cleanup(); return -1;
  }
  return 0;
}
extern "C" int dolby_pcm_decoder_set_upmix_enabled(int enabled) {
  if (!s_decoder) return -1;
  s_decoder->SetUpmixEnabled(enabled != 0);
  return 0;
}
extern "C" int dolby_pcm_decoder_get_upmix_failure(int* failureCode, uint32_t* failureCount) {
  if (!s_decoder || !failureCode || !failureCount) return -1;
  *failureCode = s_decoder->UpmixFailureCode();
  *failureCount = s_decoder->UpmixFailureCount();
  return 0;
}
extern "C" int dolby_pcm_decoder_process(const uint8_t* data, int size, int stats,
    const int16_t** pcm, int* samples) {
  if (!pcm || !samples || !s_decoder || !s_pcm) return -1;
  *pcm = nullptr; *samples = 0;
  if (!s_decoder->Decode(data, size, *s_pcm, *samples, stats != 0)) return -1;
  *pcm = s_pcm->empty() ? nullptr : s_pcm->data();
  return 0;
}
extern "C" uint32_t dolby_pcm_decoder_average_latency_us(void) {
  return s_decoder ? s_decoder->AverageUs() : 0;
}
extern "C" void dolby_pcm_decoder_cleanup(void) {
  if (s_decoder) { s_decoder->Cleanup(); delete s_decoder; s_decoder = nullptr; }
  if (s_pcm) { delete s_pcm; s_pcm = nullptr; }
}
