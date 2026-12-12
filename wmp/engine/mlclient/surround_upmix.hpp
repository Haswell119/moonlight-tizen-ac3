#pragma once

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <functional>
#ifdef MOONLIGHT_UPMIX_TESTING
#include <atomic>
#include <new>
#endif

class SurroundUpmixFilter {
public:
  using OutputCallback = std::function<bool(AVFrame*, int)>;

  SurroundUpmixFilter() = default;
  ~SurroundUpmixFilter() { Cleanup(); }
  SurroundUpmixFilter(const SurroundUpmixFilter&) = delete;
  SurroundUpmixFilter& operator=(const SurroundUpmixFilter&) = delete;

  void SetOutputLayout(uint64_t layout) { m_OutputLayout = layout; }
#ifdef MOONLIGHT_UPMIX_TESTING
  static void ResetTestProcessCalls() { s_TestProcessCalls.store(0, std::memory_order_relaxed); }
  static uint64_t GetTestProcessCalls() { return s_TestProcessCalls.load(std::memory_order_relaxed); }
  inline static std::atomic<uint64_t> s_TestProcessCalls{0};
#endif
  bool IsActive() const { return m_Graph != nullptr; }
#ifdef MOONLIGHT_UPMIX_TESTING
  enum TestFailurePoint {
    TestFailNone = 0,
    TestFailGraphAllocation = 1,
    TestFailGraphInitialization = 2,
    TestFailSourceSend = 3,
    TestFailSinkRead = 4,
    TestFailOutputCallback = 5,
    TestFailFlushSource = 6,
    TestFailException = 7,
    TestFailStagingBuffer = 8,
    TestFailFlushAfterOutput = 9,
    TestFailBypassShadow = 10
  };
  static void SetTestFailurePoint(int point, int after = 0) {
    s_TestFailAfter.store(after, std::memory_order_relaxed);
    s_TestFailCalls.store(0, std::memory_order_relaxed);
    s_TestFailPoint.store(point, std::memory_order_release);
  }
  static bool ShouldInjectTestFailure(int point) {
    if (s_TestFailPoint.load(std::memory_order_acquire) != point) return false;
    const int call = s_TestFailCalls.fetch_add(1, std::memory_order_relaxed);
    if (call < s_TestFailAfter.load(std::memory_order_relaxed)) return false;
    int expected = point;
    return s_TestFailPoint.compare_exchange_strong(expected, TestFailNone,
      std::memory_order_acq_rel, std::memory_order_acquire);
  }
#endif

  bool Process(AVFrame* input, const OutputCallback& output) {
#ifdef MOONLIGHT_UPMIX_TESTING
    s_TestProcessCalls.fetch_add(1, std::memory_order_relaxed);
#endif
    if (input == nullptr || input->nb_samples <= 0 || !output) return false;
    if (m_Graph == nullptr && !Initialize(input)) return false;
    if (!Matches(input)) return false;

    m_PendingSamples += input->nb_samples;
#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailSourceSend)) return false;
#endif
    const int result = av_buffersrc_add_frame_flags(
      m_Source, input, AV_BUFFERSRC_FLAG_KEEP_REF);
    if (result < 0) return false;
    return Drain(output, 0);
  }

  // The filter consumes complete 512-sample hops. Pad its final partial hop
  // with silence, but expose only the real samples to the caller.
  bool Flush(const OutputCallback& output) {
    if (m_Graph == nullptr) return true;
#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailFlushSource)) return false;
#endif
    const int realSamples = m_PendingSamples;
    if (realSamples > 0) {
      const int padding = (512 - (realSamples % 512)) % 512;
      if (padding > 0) {
        if (m_SilenceFrame == nullptr) return false;
        m_SilenceFrame->nb_samples = padding;
        m_PendingSamples += padding;
        const int result = av_buffersrc_add_frame_flags(
          m_Source, m_SilenceFrame, AV_BUFFERSRC_FLAG_KEEP_REF);
        if (result < 0) return false;
      }
#ifdef MOONLIGHT_UPMIX_TESTING
      m_TestInFlush = true;
#endif
      const bool drained = Drain(output, realSamples);
#ifdef MOONLIGHT_UPMIX_TESTING
      m_TestInFlush = false;
#endif
      if (!drained) return false;
    }
    Cleanup();
    return true;
  }

  void Cleanup() {
    av_frame_free(&m_SinkFrame);
    av_frame_free(&m_SilenceFrame);
    avfilter_graph_free(&m_Graph);
    m_Source = nullptr;
    m_Sink = nullptr;
    av_channel_layout_uninit(&m_InputLayout);
    m_InputFormat = AV_SAMPLE_FMT_NONE;
    m_InputRate = 0;
    m_PendingSamples = 0;
  }

private:
  bool Matches(const AVFrame* frame) const {
    return frame->format == m_InputFormat &&
      frame->sample_rate == m_InputRate &&
      av_channel_layout_compare(&frame->ch_layout, &m_InputLayout) == 0;
  }

  bool Initialize(const AVFrame* input) {
    if (input->ch_layout.nb_channels <= 2 ||
        av_channel_layout_index_from_channel(&input->ch_layout, AV_CHAN_FRONT_LEFT) < 0 ||
        av_channel_layout_index_from_channel(&input->ch_layout, AV_CHAN_FRONT_RIGHT) < 0 ||
        input->sample_rate <= 0 || av_get_sample_fmt_name(
          static_cast<AVSampleFormat>(input->format)) == nullptr) {
      return false;
    }

    char layout[128];
    char outputLayout[128];
    if (av_channel_layout_describe(&input->ch_layout, layout, sizeof(layout)) < 0)
      return false;
    AVChannelLayout target = {};
    if (m_OutputLayout != 0) {
      if (av_channel_layout_from_mask(&target, m_OutputLayout) < 0) return false;
    } else if (input->ch_layout.nb_channels == 8) {
      if (av_channel_layout_from_mask(&target, AV_CH_LAYOUT_7POINT1) < 0) return false;
    } else {
      if (av_channel_layout_from_mask(&target, AV_CH_LAYOUT_5POINT1) < 0) return false;
    }
    if (av_channel_layout_describe(&target, outputLayout, sizeof(outputLayout)) < 0) {
      av_channel_layout_uninit(&target);
      return false;
    }

    char sourceArgs[512];
    std::snprintf(sourceArgs, sizeof(sourceArgs),
      "time_base=1/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
      input->sample_rate, input->sample_rate,
      av_get_sample_fmt_name(static_cast<AVSampleFormat>(input->format)), layout);

    char surroundArgs[256];
    std::snprintf(surroundArgs, sizeof(surroundArgs),
      "chl_in=stereo:chl_out=%s:lfe=1:win_size=1024:overlap=0.5", outputLayout);

#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailGraphAllocation)) return false;
#endif
    AVFilterGraph* graph = avfilter_graph_alloc();
    AVFilterContext *source = nullptr, *pan = nullptr, *surround = nullptr, *sink = nullptr;
    const AVFilter* sourceFilter = avfilter_get_by_name("abuffer");
    const AVFilter* panFilter = avfilter_get_by_name("pan");
    const AVFilter* surroundFilter = avfilter_get_by_name("surround");
    const AVFilter* sinkFilter = avfilter_get_by_name("abuffersink");
    int result = graph == nullptr ? AVERROR(ENOMEM) :
      (!sourceFilter || !panFilter || !surroundFilter || !sinkFilter)
        ? AVERROR_FILTER_NOT_FOUND
        : avfilter_graph_create_filter(&source, sourceFilter,
            "upmix_input", sourceArgs, nullptr, graph);
    if (result >= 0)
      result = avfilter_graph_create_filter(&pan, panFilter,
        "upmix_extract_lr", "stereo|c0=FL|c1=FR", nullptr, graph);
    if (result >= 0)
      result = avfilter_graph_create_filter(&surround, surroundFilter,
        "upmix_surround", surroundArgs, nullptr, graph);
    if (result >= 0) {
      // Configure abuffersink before initialization: sample_formats is not a
      // runtime option in FFmpeg 9.0.2.
      sink = avfilter_graph_alloc_filter(graph, sinkFilter, "upmix_output");
      if (sink == nullptr) {
        result = AVERROR(ENOMEM);
      } else {
        const enum AVSampleFormat format = AV_SAMPLE_FMT_FLTP;
        result = av_opt_set_array(sink, "sample_formats", AV_OPT_SEARCH_CHILDREN,
          0, 1, AV_OPT_TYPE_SAMPLE_FMT, &format);
        if (result >= 0) result = avfilter_init_str(sink, nullptr);
      }
    }
    if (result >= 0) result = avfilter_link(source, 0, pan, 0);
    if (result >= 0) result = avfilter_link(pan, 0, surround, 0);
    if (result >= 0) result = avfilter_link(surround, 0, sink, 0);
    if (result >= 0) result = avfilter_graph_config(graph, nullptr);

    av_channel_layout_uninit(&target);
    if (result < 0) {
      avfilter_graph_free(&graph);
      return false;
    }
#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailGraphInitialization)) {
      avfilter_graph_free(&graph);
      return false;
    }
#endif

    AVFrame* sinkFrame = av_frame_alloc();
    AVFrame* silenceFrame = av_frame_alloc();
    if (sinkFrame == nullptr || silenceFrame == nullptr) {
      av_frame_free(&sinkFrame);
      av_frame_free(&silenceFrame);
      avfilter_graph_free(&graph);
      return false;
    }
    silenceFrame->format = input->format;
    silenceFrame->sample_rate = input->sample_rate;
    silenceFrame->nb_samples = 512;
    if (av_channel_layout_copy(&silenceFrame->ch_layout, &input->ch_layout) < 0 ||
        av_frame_get_buffer(silenceFrame, 0) < 0 ||
        av_samples_set_silence(silenceFrame->extended_data, 0, 512,
          input->ch_layout.nb_channels,
          static_cast<AVSampleFormat>(input->format)) < 0) {
      av_frame_free(&sinkFrame);
      av_frame_free(&silenceFrame);
      avfilter_graph_free(&graph);
      return false;
    }

    m_Graph = graph;
    m_SinkFrame = sinkFrame;
    m_SilenceFrame = silenceFrame;
    m_Source = source;
    m_Sink = sink;
    m_InputFormat = input->format;
    m_InputRate = input->sample_rate;
    if (av_channel_layout_copy(&m_InputLayout, &input->ch_layout) < 0) {
      Cleanup();
      return false;
    }
    return true;
  }

  bool Drain(const OutputCallback& output, int maximumRealSamples) {
    int realRemaining = maximumRealSamples;
    while (true) {
      AVFrame* frame = m_SinkFrame;
      if (frame == nullptr) return false;
      av_frame_unref(frame);
#ifdef MOONLIGHT_UPMIX_TESTING
      if (ShouldInjectTestFailure(TestFailSinkRead)) return false;
#endif
      const int result = av_buffersink_get_frame(m_Sink, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
        av_frame_unref(frame);
        break;
      }
      if (result < 0) {
        av_frame_unref(frame);
        return false;
      }
      const int validSamples = maximumRealSamples > 0
        ? std::min(frame->nb_samples, realRemaining)
        : frame->nb_samples;
      bool accepted = true;
      if (validSamples > 0) {
        try {
#ifdef MOONLIGHT_UPMIX_TESTING
          if (ShouldInjectTestFailure(TestFailException)) throw std::bad_alloc();
          if (ShouldInjectTestFailure(TestFailOutputCallback)) {
            av_frame_unref(frame);
            return false;
          }
#endif
          accepted = output(frame, validSamples);
        } catch (...) {
          av_frame_unref(frame);
          return false;
        }
      }
      if (!accepted) {
        av_frame_unref(frame);
        return false;
      }
#ifdef MOONLIGHT_UPMIX_TESTING
      if (m_TestInFlush && ShouldInjectTestFailure(TestFailFlushAfterOutput)) {
        av_frame_unref(frame);
        return false;
      }
#endif
      m_PendingSamples -= frame->nb_samples;
      if (maximumRealSamples > 0) realRemaining -= validSamples;
      av_frame_unref(frame);
    }
    return true;
  }

  AVFilterGraph* m_Graph = nullptr;
  AVFilterContext* m_Source = nullptr;
  AVFilterContext* m_Sink = nullptr;
  AVFrame* m_SinkFrame = nullptr;
  AVFrame* m_SilenceFrame = nullptr;
  AVChannelLayout m_InputLayout = {};
  int m_InputFormat = AV_SAMPLE_FMT_NONE;
  int m_InputRate = 0;
  int m_PendingSamples = 0;
  uint64_t m_OutputLayout = 0;
#ifdef MOONLIGHT_UPMIX_TESTING
  inline static std::atomic<int> s_TestFailPoint{TestFailNone};
  inline static std::atomic<int> s_TestFailAfter{0};
  inline static std::atomic<int> s_TestFailCalls{0};
  bool m_TestInFlush = false;
#endif
};
