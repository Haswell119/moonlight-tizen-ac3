#ifndef ENGINE_PULSEAUDIO_H
#define ENGINE_PULSEAUDIO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*pulseaudio_backend_error_cb)(int error_code, void *userdata);

int pulseaudio_backend_open(int sample_rate, int channels,
                            pulseaudio_backend_error_cb error_cb, void *userdata);
int pulseaudio_backend_write(const int16_t *pcm, int samples_per_channel);
void pulseaudio_backend_close(void);

#ifdef __cplusplus
}
#endif

#endif
