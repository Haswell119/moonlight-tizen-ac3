#include "../wasm/surround_upmix_matrix.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RATE 48000
#define PI 3.14159265358979323846
#define MAX_SAMPLES 4800

static void check(int condition, const char* message) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static double energy(const float* samples, int count) {
    double sum = 0.0;
    for (int i = 0; i < count; ++i) {
        sum += (double)samples[i] * samples[i];
    }
    return sum / count;
}

static void make_sine(
    float* output,
    int count,
    double frequency,
    double amplitude
) {
    for (int i = 0; i < count; ++i) {
        output[i] = (float)(
            amplitude * sin(2.0 * PI * frequency * i / RATE));
    }
}

static void clear_planes(
    float planes[8][MAX_SAMPLES],
    int channels,
    int samples
) {
    for (int channel = 0; channel < channels; ++channel) {
        memset(planes[channel], 0, (size_t)samples * sizeof(float));
    }
}

static void test_discard_non_front_channels(void) {
    enum { SAMPLES = MAX_SAMPLES };
    float input_storage[8][SAMPLES] = {{0}};
    float output_storage[8][SAMPLES] = {{0}};
    const float* input[8];
    float* output[6];

    for (int channel = 0; channel < 8; ++channel) {
        input[channel] = input_storage[channel];
    }
    for (int channel = 0; channel < 6; ++channel) {
        output[channel] = output_storage[channel];
    }

    /* FC, LFE, BL, BR, SL and SR must all be discarded. */
    const int source_channels[] = {2, 3, 4, 5, 6, 7};
    for (size_t source = 0;
         source < sizeof(source_channels) / sizeof(source_channels[0]);
         ++source) {
        clear_planes(input_storage, 8, SAMPLES);
        clear_planes(output_storage, 6, SAMPLES);
        make_sine(input_storage[source_channels[source]], SAMPLES, 997.0, 0.5);

        SurroundUpmixMatrixState state;
        surround_matrix_init(&state, RATE);
        check(surround_upmix_matrix_process(
            &state, input, 8, 0, 1, output, 6,
            SURROUND_MATRIX_5_1_BACK, SAMPLES),
            "5.1 matrix processing rejected valid input");

        for (int channel = 0; channel < 6; ++channel) {
            check(energy(output_storage[channel], SAMPLES) < 1e-12,
                "non-FL/FR input channel leaked into matrix output");
        }
    }
}

static void test_front_matrix_gain_and_energy(void) {
    enum { SAMPLES = MAX_SAMPLES };
    float input_storage[8][SAMPLES] = {{0}};
    float output_storage[8][SAMPLES] = {{0}};
    const float* input[6];
    float* output[6];

    for (int channel = 0; channel < 6; ++channel) {
        input[channel] = input_storage[channel];
        output[channel] = output_storage[channel];
    }

    SurroundUpmixMatrixState state;
    surround_matrix_init(&state, RATE);
    make_sine(input_storage[0], SAMPLES, 60.0, 0.4);

    check(surround_upmix_matrix_process(
        &state, input, 6, 0, 1, output, 6,
        SURROUND_MATRIX_5_1_BACK, SAMPLES),
        "left-only 5.1 matrix processing failed");

    check(energy(output_storage[0], SAMPLES) > 0.07,
        "FL passthrough gain is incorrect");
    check(energy(output_storage[1], SAMPLES) < 1e-12,
        "FR must remain silent for left-only input");
    check(energy(output_storage[2], SAMPLES) > 0.008 &&
          energy(output_storage[2], SAMPLES) < 0.012,
        "centre gain does not match 0.707*(L+R)/2");
    check(energy(output_storage[4], SAMPLES) > 0.015 &&
          energy(output_storage[4], SAMPLES) < 0.025,
        "surround difference gain k=0.5 is incorrect");
    check(energy(output_storage[3], SAMPLES) > 0.005,
        "low-frequency left input did not reach LFE");

    for (int channel = 0; channel < 6; ++channel) {
        for (int sample = 0; sample < SAMPLES; ++sample) {
            check(fabsf(output_storage[channel][sample]) <= 1.0f,
                "matrix output exceeded normalized full scale");
        }
    }
}

static void test_lfe_lowpass(void) {
    enum { SAMPLES = MAX_SAMPLES };
    float input_storage[8][SAMPLES] = {{0}};
    float output_storage[8][SAMPLES] = {{0}};
    const float* input[6];
    float* output[6];

    for (int channel = 0; channel < 6; ++channel) {
        input[channel] = input_storage[channel];
        output[channel] = output_storage[channel];
    }

    SurroundUpmixMatrixState low_state;
    SurroundUpmixMatrixState high_state;
    surround_matrix_init(&low_state, RATE);
    surround_matrix_init(&high_state, RATE);

    make_sine(input_storage[0], SAMPLES, 60.0, 0.5);
    make_sine(input_storage[1], SAMPLES, 60.0, 0.5);
    check(surround_upmix_matrix_process(
        &low_state, input, 6, 0, 1, output, 6,
        SURROUND_MATRIX_5_1_BACK, SAMPLES),
        "60 Hz LFE processing failed");
    const double low_energy = energy(output_storage[3], SAMPLES);

    clear_planes(input_storage, 6, SAMPLES);
    clear_planes(output_storage, 6, SAMPLES);
    make_sine(input_storage[0], SAMPLES, 1000.0, 0.5);
    make_sine(input_storage[1], SAMPLES, 1000.0, 0.5);
    check(surround_upmix_matrix_process(
        &high_state, input, 6, 0, 1, output, 6,
        SURROUND_MATRIX_5_1_BACK, SAMPLES),
        "1 kHz LFE processing failed");
    const double high_energy = energy(output_storage[3], SAMPLES);

    check(low_energy > high_energy * 20.0,
        "120 Hz LFE low-pass does not sufficiently attenuate 1 kHz");
}

static void test_71_layout(void) {
    enum { SAMPLES = MAX_SAMPLES };
    float input_storage[8][SAMPLES] = {{0}};
    float output_storage[8][SAMPLES] = {{0}};
    const float* input[8];
    float* output[8];

    for (int channel = 0; channel < 8; ++channel) {
        input[channel] = input_storage[channel];
        output[channel] = output_storage[channel];
    }

    SurroundUpmixMatrixState state;
    surround_matrix_init(&state, RATE);
    make_sine(input_storage[0], SAMPLES, 400.0, 0.3);
    check(surround_upmix_matrix_process(
        &state, input, 8, 0, 1, output, 8,
        SURROUND_MATRIX_7_1, SAMPLES),
        "7.1 matrix processing failed");

    for (int channel = 4; channel < 8; ++channel) {
        check(energy(output_storage[channel], SAMPLES) > 0.005,
            "7.1 surround mapping is incomplete");
    }
    check(memcmp(output_storage[4], output_storage[6],
                 SAMPLES * sizeof(float)) == 0 &&
          memcmp(output_storage[5], output_storage[7],
                 SAMPLES * sizeof(float)) == 0,
        "7.1 back/side channel order or gain differs");
}

static void test_biquad_continuity_across_packets(void) {
    enum { TOTAL = 1440, BLOCK = 240 };
    float input_storage[2][TOTAL] = {{0}};
    float whole_storage[6][TOTAL] = {{0}};
    float split_storage[6][TOTAL] = {{0}};
    const float* input[2] = {input_storage[0], input_storage[1]};
    float* whole_output[6];

    for (int channel = 0; channel < 6; ++channel) {
        whole_output[channel] = whole_storage[channel];
    }

    make_sine(input_storage[0], TOTAL, 60.0, 0.4);
    make_sine(input_storage[1], TOTAL, 45.0, 0.2);

    SurroundUpmixMatrixState whole_state;
    SurroundUpmixMatrixState split_state;
    surround_matrix_init(&whole_state, RATE);
    surround_matrix_init(&split_state, RATE);

    check(surround_upmix_matrix_process(
        &whole_state, input, 2, 0, 1, whole_output, 6,
        SURROUND_MATRIX_5_1_SIDE, TOTAL),
        "whole-buffer matrix processing failed");

    for (int offset = 0; offset < TOTAL; offset += BLOCK) {
        const float* packet_input[2] = {
            input_storage[0] + offset,
            input_storage[1] + offset
        };
        float* packet_output[6];
        for (int channel = 0; channel < 6; ++channel) {
            packet_output[channel] = split_storage[channel] + offset;
        }

        check(surround_upmix_matrix_process(
            &split_state, packet_input, 2, 0, 1, packet_output, 6,
            SURROUND_MATRIX_5_1_SIDE, BLOCK),
            "split-packet matrix processing failed");
    }

    for (int channel = 0; channel < 6; ++channel) {
        check(memcmp(whole_storage[channel], split_storage[channel],
                     TOTAL * sizeof(float)) == 0,
            "biquad state was not continuous across packet boundaries");
    }
}


static void test_full_scale_lfe_and_limiter_headroom(void) {
    enum { SAMPLES = MAX_SAMPLES };
    const double frequencies[] = {
        20.0, 40.0, 60.0, 80.0, 120.0, 180.0, 250.0,
        400.0, 600.0, 1000.0, 2000.0, 4000.0, 8000.0
    };
    float input_storage[2][SAMPLES] = {{0}};
    float output_storage[6][SAMPLES] = {{0}};
    const float* input[2] = {input_storage[0], input_storage[1]};
    float* output[6];
    for (int channel = 0; channel < 6; ++channel) {
        output[channel] = output_storage[channel];
    }

    size_t total_limiter_activations = 0;
    for (size_t frequency = 0;
         frequency < sizeof(frequencies) / sizeof(frequencies[0]);
         ++frequency) {
        SurroundUpmixMatrixState state;
        surround_matrix_init(&state, RATE);
        make_sine(input_storage[0], SAMPLES, frequencies[frequency], 1.0);
        memcpy(input_storage[1], input_storage[0],
               SAMPLES * sizeof(float));

        check(surround_upmix_matrix_process(
            &state, input, 2, 0, 1, output, 6,
            SURROUND_MATRIX_5_1_BACK, SAMPLES),
            "full-scale in-phase sweep processing failed");

        for (int channel = 0; channel < 6; ++channel) {
            for (int sample = 0; sample < SAMPLES; ++sample) {
                check(fabsf(output_storage[channel][sample]) <= 1.0f,
                    "full-scale in-phase sweep exceeded normalized full scale");
            }
        }
        check(state.limiter_activations == 0,
            "limiter activated during normal full-scale in-phase sweep");
        check(state.lfe.y1 <= 1.0f && state.lfe.y1 >= -1.0f,
            "LFE biquad state exceeded normalized full scale");
        total_limiter_activations += state.limiter_activations;
    }
    check(total_limiter_activations == 0,
        "normal full-scale sweep unexpectedly activated limiter");

    /* Deliberately invalid over-range input proves the guard still works. */
    {
        enum { EXCEPTIONAL_SAMPLES = 32 };
        float exceptional_input[2][EXCEPTIONAL_SAMPLES];
        float exceptional_output[6][EXCEPTIONAL_SAMPLES];
        const float* exceptional_planes[2] = {
            exceptional_input[0], exceptional_input[1]
        };
        float* exceptional_out[6];
        for (int sample = 0; sample < EXCEPTIONAL_SAMPLES; ++sample) {
            exceptional_input[0][sample] = 1.5f;
            exceptional_input[1][sample] = -1.5f;
        }
        for (int channel = 0; channel < 6; ++channel) {
            exceptional_out[channel] = exceptional_output[channel];
        }
        SurroundUpmixMatrixState state;
        surround_matrix_init(&state, RATE);
        check(surround_upmix_matrix_process(
            &state, exceptional_planes, 2, 0, 1, exceptional_out, 6,
            SURROUND_MATRIX_5_1_BACK, EXCEPTIONAL_SAMPLES),
            "exceptional limiter test processing failed");
        check(state.limiter_activations == (size_t)EXCEPTIONAL_SAMPLES * 4,
            "limiter activation counter did not count each clipped sample");
        for (int channel = 0; channel < 6; ++channel) {
            for (int sample = 0; sample < EXCEPTIONAL_SAMPLES; ++sample) {
                check(fabsf(exceptional_output[channel][sample]) <= 1.0f,
                    "exceptional limiter failed to clamp output");
            }
        }
        total_limiter_activations += state.limiter_activations;
    }
    printf("PASS: limiter activations: %lu normal, %lu deliberate exceptional\\n",
        (unsigned long)(total_limiter_activations -
            (size_t)32 * 4), (unsigned long)((size_t)32 * 4));
}

static void test_maximum_stereo_difference_passthrough(void) {
    enum { SAMPLES = 128 };
    float input_storage[2][SAMPLES];
    float output_storage[6][SAMPLES];
    const float* input[2] = {input_storage[0], input_storage[1]};
    float* output[6];
    for (int channel = 0; channel < 6; ++channel) {
        output[channel] = output_storage[channel];
    }

    for (int polarity = 0; polarity < 2; ++polarity) {
        const float left = polarity == 0 ? 1.0f : -1.0f;
        const float right = -left;
        for (int sample = 0; sample < SAMPLES; ++sample) {
            input_storage[0][sample] = left;
            input_storage[1][sample] = right;
        }
        SurroundUpmixMatrixState state;
        surround_matrix_init(&state, RATE);
        check(surround_upmix_matrix_process(
            &state, input, 2, 0, 1, output, 6,
            SURROUND_MATRIX_5_1_BACK, SAMPLES),
            "maximum-difference matrix processing failed");
        for (int sample = 0; sample < SAMPLES; ++sample) {
            check(output_storage[0][sample] == left &&
                  output_storage[1][sample] == right,
                "FL/FR passthrough changed full-scale input");
            check(output_storage[4][sample] == left &&
                  output_storage[5][sample] == left,
                "surround gain at maximum difference is not exactly +/-1");
        }
        check(state.limiter_activations == 0,
            "limiter activated for valid maximum-difference input");
    }
}

int main(void) {
    test_discard_non_front_channels();
    test_front_matrix_gain_and_energy();
    test_lfe_lowpass();
    test_71_layout();
    test_biquad_continuity_across_packets();
    test_full_scale_lfe_and_limiter_headroom();
    test_maximum_stereo_difference_passthrough();
    puts("PASS: matrix gain, channel isolation, 5.1/7.1 layout and biquad continuity");
    return 0;
}
