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

#include "surround_upmix_stages.h"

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
  int GetFailureStage() const { return m_FailureStage; }
  int GetFailureAvError() const { return m_FailureAvError; }
  void CopyConfigurationDiagnostic(char* destination, size_t capacity) const {
    if (destination == nullptr || capacity == 0) return;
    std::snprintf(destination, capacity, "%s", m_ConfigurationDiagnostic);
  }
  // Start a new transcoder session without erasing a failure during Cleanup().
  void ResetFailureDiagnostic() {
    m_FailureStage = 0;
    m_FailureAvError = SurroundUpmixStages::NoAvError;
    m_ConfigurationDiagnostic[0] = '\0';
  }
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
    TestFailBypassShadow = 10,
    TestFailTranscodeExceptionAfterBypassShadow = 11,
    TestFailTranscodeExceptionAfterFifoRead = 12,
    TestFailSurroundInit = 13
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
    if (input == nullptr || input->nb_samples <= 0 || !output) {
      RecordFailure(SurroundUpmixStages::FilterProcessInput);
      return false;
    }
    if (m_Graph == nullptr && !Initialize(input)) return false;
    if (!Matches(input)) {
      RecordFailure(SurroundUpmixStages::FilterProcessFormat);
      return false;
    }

    m_PendingSamples += input->nb_samples;
#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailSourceSend)) {
      RecordFailure(SurroundUpmixStages::FilterProcessSourceSend);
      return false;
    }
#endif
    const int result = av_buffersrc_add_frame_flags(
      m_Source, input, AV_BUFFERSRC_FLAG_KEEP_REF);
    if (result < 0) {
      RecordFailure(SurroundUpmixStages::FilterProcessSourceSend, result);
      return false;
    }
    return Drain(output, 0);
  }

  // The filter consumes complete 512-sample hops. Pad its final partial hop
  // with silence, but expose only the real samples to the caller.
  bool Flush(const OutputCallback& output) {
    if (m_Graph == nullptr) return true;
#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailFlushSource)) {
      RecordFailure(SurroundUpmixStages::FilterFlushSourceSend);
      return false;
    }
#endif
    const int realSamples = m_PendingSamples;
    if (realSamples > 0) {
      const int padding = (512 - (realSamples % 512)) % 512;
      if (padding > 0) {
        if (m_SilenceFrame == nullptr) {
          RecordFailure(SurroundUpmixStages::FilterFlushSilenceFrame);
          return false;
        }
        m_SilenceFrame->nb_samples = padding;
        m_PendingSamples += padding;
        const int result = av_buffersrc_add_frame_flags(
          m_Source, m_SilenceFrame, AV_BUFFERSRC_FLAG_KEEP_REF);
        if (result < 0) {
          RecordFailure(SurroundUpmixStages::FilterFlushSourceSend, result);
          return false;
        }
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

  void RecordFailure(int stage, int avError = SurroundUpmixStages::NoAvError) {
    if (m_FailureStage != 0) return;
    m_FailureStage = stage;
    m_FailureAvError = avError;
  }

  bool Initialize(const AVFrame* input) {
    AVFilterGraph* graph = nullptr;
    AVFrame* sinkFrame = nullptr;
    AVFrame* silenceFrame = nullptr;
    AVChannelLayout target = {};
    auto fail = [&](int stage, int avError) {
      RecordFailure(stage, avError);
      av_frame_free(&sinkFrame);
      av_frame_free(&silenceFrame);
      avfilter_graph_free(&graph);
      av_channel_layout_uninit(&target);
      av_channel_layout_uninit(&m_InputLayout);
      return false;
    };

    if (input == nullptr || input->ch_layout.nb_channels <= 2 ||
        av_channel_layout_index_from_channel(&input->ch_layout, AV_CHAN_FRONT_LEFT) < 0 ||
        av_channel_layout_index_from_channel(&input->ch_layout, AV_CHAN_FRONT_RIGHT) < 0 ||
        input->sample_rate <= 0 || av_get_sample_fmt_name(
          static_cast<AVSampleFormat>(input->format)) == nullptr) {
      return fail(SurroundUpmixStages::FilterInputValidation, SurroundUpmixStages::NoAvError);
    }

    char layout[128];
    char outputLayout[128];
    int result = av_channel_layout_describe(&input->ch_layout, layout, sizeof(layout));
    if (result < 0)
      return fail(SurroundUpmixStages::FilterInputLayoutDescribe, result);

    if (m_OutputLayout != 0) {
      result = av_channel_layout_from_mask(&target, m_OutputLayout);
    } else if (input->ch_layout.nb_channels == 8) {
      result = av_channel_layout_from_mask(&target, AV_CH_LAYOUT_7POINT1);
    } else {
      result = av_channel_layout_from_mask(&target, AV_CH_LAYOUT_5POINT1);
    }
    if (result < 0)
      return fail(SurroundUpmixStages::FilterOutputLayoutCreate, result);

    result = av_channel_layout_describe(&target, outputLayout, sizeof(outputLayout));
    if (result < 0)
      return fail(SurroundUpmixStages::FilterOutputLayoutDescribe, result);

    char sourceArgs[512];
    std::snprintf(sourceArgs, sizeof(sourceArgs),
      "time_base=1/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
      input->sample_rate, input->sample_rate,
      av_get_sample_fmt_name(static_cast<AVSampleFormat>(input->format)), layout);

    char surroundOptions[256];
    std::snprintf(surroundOptions, sizeof(surroundOptions),
      "chl_in=stereo:chl_out=%s:lfe=1:win_size=1024:overlap=0.5", outputLayout);

#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailGraphAllocation))
      return fail(SurroundUpmixStages::FilterGraphAllocate, AVERROR(ENOMEM));
#endif
    graph = avfilter_graph_alloc();
    if (graph == nullptr)
      return fail(SurroundUpmixStages::FilterGraphAllocate, AVERROR(ENOMEM));

    const AVFilter* sourceFilter = avfilter_get_by_name("abuffer");
    const AVFilter* panFilter = avfilter_get_by_name("pan");
    const AVFilter* surroundFilter = avfilter_get_by_name("surround");
    const AVFilter* sinkFilter = avfilter_get_by_name("abuffersink");
    if (!sourceFilter || !panFilter || !surroundFilter || !sinkFilter)
      return fail(SurroundUpmixStages::FilterLookup, AVERROR_FILTER_NOT_FOUND);

    AVFilterContext *source = nullptr, *pan = nullptr, *surround = nullptr, *sink = nullptr;
    result = avfilter_graph_create_filter(&source, sourceFilter,
      "upmix_input", sourceArgs, nullptr, graph);
    if (result < 0) return fail(SurroundUpmixStages::FilterSourceCreate, result);

    result = avfilter_graph_create_filter(&pan, panFilter,
      "upmix_extract_lr", "stereo|c0=FL|c1=FR", nullptr, graph);
    if (result < 0) return fail(SurroundUpmixStages::FilterPanCreate, result);

    // Allocate the surround context separately so every AVOption setter and
    // filter init has its own stable failure stage instead of collapsing them
    // into avfilter_graph_create_filter()'s single return code.
    surround = avfilter_graph_alloc_filter(graph, surroundFilter, "upmix_surround");
    if (surround == nullptr)
      return fail(SurroundUpmixStages::FilterSurroundAllocate, AVERROR(ENOMEM));

    AVChannelLayout stereo = {};
    result = av_channel_layout_from_mask(&stereo, AV_CH_LAYOUT_STEREO);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSurroundSetInputLayout, result);
    result = av_opt_set_chlayout(
      surround, "chl_in", &stereo, AV_OPT_SEARCH_CHILDREN);
    av_channel_layout_uninit(&stereo);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSurroundSetInputLayout, result);

    result = av_opt_set_chlayout(
      surround, "chl_out", &target, AV_OPT_SEARCH_CHILDREN);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSurroundSetOutputLayout, result);

    result = av_opt_set_int(surround, "lfe", 1, AV_OPT_SEARCH_CHILDREN);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSurroundSetLfe, result);

    result = av_opt_set_int(surround, "win_size", 1024, AV_OPT_SEARCH_CHILDREN);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSurroundSetWindowSize, result);

    result = av_opt_set_double(surround, "overlap", 0.5, AV_OPT_SEARCH_CHILDREN);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSurroundSetOverlap, result);

#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailSurroundInit)) {
      // The valid option setters above must succeed; this test-only override
      // exercises af_surround.c's own init() validation and EINVAL mapping.
      av_opt_set(surround, "lfe_low", "256", AV_OPT_SEARCH_CHILDREN);
      av_opt_set(surround, "lfe_high", "128", AV_OPT_SEARCH_CHILDREN);
    }
#endif

    // Capture the effective serialized channel layouts before init. av_opt_get
    // allocates these strings; free them immediately after copying into the
    // bounded diagnostic buffer. This path runs only during graph setup.
    uint8_t* effectiveInput = nullptr;
    uint8_t* effectiveOutput = nullptr;
    const int inputGetResult = av_opt_get(
      surround, "chl_in", AV_OPT_SEARCH_CHILDREN, &effectiveInput);
    const int outputGetResult = av_opt_get(
      surround, "chl_out", AV_OPT_SEARCH_CHILDREN, &effectiveOutput);
    std::snprintf(m_ConfigurationDiagnostic, sizeof(m_ConfigurationDiagnostic),
      "requested=%s; effective=chl_in:%s(%d),chl_out:%s(%d)",
      surroundOptions,
      inputGetResult >= 0 && effectiveInput != nullptr
        ? reinterpret_cast<const char*>(effectiveInput) : "unavailable",
      inputGetResult,
      outputGetResult >= 0 && effectiveOutput != nullptr
        ? reinterpret_cast<const char*>(effectiveOutput) : "unavailable",
      outputGetResult);
    av_freep(&effectiveInput);
    av_freep(&effectiveOutput);

    result = avfilter_init_str(surround, nullptr);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSurroundInitialize, result);

    // Configure abuffersink before initialization: sample_formats is not a
    // runtime option in FFmpeg 9.0.2.
    sink = avfilter_graph_alloc_filter(graph, sinkFilter, "upmix_output");
    if (sink == nullptr)
      return fail(SurroundUpmixStages::FilterSinkAllocate, AVERROR(ENOMEM));

    const enum AVSampleFormat format = AV_SAMPLE_FMT_FLTP;
    result = av_opt_set_array(sink, "sample_formats", AV_OPT_SEARCH_CHILDREN,
      0, 1, AV_OPT_TYPE_SAMPLE_FMT, &format);
    if (result < 0) return fail(SurroundUpmixStages::FilterSinkOptions, result);

    result = avfilter_init_str(sink, nullptr);
    if (result < 0) return fail(SurroundUpmixStages::FilterSinkInitialize, result);

    result = avfilter_link(source, 0, pan, 0);
    if (result < 0) return fail(SurroundUpmixStages::FilterLinkSourcePan, result);

    result = avfilter_link(pan, 0, surround, 0);
    if (result < 0) return fail(SurroundUpmixStages::FilterLinkPanSurround, result);

    result = avfilter_link(surround, 0, sink, 0);
    if (result < 0) return fail(SurroundUpmixStages::FilterLinkSurroundSink, result);

    result = avfilter_graph_config(graph, nullptr);
    if (result < 0) return fail(SurroundUpmixStages::FilterGraphConfig, result);

#ifdef MOONLIGHT_UPMIX_TESTING
    if (ShouldInjectTestFailure(TestFailGraphInitialization))
      return fail(SurroundUpmixStages::FilterTestInitialization, SurroundUpmixStages::NoAvError);
#endif

    sinkFrame = av_frame_alloc();
    if (sinkFrame == nullptr)
      return fail(SurroundUpmixStages::FilterSinkFrameAllocate, AVERROR(ENOMEM));

    silenceFrame = av_frame_alloc();
    if (silenceFrame == nullptr)
      return fail(SurroundUpmixStages::FilterSilenceFrameAllocate, AVERROR(ENOMEM));

    silenceFrame->format = input->format;
    silenceFrame->sample_rate = input->sample_rate;
    silenceFrame->nb_samples = 512;

    result = av_channel_layout_copy(&silenceFrame->ch_layout, &input->ch_layout);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSilenceLayoutCopy, result);

    result = av_frame_get_buffer(silenceFrame, 0);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSilenceBufferAllocate, result);

    result = av_samples_set_silence(silenceFrame->extended_data, 0, 512,
      input->ch_layout.nb_channels, static_cast<AVSampleFormat>(input->format));
    if (result < 0)
      return fail(SurroundUpmixStages::FilterSilenceInitialize, result);

    result = av_channel_layout_copy(&m_InputLayout, &input->ch_layout);
    if (result < 0)
      return fail(SurroundUpmixStages::FilterInputLayoutCopy, result);

    m_Graph = graph;
    graph = nullptr;
    m_SinkFrame = sinkFrame;
    sinkFrame = nullptr;
    m_SilenceFrame = silenceFrame;
    silenceFrame = nullptr;
    m_Source = source;
    m_Sink = sink;
    m_InputFormat = input->format;
    m_InputRate = input->sample_rate;
    av_channel_layout_uninit(&target);
    return true;
  }

  bool Drain(const OutputCallback& output, int maximumRealSamples) {
    int realRemaining = maximumRealSamples;
    while (true) {
      AVFrame* frame = m_SinkFrame;
      if (frame == nullptr) {
        RecordFailure(SurroundUpmixStages::FilterDrainFrame);
        return false;
      }
      av_frame_unref(frame);
#ifdef MOONLIGHT_UPMIX_TESTING
      if (ShouldInjectTestFailure(TestFailSinkRead)) {
        RecordFailure(SurroundUpmixStages::FilterDrainSinkRead);
        return false;
      }
#endif
      const int result = av_buffersink_get_frame(m_Sink, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
        av_frame_unref(frame);
        break;
      }
      if (result < 0) {
        RecordFailure(SurroundUpmixStages::FilterDrainSinkRead, result);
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
            RecordFailure(SurroundUpmixStages::FilterDrainCallback);
            av_frame_unref(frame);
            return false;
          }
#endif
          accepted = output(frame, validSamples);
        } catch (...) {
          RecordFailure(SurroundUpmixStages::FilterDrainCallback);
          av_frame_unref(frame);
          return false;
        }
      }
      if (!accepted) {
        RecordFailure(SurroundUpmixStages::FilterDrainOutputRejected);
        av_frame_unref(frame);
        return false;
      }
#ifdef MOONLIGHT_UPMIX_TESTING
      if (m_TestInFlush && ShouldInjectTestFailure(TestFailFlushAfterOutput)) {
        RecordFailure(SurroundUpmixStages::FilterDrainCallback);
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
  int m_FailureStage = 0;
  int m_FailureAvError = SurroundUpmixStages::NoAvError;
  char m_ConfigurationDiagnostic[384] = {};
#ifdef MOONLIGHT_UPMIX_TESTING
  inline static std::atomic<int> s_TestFailPoint{TestFailNone};
  inline static std::atomic<int> s_TestFailAfter{0};
  inline static std::atomic<int> s_TestFailCalls{0};
  bool m_TestInFlush = false;
#endif
};
