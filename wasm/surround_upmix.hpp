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

class SurroundUpmixFilter {
public:
  using OutputCallback = std::function<bool(AVFrame*, int)>;

  SurroundUpmixFilter() = default;
  ~SurroundUpmixFilter() { Cleanup(); }
  SurroundUpmixFilter(const SurroundUpmixFilter&) = delete;
  SurroundUpmixFilter& operator=(const SurroundUpmixFilter&) = delete;

  void SetOutputLayout(uint64_t layout) { m_OutputLayout = layout; }

  bool Process(AVFrame* input, const OutputCallback& output) {
    if (input == nullptr || input->nb_samples <= 0 || !output) return false;
    if (m_Graph == nullptr && !Initialize(input)) return false;
    if (!Matches(input)) return false;

    m_PendingSamples += input->nb_samples;
    const int result = av_buffersrc_add_frame_flags(
      m_Source, input, AV_BUFFERSRC_FLAG_KEEP_REF);
    if (result < 0) return false;
    return Drain(output, 0);
  }

  // The filter consumes complete 512-sample hops. Pad its final partial hop
  // with silence, but expose only the real samples to the caller.
  bool Flush(const OutputCallback& output) {
    if (m_Graph == nullptr) return true;
    const int realSamples = m_PendingSamples;
    if (realSamples > 0) {
      const int padding = (512 - (realSamples % 512)) % 512;
      if (padding > 0) {
        AVFrame* silence = av_frame_alloc();
        if (silence == nullptr) return false;
        silence->format = m_InputFormat;
        silence->sample_rate = m_InputRate;
        silence->nb_samples = padding;
        if (av_channel_layout_copy(&silence->ch_layout, &m_InputLayout) < 0 ||
            av_frame_get_buffer(silence, 0) < 0 ||
            av_samples_set_silence(silence->extended_data, 0, padding,
              m_InputLayout.nb_channels, static_cast<AVSampleFormat>(m_InputFormat)) < 0) {
          av_frame_free(&silence);
          return false;
        }
        m_PendingSamples += padding;
        const int result = av_buffersrc_add_frame_flags(m_Source, silence, 0);
        av_frame_free(&silence);
        if (result < 0) return false;
      }
      if (!Drain(output, realSamples)) return false;
    }
    Cleanup();
    return true;
  }

  void Cleanup() {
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
    if ((input->ch_layout.nb_channels != 2 &&
         input->ch_layout.nb_channels != 6) ||
        input->ch_layout.order != AV_CHANNEL_ORDER_NATIVE ||
        (input->ch_layout.u.mask != AV_CH_LAYOUT_STEREO &&
         input->ch_layout.u.mask != AV_CH_LAYOUT_5POINT1 &&
         input->ch_layout.u.mask != AV_CH_LAYOUT_5POINT1_BACK) ||
        av_channel_layout_index_from_channel(&input->ch_layout, AV_CHAN_FRONT_LEFT) < 0 ||
        av_channel_layout_index_from_channel(&input->ch_layout, AV_CHAN_FRONT_RIGHT) < 0 ||
        input->sample_rate <= 0 ||
        input->format != AV_SAMPLE_FMT_FLTP) {
      return false;
    }

    char layout[128];
    char outputLayout[128];
    if (av_channel_layout_describe(&input->ch_layout, layout, sizeof(layout)) < 0)
      return false;
    AVChannelLayout target = {};
    if (m_OutputLayout != 0) {
      if (av_channel_layout_from_mask(&target, m_OutputLayout) < 0) return false;
    } else if (input->ch_layout.nb_channels == 6) {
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
      "chl_in=%s:chl_out=%s:lfe=1:win_size=1024:overlap=0.5",
      layout, outputLayout);

    AVFilterGraph* graph = avfilter_graph_alloc();
    AVFilterContext *source = nullptr, *surround = nullptr, *sink = nullptr;
    int result = graph == nullptr ? AVERROR(ENOMEM) :
      avfilter_graph_create_filter(&source, avfilter_get_by_name("abuffer"),
        "upmix_input", sourceArgs, nullptr, graph);
    if (result >= 0)
      result = avfilter_graph_create_filter(&surround, avfilter_get_by_name("surround"),
        "upmix_surround", surroundArgs, nullptr, graph);
    if (result >= 0) {
      sink = avfilter_graph_alloc_filter(
        graph, avfilter_get_by_name("abuffersink"), "upmix_output");
      if (sink == nullptr) result = AVERROR(ENOMEM);
    }
    if (result >= 0) {
      // abuffersink's sample format is a construction-time option. Allocate
      // its context first, set the format, and only then initialize the filter.
      const enum AVSampleFormat format = AV_SAMPLE_FMT_FLTP;
      result = av_opt_set_array(sink, "sample_formats", AV_OPT_SEARCH_CHILDREN,
        0, 1, AV_OPT_TYPE_SAMPLE_FMT, &format);
    }
    if (result >= 0) result = avfilter_init_str(sink, nullptr);
    if (result >= 0) result = avfilter_link(source, 0, surround, 0);
    if (result >= 0) result = avfilter_link(surround, 0, sink, 0);
    if (result >= 0) result = avfilter_graph_config(graph, nullptr);

    av_channel_layout_uninit(&target);
    if (result < 0) {
      avfilter_graph_free(&graph);
      return false;
    }

    m_Graph = graph;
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
      AVFrame* frame = av_frame_alloc();
      if (frame == nullptr) return false;
      const int result = av_buffersink_get_frame(m_Sink, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
        av_frame_free(&frame);
        break;
      }
      if (result < 0) {
        av_frame_free(&frame);
        return false;
      }
      const int validSamples = maximumRealSamples > 0
        ? std::min(frame->nb_samples, realRemaining)
        : frame->nb_samples;
      if (validSamples > 0 && !output(frame, validSamples)) {
        av_frame_free(&frame);
        return false;
      }
      m_PendingSamples -= frame->nb_samples;
      if (maximumRealSamples > 0) realRemaining -= validSamples;
      av_frame_free(&frame);
    }
    return true;
  }

  AVFilterGraph* m_Graph = nullptr;
  AVFilterContext* m_Source = nullptr;
  AVFilterContext* m_Sink = nullptr;
  AVChannelLayout m_InputLayout = {};
  int m_InputFormat = AV_SAMPLE_FMT_NONE;
  int m_InputRate = 0;
  int m_PendingSamples = 0;
  uint64_t m_OutputLayout = 0;
};
