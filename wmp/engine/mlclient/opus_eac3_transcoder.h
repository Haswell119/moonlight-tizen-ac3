#ifndef OPUS_EAC3_TRANSCODER_H
#define OPUS_EAC3_TRANSCODER_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int opus_eac3_transcoder_init(const void *opus_configuration, int channels);
int opus_eac3_transcoder_process(const uint8_t *data, int size, int collect_stats,
    const uint8_t **packet_data, int *packet_sizes,
    int packet_capacity, int *packet_count);
int opus_eac3_transcoder_set_upmix_enabled(int enabled);
int opus_eac3_transcoder_frame_samples(void);
int opus_eac3_transcoder_get_upmix_failure(int *failure_code, uint32_t *failure_count);
int opus_eac3_transcoder_get_upmix_failure_diagnostic(
    int *failure_code, int *failure_stage, int *failure_av_error);
uint32_t opus_eac3_transcoder_average_latency_us(void);
void opus_eac3_transcoder_cleanup(void);
#ifdef __cplusplus
}
#endif
#endif
