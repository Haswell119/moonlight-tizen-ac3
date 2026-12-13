#ifndef MOONLIGHT_SURROUND_UPMIX_MATRIX_H
#define MOONLIGHT_SURROUND_UPMIX_MATRIX_H

#include <math.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum SurroundMatrixLayout {
    SURROUND_MATRIX_5_1_BACK = 0,
    SURROUND_MATRIX_5_1_SIDE = 1,
    SURROUND_MATRIX_7_1 = 2
} SurroundMatrixLayout;

typedef struct SurroundMatrixBiquad {
    float b0;
    float b1;
    float b2;
    float a1;
    float a2;
    float x1;
    float x2;
    float y1;
    float y2;
} SurroundMatrixBiquad;

typedef struct SurroundUpmixMatrixState {
    SurroundMatrixBiquad lfe;
    float surround_gain;
    int sample_rate;
    size_t limiter_activations;
} SurroundUpmixMatrixState;

/*
 * Fixed matrix constants for reproducible output.
 * k=0.5 keeps a full-scale single-channel difference 6 dB below full scale.
 * The centre follows 0.707 * (L+R)/2.
 */
static inline void surround_matrix_init(
    SurroundUpmixMatrixState* state,
    int sample_rate
) {
    const double pi = 3.14159265358979323846;
    const double cutoff = 120.0;
    const double q = 0.70710678118654752440;
    const double omega = 2.0 * pi * cutoff / (double)sample_rate;
    const double cosine = cos(omega);
    const double alpha = sin(omega) / (2.0 * q);
    const double a0 = 1.0 + alpha;

    state->lfe.b0 = (float)(((1.0 - cosine) * 0.5) / a0);
    state->lfe.b1 = (float)((1.0 - cosine) / a0);
    state->lfe.b2 = state->lfe.b0;
    state->lfe.a1 = (float)((-2.0 * cosine) / a0);
    state->lfe.a2 = (float)((1.0 - alpha) / a0);
    state->lfe.x1 = 0.0f;
    state->lfe.x2 = 0.0f;
    state->lfe.y1 = 0.0f;
    state->lfe.y2 = 0.0f;
    state->surround_gain = 0.5f;
    state->sample_rate = sample_rate;
    state->limiter_activations = 0;
}

static inline float surround_matrix_limit(
    SurroundUpmixMatrixState* state,
    float value
) {
    if (!isfinite(value)) {
        ++state->limiter_activations;
        return 0.0f;
    }
    if (value > 1.0f) {
        ++state->limiter_activations;
        return 1.0f;
    }
    if (value < -1.0f) {
        ++state->limiter_activations;
        return -1.0f;
    }
    return value;
}

static inline float surround_matrix_lfe(
    SurroundMatrixBiquad* filter,
    float input
) {
    const float output =
        filter->b0 * input +
        filter->b1 * filter->x1 +
        filter->b2 * filter->x2 -
        filter->a1 * filter->y1 -
        filter->a2 * filter->y2;

    filter->x2 = filter->x1;
    filter->x1 = input;
    filter->y2 = filter->y1;
    filter->y1 = output;
    return output;
}

/*
 * Input and output are planar float arrays. Only input FL and FR are read.
 * All buffers are allocated by the caller; this function never allocates.
 *
 * Output order:
 *   5.1(back): FL FR FC LFE BL BR
 *   5.1(side): FL FR FC LFE SL SR
 *   7.1:       FL FR FC LFE BL BR SL SR
 *
 * The LFE biquad state persists between calls.
 */
static inline int surround_upmix_matrix_process(
    SurroundUpmixMatrixState* state,
    const float* const* input,
    int input_channels,
    int input_fl,
    int input_fr,
    float* const* output,
    int output_channels,
    SurroundMatrixLayout layout,
    int samples
) {
    int surround_left;
    int surround_right;

    if (state == NULL || input == NULL || output == NULL ||
        samples < 0 || input_channels < 2 ||
        input_fl < 0 || input_fr < 0 ||
        input_fl >= input_channels || input_fr >= input_channels ||
        state->sample_rate <= 0) {
        return 0;
    }

    if (layout == SURROUND_MATRIX_7_1 && output_channels == 8) {
        surround_left = 4;
        surround_right = 5;
    }
    else if ((layout == SURROUND_MATRIX_5_1_BACK ||
              layout == SURROUND_MATRIX_5_1_SIDE) &&
             output_channels == 6) {
        surround_left = 4;
        surround_right = 5;
    }
    else {
        return 0;
    }

    if (input[input_fl] == NULL || input[input_fr] == NULL) {
        return 0;
    }
    for (int channel = 0; channel < output_channels; ++channel) {
        if (output[channel] == NULL) {
            return 0;
        }
    }

    for (int sample = 0; sample < samples; ++sample) {
        const float left = input[input_fl][sample];
        const float right = input[input_fr][sample];
        const float sum = left + right;
        const float difference = left - right;

        output[0][sample] = surround_matrix_limit(state, left);
        output[1][sample] = surround_matrix_limit(state, right);
        output[2][sample] = surround_matrix_limit(
            state, 0.7071067811865475f * (sum * 0.5f));
        output[3][sample] = surround_matrix_limit(
            state, surround_matrix_lfe(&state->lfe, sum * 0.5f));
        output[surround_left][sample] = surround_matrix_limit(
            state, state->surround_gain * difference);
        output[surround_right][sample] = surround_matrix_limit(
            state, state->surround_gain * difference);

        if (layout == SURROUND_MATRIX_7_1) {
            output[6][sample] = output[4][sample];
            output[7][sample] = output[5][sample];
        }
    }

    return 1;
}

#ifdef __cplusplus
}
#endif

#endif
