#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int dolby_pcm_decoder_init(int eac3, int output_channels);
int dolby_pcm_decoder_init_opus(const void *opus_configuration, int output_channels);
int dolby_pcm_decoder_init_pulseaudio(int eac3, int output_channels, int output_sample_rate);
int dolby_pcm_decoder_init_pulseaudio_opus(const void *opus_configuration,
    int output_channels, int output_sample_rate);
int dolby_pcm_decoder_set_upmix_enabled(int enabled);
int dolby_pcm_decoder_get_upmix_failure(int* failure_code, uint32_t* failure_count);
int dolby_pcm_decoder_process(const uint8_t* data, int size, int collect_stats,
    const int16_t** pcm, int* samples_per_channel);
uint32_t dolby_pcm_decoder_average_latency_us(void);
void dolby_pcm_decoder_cleanup(void);
#ifdef __cplusplus
}
#endif
