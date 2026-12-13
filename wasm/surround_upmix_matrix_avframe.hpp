#pragma once

#include "surround_upmix_matrix.h"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}

#include <cstdint>

static inline bool ApplySurroundUpmixMatrix(
  SurroundUpmixMatrixState* state,
  const AVFrame* input,
  AVFrame* output,
  uint64_t outputLayoutMask
) {
  if (state == nullptr || input == nullptr || output == nullptr ||
      input->format != AV_SAMPLE_FMT_FLTP ||
      output->format != AV_SAMPLE_FMT_FLTP ||
      input->sample_rate != 48000 || output->sample_rate != 48000 ||
      input->nb_samples <= 0 || input->nb_samples > output->nb_samples ||
      input->ch_layout.nb_channels < 2 ||
      input->ch_layout.nb_channels > 8 ||
      output->ch_layout.nb_channels != 6 &&
        output->ch_layout.nb_channels != 8 ||
      av_frame_make_writable(output) < 0) {
    return false;
  }

  const int inputFl = av_channel_layout_index_from_channel(
    &input->ch_layout, AV_CHAN_FRONT_LEFT);
  const int inputFr = av_channel_layout_index_from_channel(
    &input->ch_layout, AV_CHAN_FRONT_RIGHT);
  if (inputFl < 0 || inputFr < 0) return false;

  SurroundMatrixLayout layout;
  if (outputLayoutMask == AV_CH_LAYOUT_5POINT1_BACK) {
    layout = SURROUND_MATRIX_5_1_BACK;
  } else if (outputLayoutMask == AV_CH_LAYOUT_5POINT1) {
    layout = SURROUND_MATRIX_5_1_SIDE;
  } else if (outputLayoutMask == AV_CH_LAYOUT_7POINT1) {
    layout = SURROUND_MATRIX_7_1;
  } else {
    return false;
  }

  const float* inputPlanes[8] = {};
  float* outputPlanes[8] = {};
  for (int channel = 0; channel < input->ch_layout.nb_channels; ++channel) {
    inputPlanes[channel] =
      reinterpret_cast<const float*>(input->extended_data[channel]);
  }
  for (int channel = 0; channel < output->ch_layout.nb_channels; ++channel) {
    outputPlanes[channel] =
      reinterpret_cast<float*>(output->extended_data[channel]);
  }

  output->nb_samples = input->nb_samples;
  return surround_upmix_matrix_process(
    state, inputPlanes, input->ch_layout.nb_channels, inputFl, inputFr,
    outputPlanes, output->ch_layout.nb_channels, layout, input->nb_samples) != 0;
}
