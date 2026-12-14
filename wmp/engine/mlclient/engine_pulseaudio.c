#define _POSIX_C_SOURCE 200809L
#include "engine_pulseaudio.h"

#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *audio_out_h;
typedef int (*audio_out_create_new_fn)(unsigned int, int, int, audio_out_h *);
typedef int (*audio_out_prepare_fn)(audio_out_h);
typedef int (*audio_out_unprepare_fn)(audio_out_h);
typedef int (*audio_out_destroy_fn)(audio_out_h);
typedef int (*audio_out_write_fn)(audio_out_h, const void *, unsigned int);
typedef int (*audio_out_get_buffer_size_fn)(audio_out_h, int *);

typedef struct {
    void *library;
    audio_out_create_new_fn create_new;
    audio_out_prepare_fn prepare;
    audio_out_unprepare_fn unprepare;
    audio_out_destroy_fn destroy;
    audio_out_write_fn write;
    audio_out_get_buffer_size_fn get_buffer_size;
} pulseaudio_api_t;

typedef struct pcm_node {
    struct pcm_node *next;
    uint8_t *data;
    size_t size;
    uint64_t duration_ns;
} pcm_node_t;

/* Values match the public Tizen audio_io.h enum ABI used by the target
 * libcapi-media-audio-io.so.0 (channel family 0x80+, sample family 0x70+). */
enum {
    TIZEN_AUDIO_CHANNEL_MONO = 0x80,
    TIZEN_AUDIO_CHANNEL_STEREO = 0x81,
    TIZEN_AUDIO_CHANNEL_MULTI_6 = 0x85,
    TIZEN_AUDIO_CHANNEL_MULTI_8 = 0x87,
    TIZEN_AUDIO_SAMPLE_TYPE_S16_LE = 0x71
};

#define PULSE_QUEUE_MAX_DURATION_NS 500000000ull

static pulseaudio_api_t s_api;
static audio_out_h s_output;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cond = PTHREAD_COND_INITIALIZER;
static pthread_t s_worker;
static int s_worker_started;
static int s_prepared;
static int s_stopping;
static int s_failed;
static int s_sample_rate;
static int s_channels;
static int s_buffer_size;
static uint64_t s_queued_duration_ns;
static pcm_node_t *s_head;
static pcm_node_t *s_tail;
static pulseaudio_backend_error_cb s_error_cb;
static void *s_error_userdata;

static void log_error(const char *operation, int error)
{
    fprintf(stderr, "[pulseaudio] %s failed: %d\n", operation, error);
}

static int bind_symbol(void *library, const char *name, void *destination,
                       size_t destination_size)
{
    void *symbol;
    const char *error;
    (void)dlerror();
    symbol = dlsym(library, name);
    error = dlerror();
    if (error != NULL || symbol == NULL || destination_size != sizeof(symbol))
        return -1;
    memcpy(destination, &symbol, sizeof(symbol));
    return 0;
}

static int load_api(void)
{
    static const char *const names[] = {
        "libcapi-media-audio-io.so.0",
        "libcapi-media-audio-io.so"
    };
    unsigned i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        (void)dlerror();
        s_api.library = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (s_api.library != NULL) {
            fprintf(stderr, "[pulseaudio] loaded %s\n", names[i]);
            break;
        }
    }
    if (s_api.library == NULL) {
        const char *error = dlerror();
        fprintf(stderr, "[pulseaudio] library unavailable: %s\n",
                error != NULL ? error : "dlopen failed");
        return -1;
    }

#define RESOLVE(field, symbol) \
    do { \
        if (bind_symbol(s_api.library, symbol, &s_api.field, sizeof(s_api.field)) != 0) { \
            fprintf(stderr, "[pulseaudio] required symbol missing: %s\n", symbol); \
            return -1; \
        } \
    } while (0)

    RESOLVE(create_new, "audio_out_create_new");
    RESOLVE(prepare, "audio_out_prepare");
    RESOLVE(unprepare, "audio_out_unprepare");
    RESOLVE(destroy, "audio_out_destroy");
    RESOLVE(write, "audio_out_write");
    RESOLVE(get_buffer_size, "audio_out_get_buffer_size");
#undef RESOLVE
    return 0;
}

static void free_queue_locked(void)
{
    pcm_node_t *node = s_head;
    while (node != NULL) {
        pcm_node_t *next = node->next;
        free(node->data);
        free(node);
        node = next;
    }
    s_head = NULL;
    s_tail = NULL;
    s_queued_duration_ns = 0;
}

static int write_all(const pcm_node_t *node)
{
    size_t offset = 0;
    const size_t frame_bytes = (size_t)s_channels * sizeof(int16_t);

    while (offset < node->size) {
        const size_t remaining = node->size - offset;
        int written;
        if (remaining > UINT_MAX)
            return -1;
        written = s_api.write(s_output, node->data + offset,
                              (unsigned int)remaining);
        if (written <= 0 || (size_t)written > remaining ||
            ((size_t)written % frame_bytes) != 0)
            return written < 0 ? written : -1;
        offset += (size_t)written;
    }
    return 0;
}

static void *writer_thread(void *unused)
{
    (void)unused;
    for (;;) {
        pcm_node_t *node;
        int result;
        pulseaudio_backend_error_cb callback = NULL;
        void *callback_userdata = NULL;

        pthread_mutex_lock(&s_lock);
        while (s_head == NULL && !s_stopping)
            pthread_cond_wait(&s_cond, &s_lock);
        if (s_stopping) {
            pthread_mutex_unlock(&s_lock);
            break;
        }
        node = s_head;
        s_head = node->next;
        if (s_head == NULL)
            s_tail = NULL;
        pthread_mutex_unlock(&s_lock);

        result = write_all(node);
        pthread_mutex_lock(&s_lock);
        if (result == 0) {
            if (s_queued_duration_ns >= node->duration_ns)
                s_queued_duration_ns -= node->duration_ns;
            else
                s_queued_duration_ns = 0;
        } else {
            int closing = s_stopping;
            s_failed = 1;
            s_stopping = 1;
            free_queue_locked();
            if (!closing) {
                callback = s_error_cb;
                callback_userdata = s_error_userdata;
            }
            pthread_cond_broadcast(&s_cond);
        }
        pthread_mutex_unlock(&s_lock);
        free(node->data);
        free(node);

        if (result != 0) {
            log_error("audio_out_write", result);
            if (callback != NULL)
                callback(result, callback_userdata);
            break;
        }
    }
    return NULL;
}

static int channel_enum_for_count(int channels)
{
    switch (channels) {
    case 1: return TIZEN_AUDIO_CHANNEL_MONO;
    case 2: return TIZEN_AUDIO_CHANNEL_STEREO;
    case 6: return TIZEN_AUDIO_CHANNEL_MULTI_6;
    case 8: return TIZEN_AUDIO_CHANNEL_MULTI_8;
    default: return -1;
    }
}

static void reorder_pcm(int16_t *destination, const int16_t *source,
                        int samples, int channels)
{
    static const unsigned char map_6[6] = { 0, 1, 4, 5, 2, 3 };
    static const unsigned char map_8[8] = { 0, 1, 4, 5, 2, 3, 6, 7 };
    const unsigned char *map = channels == 6 ? map_6 : map_8;
    int sample;
    int channel;

    if (channels <= 2) {
        memcpy(destination, source, (size_t)samples * (size_t)channels * sizeof(int16_t));
        return;
    }
    for (sample = 0; sample < samples; ++sample) {
        for (channel = 0; channel < channels; ++channel) {
            destination[(size_t)sample * (size_t)channels + (size_t)channel] =
                source[(size_t)sample * (size_t)channels + map[channel]];
        }
    }
}

int pulseaudio_backend_open(int sample_rate, int channels,
                            pulseaudio_backend_error_cb error_cb, void *userdata)
{
    int channel_enum;
    int result;

    pulseaudio_backend_close();
    channel_enum = channel_enum_for_count(channels);
    if (sample_rate < 8000 || sample_rate > 192000 || channel_enum < 0) {
        fprintf(stderr, "[pulseaudio] unsupported PCM format: %d Hz, %d channels\n",
                sample_rate, channels);
        return -1;
    }
    if (load_api() != 0) {
        pulseaudio_backend_close();
        return -1;
    }

    result = s_api.create_new((unsigned int)sample_rate, channel_enum,
                              TIZEN_AUDIO_SAMPLE_TYPE_S16_LE, &s_output);
    if (result != 0 || s_output == NULL) {
        log_error("audio_out_create_new", result);
        pulseaudio_backend_close();
        return -1;
    }
    result = s_api.get_buffer_size(s_output, &s_buffer_size);
    if (result != 0 || s_buffer_size <= 0) {
        log_error("audio_out_get_buffer_size", result);
        pulseaudio_backend_close();
        return -1;
    }

    s_sample_rate = sample_rate;
    s_channels = channels;
    s_error_cb = error_cb;
    s_error_userdata = userdata;
    s_stopping = 0;
    s_failed = 0;
    s_queued_duration_ns = 0;

    result = pthread_create(&s_worker, NULL, writer_thread, NULL);
    if (result != 0) {
        log_error("pthread_create", result);
        pulseaudio_backend_close();
        return -1;
    }
    s_worker_started = 1;

    result = s_api.prepare(s_output);
    if (result != 0) {
        log_error("audio_out_prepare", result);
        pulseaudio_backend_close();
        return -1;
    }
    s_prepared = 1;
    fprintf(stderr,
            "[pulseaudio] output prepared: %d Hz, %d channels, S16LE, buffer=%d bytes\n",
            s_sample_rate, s_channels, s_buffer_size);
    return 0;
}

int pulseaudio_backend_write(const int16_t *pcm, int samples_per_channel)
{
    pcm_node_t *node;
    size_t byte_count;
    uint64_t duration_ns;

    if (pcm == NULL || samples_per_channel <= 0 ||
        s_sample_rate <= 0 || s_channels <= 0)
        return -1;
    if ((size_t)samples_per_channel >
        SIZE_MAX / ((size_t)s_channels * sizeof(int16_t)))
        return -1;

    byte_count = (size_t)samples_per_channel * (size_t)s_channels * sizeof(int16_t);
    duration_ns = (uint64_t)samples_per_channel * 1000000000ull /
                  (uint64_t)s_sample_rate;
    if (duration_ns == 0 || duration_ns > PULSE_QUEUE_MAX_DURATION_NS ||
        byte_count > UINT_MAX)
        return -1;

    node = (pcm_node_t *)calloc(1, sizeof(*node));
    if (node == NULL)
        return -1;
    node->data = (uint8_t *)malloc(byte_count);
    if (node->data == NULL) {
        free(node);
        return -1;
    }
    reorder_pcm((int16_t *)node->data, pcm, samples_per_channel, s_channels);
    node->size = byte_count;
    node->duration_ns = duration_ns;

    pthread_mutex_lock(&s_lock);
    if (s_stopping || s_failed || !s_worker_started ||
        duration_ns > PULSE_QUEUE_MAX_DURATION_NS - s_queued_duration_ns) {
        pthread_mutex_unlock(&s_lock);
        free(node->data);
        free(node);
        return -1;
    }
    if (s_tail != NULL)
        s_tail->next = node;
    else
        s_head = node;
    s_tail = node;
    s_queued_duration_ns += duration_ns;
    pthread_cond_signal(&s_cond);
    pthread_mutex_unlock(&s_lock);
    return 0;
}

void pulseaudio_backend_close(void)
{
    audio_out_h output;
    void *library;
    int prepared;
    int worker_started;
    pthread_t worker;
    audio_out_unprepare_fn unprepare_fn;
    audio_out_destroy_fn destroy_fn;

    pthread_mutex_lock(&s_lock);
    s_stopping = 1;
    pthread_cond_broadcast(&s_cond);
    worker_started = s_worker_started;
    worker = s_worker;
    pthread_mutex_unlock(&s_lock);

    if (worker_started && !pthread_equal(pthread_self(), worker))
        (void)pthread_join(worker, NULL);

    pthread_mutex_lock(&s_lock);
    free_queue_locked();
    output = s_output;
    library = s_api.library;
    prepared = s_prepared;
    unprepare_fn = s_api.unprepare;
    destroy_fn = s_api.destroy;
    memset(&s_api, 0, sizeof(s_api));
    s_output = NULL;
    s_worker_started = 0;
    s_prepared = 0;
    s_stopping = 0;
    s_failed = 0;
    s_sample_rate = 0;
    s_channels = 0;
    s_buffer_size = 0;
    s_error_cb = NULL;
    s_error_userdata = NULL;
    pthread_mutex_unlock(&s_lock);

    if (output != NULL && prepared && unprepare_fn != NULL) {
        int rc = unprepare_fn(output);
        if (rc != 0) log_error("audio_out_unprepare", rc);
    }
    if (output != NULL && destroy_fn != NULL) {
        int rc = destroy_fn(output);
        if (rc != 0) log_error("audio_out_destroy", rc);
    }
    if (library != NULL)
        (void)dlclose(library);
}
