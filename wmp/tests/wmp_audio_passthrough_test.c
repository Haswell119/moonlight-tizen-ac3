#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

#include "Limelight.h"
#include "esplus_player.h"
#include "../engine/mlclient/esplus_stats.h"
int esplus_low_latency_mode_active(void) { return 0; }
/* This routing harness runs with the production default: Legacy disabled. */
int esplus_legacy_mode_active(void) { return 0; }

#include "../engine/mlclient/audio_opus.c"
#include "opus_multistream.h"

esplus_stats_t esplus_stats;
volatile int esplus_performance_stats_enabled;

/* audio_opus.c is compiled directly into this isolated WMP test translation
 * unit. Keep the preroll telemetry and session-state dependencies local to
 * the harness instead of linking the full ESPlus player implementation. */
unsigned esplus_player_generation(void) { return 0; }

void esplus_audio_preroll_record(uint32_t bytes, uint32_t codec)
{
    (void)bytes;
    (void)codec;
}

void ml_engine_notify_audio_ready(void) {}
void ml_engine_notify_surround_upmix_applied(uint64_t request_id, int enabled, int success)
{
    (void)request_id;
    (void)enabled;
    (void)success;
}
static int g_video_renderer_error_count;
void LiReportVideoRendererError(void) { ++g_video_renderer_error_count; }

static int g_fallback_ready, g_fallback_blocked;
static int g_pulseaudio_open_calls, g_pulseaudio_write_calls, g_pulseaudio_close_calls;
static int g_pulseaudio_open_result, g_pulseaudio_sample_rate, g_pulseaudio_channels;
static int g_pulseaudio_write_result;
static pulseaudio_backend_error_cb g_pulseaudio_error_callback;
static void *g_pulseaudio_error_userdata;

static int g_transcoder_init_result, g_transcoder_init_calls, g_transcoder_init_channels;
static int g_transcoder_cleanup_calls;
static int g_dolby_decoder_init_calls, g_dolby_decoder_process_calls;
static int g_dolby_decoder_eac3, g_dolby_decoder_channels;
static int g_opus_ffmpeg_init_calls, g_decoder_is_opus;
static int16_t g_fake_dolby_pcm[1536 * 8];
static unsigned char g_fake_eac3_packet[] = { 0x0b, 0x77, 0x01, 0x02, 0x03, 0x04 };

#ifndef MOONLIGHT_REAL_TRANSCODER
int opus_eac3_transcoder_init(const void *configuration, int channels)
{
    (void)configuration;
    g_transcoder_init_channels = channels;
    ++g_transcoder_init_calls;
    return g_transcoder_init_result;
}
int opus_eac3_transcoder_process(const uint8_t *data, int size, int collect_stats,
    const uint8_t **packet_data, int *packet_sizes,
    int packet_capacity, int *packet_count)
{
    (void)data; (void)size; (void)collect_stats;
    if (!packet_data || !packet_sizes || !packet_count || packet_capacity < 1)
        return -1;
    packet_data[0] = g_fake_eac3_packet;
    packet_sizes[0] = (int)sizeof(g_fake_eac3_packet);
    *packet_count = 1;
    return 0;
}
int opus_eac3_transcoder_set_upmix_enabled(int enabled)
{
    (void)enabled;
    return 0;
}
int opus_eac3_transcoder_frame_samples(void) { return 1536; }
uint32_t opus_eac3_transcoder_average_latency_us(void) { return 2300; }
void opus_eac3_transcoder_cleanup(void) { ++g_transcoder_cleanup_calls; }

/* audio_opus.c queries these 2b status APIs, but this routing harness does not
 * exercise failure notification. Model a successful query with no failure. */
int opus_eac3_transcoder_get_upmix_failure(int *failure_code, uint32_t *failure_count)
{
    if (failure_code) *failure_code = 0;
    if (failure_count) *failure_count = 0;
    return 0;
}
int opus_eac3_transcoder_get_upmix_failure_diagnostic(
    int *failure_code, int *failure_stage, int *failure_av_error)
{
    if (!failure_code || !failure_stage || !failure_av_error) return -1;
    *failure_code = 0;
    *failure_stage = 0;
    *failure_av_error = 0;
    return 0;
}

#endif

int dolby_pcm_decoder_init_opus(const void *configuration, int channels)
{
    assert(configuration != NULL);
    ++g_dolby_decoder_init_calls;
    ++g_opus_ffmpeg_init_calls;
    g_decoder_is_opus = 1;
    g_dolby_decoder_eac3 = 0;
    g_dolby_decoder_channels = channels;
    return 0;
}
int dolby_pcm_decoder_init(int eac3, int channels)
{
    ++g_dolby_decoder_init_calls;
    g_decoder_is_opus = 0;
    g_dolby_decoder_eac3 = eac3;
    g_dolby_decoder_channels = channels;
    return 0;
}
int dolby_pcm_decoder_init_pulseaudio(int eac3, int channels, int sample_rate)
{
    assert(sample_rate == 48000);
    return dolby_pcm_decoder_init(eac3, channels);
}
int dolby_pcm_decoder_init_pulseaudio_opus(
    const void *configuration, int channels, int sample_rate)
{
    assert(configuration != NULL);
    assert(sample_rate == ((const OPUS_MULTISTREAM_CONFIGURATION *)configuration)->sampleRate);
    return dolby_pcm_decoder_init_opus(configuration, channels);
}
int pulseaudio_backend_open(int sample_rate, int channels,
                            pulseaudio_backend_error_cb error_cb, void *userdata)
{
    g_pulseaudio_error_callback = error_cb;
    g_pulseaudio_error_userdata = userdata;
    ++g_pulseaudio_open_calls;
    g_pulseaudio_sample_rate = sample_rate;
    g_pulseaudio_channels = channels;
    return g_pulseaudio_open_result;
}
int pulseaudio_backend_write(const int16_t *pcm, int samples_per_channel)
{
    assert(pcm != NULL && samples_per_channel > 0);
    ++g_pulseaudio_write_calls;
    return g_pulseaudio_write_result;
}
void pulseaudio_backend_close(void) { ++g_pulseaudio_close_calls; }
void pulseaudio_backend_get_last_error(char *operation, size_t operation_size,
                                       int *error_code)
{
    if (operation != NULL && operation_size > 0)
        operation[0] = '\0';
    if (error_code != NULL)
        *error_code = 0;
}
void mldiag_pulseaudio_error(const char *operation, int error_code,
                             int channels, int sample_rate)
{
    (void)operation;
    (void)error_code;
    (void)channels;
    (void)sample_rate;
}
int dolby_pcm_decoder_process(const uint8_t *data, int size, int collect_stats,
    const int16_t **pcm, int *samples_per_channel)
{
    (void)data; (void)size; (void)collect_stats;
    ++g_dolby_decoder_process_calls;
    *pcm = g_fake_dolby_pcm;
    *samples_per_channel = g_decoder_is_opus ? 480 : 1536;
    return 0;
}
int dolby_pcm_decoder_set_upmix_enabled(int enabled)
{
    (void)enabled;
    return 0;
}
uint32_t dolby_pcm_decoder_average_latency_us(void) { return 1700; }
void dolby_pcm_decoder_cleanup(void) {}

int dolby_pcm_decoder_get_upmix_failure(int *failure_code, uint32_t *failure_count)
{
    if (failure_code) *failure_code = 0;
    if (failure_count) *failure_count = 0;
    return 0;
}


int esplus_opus_fallback_ready(void) { return g_fallback_ready; }


static int g_ac3, g_eac3, g_submit_count, g_registration_result, g_audio_registered;
static int g_next_submit_status = -1;
static unsigned char g_submitted_first_byte[32];
static uint64_t g_submitted_pts[32];
static uint64_t g_clock_pts_ns;
static wmp_esplus_audio_info_t g_audio_info;
static wmp_esplus_packet_t g_last_packet;

/* Match AudioStream.c::submitAudioSample(): the metadata callback immediately
 * follows the legacy decode callback on the same thread. The routing tests do
 * not inspect metadata, so NULL is sufficient while still releasing the
 * lifecycle hand-off token owned by audio_opus.c. */
static void submit_audio_sample(PAUDIO_RENDERER_CALLBACKS callbacks,
                                char *data, int length)
{
    callbacks->decodeAndPlaySample(data, length);
    assert(callbacks->decodeAndPlaySampleWithMetadata != NULL);
    callbacks->decodeAndPlaySampleWithMetadata(data, length, NULL);
}

bool LiIsAc3AudioNegotiated(void) { return g_ac3 != 0; }
bool LiIsEac3AudioNegotiated(void) { return g_eac3 != 0; }
void LiInitializeAudioCallbacks(PAUDIO_RENDERER_CALLBACKS callbacks)
{ memset(callbacks, 0, sizeof(*callbacks)); }
int esplus_create_open(void) { return 1; }
int esplus_set_audio_info(const wmp_esplus_audio_info_t *info)
{
    uint32_t codec = 0;
    g_audio_info = *info;
    g_audio_registered = 1;
    if (g_registration_result == 0) {
        switch (info->mime_type) {
        case WMP_ESPLUS_AUDIO_MIME_OPUS: codec = 1; break;
        case WMP_ESPLUS_AUDIO_MIME_AC3: codec = 2; break;
        case WMP_ESPLUS_AUDIO_MIME_EAC3: codec = 3; break;
        case WMP_ESPLUS_AUDIO_MIME_PCM_S16LE: codec = 4; break;
        default: codec = 0; break;
        }
        __atomic_store_n(&esplus_stats.audio_codec, codec, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_channels, info->channels, __ATOMIC_RELAXED);
    }
    return g_registration_result;
}
void esplus_audio_registration_complete(int success)
{ if (success) assert(g_audio_registered || g_pulseaudio_open_calls > 0); }
uint64_t esplus_stream_clock_pts_ns(void) { return g_clock_pts_ns; }
/* This isolated audio-routing harness controls the shared clock explicitly.
 * The lifecycle harness links esplus_player.c and tests the real clock start. */
void esplus_stream_clock_start(void)
{
    /* Model the real clock-start API: the first audio packet can establish
     * a non-zero shared-clock origin even when video has not arrived. */
    if (g_clock_pts_ns == 0) g_clock_pts_ns = 1;
}
wmp_esplus_submit_result_t esplus_submit(const wmp_esplus_packet_t *packet)
{
    wmp_esplus_submit_result_t result;
    if (g_fallback_blocked) {
        result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
        result.raw_status = 0;
        return result;
    }
    if (g_next_submit_status >= 0) {
        result.status = (wmp_esplus_submit_status_e)g_next_submit_status;
        result.raw_status = result.status == WMP_ESPLUS_SUBMIT_BACKPRESSURE ? 3 : 0;
        g_next_submit_status = -1;
        if (result.status != WMP_ESPLUS_SUBMIT_SUCCESS)
            return result;
    }
    result.status = WMP_ESPLUS_SUBMIT_SUCCESS;
    result.raw_status = 4;
    g_last_packet = *packet;
    if (g_submit_count < (int)(sizeof(g_submitted_first_byte) / sizeof(g_submitted_first_byte[0]))) {
        g_submitted_first_byte[g_submit_count] =
            packet->size ? ((const unsigned char *)packet->data)[0] : 0;
        g_submitted_pts[g_submit_count] = packet->pts_ns;
    }
    ++g_submit_count;
    return result;
}

static void reset_capture(void)
{
    /* Keep each routing scenario independent of the playback mode selected by the previous test. */
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_DIRECT);
    memset(&g_audio_info, 0, sizeof(g_audio_info));
    memset(&g_last_packet, 0, sizeof(g_last_packet));
    g_submit_count = 0;
    memset(g_submitted_first_byte, 0, sizeof(g_submitted_first_byte));
    memset(g_submitted_pts, 0, sizeof(g_submitted_pts));
    g_next_submit_status = -1;
    g_registration_result = 0;
    g_audio_registered = 0;
    g_clock_pts_ns = 0;
    g_fallback_ready = 0;
    g_fallback_blocked = 0;
    g_transcoder_init_result = 0;
    g_transcoder_init_calls = 0;
    g_transcoder_init_channels = 0;
    g_transcoder_cleanup_calls = 0;
    g_video_renderer_error_count = 0;
    g_pulseaudio_open_calls = 0;
    g_pulseaudio_write_calls = 0;
    g_pulseaudio_close_calls = 0;
    g_pulseaudio_open_result = 0;
    g_pulseaudio_write_result = 0;
    g_pulseaudio_error_callback = NULL;
    g_pulseaudio_error_userdata = NULL;
    g_pulseaudio_sample_rate = 0;
    g_pulseaudio_channels = 0;
    g_dolby_decoder_init_calls = 0;
    g_dolby_decoder_process_calls = 0;
    g_dolby_decoder_eac3 = 0;
    g_dolby_decoder_channels = 0;
    g_opus_ffmpeg_init_calls = 0;
    g_decoder_is_opus = 0;
}

typedef struct {
    int channels;
    int audio_configuration;
} audio_test_layout_t;

/* Exercise the layouts defined by Moonlight Common C. */
static const audio_test_layout_t g_audio_layouts[] = {
    { 2, AUDIO_CONFIGURATION_STEREO },
    { 6, AUDIO_CONFIGURATION_51_SURROUND },
    { 8, AUDIO_CONFIGURATION_71_SURROUND },
};

static void make_opus_config(OPUS_MULTISTREAM_CONFIGURATION *opus, int channels)
{
    int i;
    memset(opus, 0, sizeof(*opus));
    opus->sampleRate = 48000;
    opus->channelCount = channels;
    opus->samplesPerFrame = 480;
    if (channels == 1) {
        opus->streams = 1;
        opus->coupledStreams = 0;
    } else if (channels == 2) {
        opus->streams = 1;
        opus->coupledStreams = 1;
    } else if (channels == 6) {
        opus->streams = 4;
        opus->coupledStreams = 2;
    } else {
        assert(channels == 8);
        opus->streams = 5;
        opus->coupledStreams = 3;
    }
    for (i = 0; i < channels; ++i) opus->mapping[i] = (unsigned char)i;
}

static void test_dolby_passthrough(int eac3, const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x11, 0x22, 0x33, 0x44 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = !eac3;
    g_eac3 = eac3;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) != 0);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_transcoder_init_calls == 0);
    assert(g_audio_info.mime_type ==
        (eac3 ? WMP_ESPLUS_AUDIO_MIME_EAC3 : WMP_ESPLUS_AUDIO_MIME_AC3));
    assert(g_audio_info.codec_data == NULL && g_audio_info.codec_data_size == 0);
    assert(g_audio_info.channels == (uint32_t)layout->channels && g_audio_info.sample_rate == 48000);

    /* Host packets pass through as soon as ESPlus has registered the audio stream. */
    g_clock_pts_ns = 123456789ull;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_submit_count == 1);
    assert(__atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED) == (eac3 ? 3u : 2u));
    assert(__atomic_load_n(&esplus_stats.audio_channels, __ATOMIC_RELAXED) == (uint32_t)layout->channels);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == (eac3 ? 3u : 2u));
    assert(g_last_packet.type == WMP_ESPLUS_STREAM_AUDIO);
    assert(g_last_packet.data == frame && g_last_packet.size == sizeof(frame));
    assert(g_last_packet.pts_ns == 0);
    assert(g_last_packet.duration_ns == 32000000ull);
    assert(AudEsplus_GetActiveAudioCodec() == (eac3 ? 3 : 2));
    callbacks.cleanup();
}

static void test_dolby_to_pcm_when_moonlight_processing_is_selected(int eac3,
    const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x0b, 0x77, 0x01, 0x02, 0x03, 0x04 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = !eac3;
    g_eac3 = eac3;
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_MOONLIGHT_PCM);
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) != 0);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_dolby_decoder_init_calls == 1);
    assert(g_dolby_decoder_eac3 == eac3);
    assert(g_dolby_decoder_channels == layout->channels);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_PCM_S16LE);
    assert(__atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED) == 4u);
    assert(__atomic_load_n(&esplus_stats.audio_channels, __ATOMIC_RELAXED) == (uint32_t)layout->channels);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == (eac3 ? 3u : 2u));
    assert(g_audio_info.channels == (uint32_t)layout->channels);
    assert(g_audio_info.sample_rate == 48000);

    g_clock_pts_ns = 400000000ull;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_dolby_decoder_process_calls == 1);
    assert(g_submit_count == 1);
    assert(g_last_packet.data == g_fake_dolby_pcm);
    assert(g_last_packet.data != frame);
    assert(g_last_packet.size == 1536u * (uint32_t)layout->channels * sizeof(int16_t));
    assert(g_last_packet.duration_ns == 32000000ull);
    assert(g_last_packet.pts_ns == 0);
    assert(AudEsplus_GetActiveAudioCodec() == 4);
    callbacks.cleanup();
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_DIRECT);
}


static void test_pulseaudio_native_pcm_route(int dd_enabled, int host_codec,
    const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x0b, 0x77, 0x11, 0x22, 0x33, 0x44 };
    int eac3 = host_codec == 2;

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = host_codec == 1;
    g_eac3 = host_codec == 2;
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO);
    AudEsplus_SetDolbyPassthroughEnabled(dd_enabled);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(AudEsplus_UsesPulseAudio());
    assert(g_pulseaudio_open_calls == 1);
    assert(g_pulseaudio_sample_rate == 48000);
    assert(g_pulseaudio_channels == layout->channels);
    assert(g_audio_registered == 0);
    assert(g_dolby_decoder_init_calls == 1);
    assert(g_decoder_is_opus == (host_codec == 0));
    assert(g_dolby_decoder_eac3 == eac3);

    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_dolby_decoder_process_calls == 1);
    assert(g_pulseaudio_write_calls == 1);
    assert(g_submit_count == 0);

    callbacks.cleanup();
    assert(g_pulseaudio_close_calls == 1);
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_DIRECT);
}


static void test_pulseaudio_preserves_mono_and_opus_sample_rate(void)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    audio_test_layout_t mono_layout = { 1, AUDIO_CONFIGURATION_STEREO };
    unsigned char frame[] = { 0x11, 0x22, 0x33, 0x44 };

    reset_capture();
    make_opus_config(&opus, 1);
    opus.sampleRate = 44100;
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(mono_layout.audio_configuration, &opus, NULL, 0) == 0);
    assert(g_pulseaudio_open_calls == 1);
    assert(g_pulseaudio_channels == 1);
    assert(g_pulseaudio_sample_rate == 44100);
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_pulseaudio_write_calls == 1);
    assert(g_submit_count == 0);
    callbacks.cleanup();
    assert(g_pulseaudio_close_calls == 1);
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_DIRECT);
}


static void test_pulseaudio_write_failure_aborts(void)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    const audio_test_layout_t *layout = &g_audio_layouts[0];
    unsigned char frame[] = { 0x11, 0x22, 0x33, 0x44 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);
    g_pulseaudio_write_result = -1;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_pulseaudio_write_calls == 1);
    assert(g_video_renderer_error_count == 1);
    assert(g_submit_count == 0);
    callbacks.cleanup();
    assert(g_pulseaudio_close_calls == 1);
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_DIRECT);
}

static void test_pulseaudio_async_error_aborts(void)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    const audio_test_layout_t *layout = &g_audio_layouts[0];

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);
    assert(g_pulseaudio_error_callback != NULL);
    g_pulseaudio_error_callback(-5, g_pulseaudio_error_userdata);
    assert(g_video_renderer_error_count == 1);
    callbacks.cleanup();
    assert(g_pulseaudio_close_calls == 1);
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_DIRECT);
}

static void test_pulseaudio_initialization_failure_aborts(void)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    const audio_test_layout_t *layout = &g_audio_layouts[0];

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    g_pulseaudio_open_result = -1;
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) != 0);
    assert(g_pulseaudio_open_calls == 1);
    assert(g_audio_registered == 0);
    assert(g_submit_count == 0);
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_DIRECT);
}

static void test_transient_audio_submit_retry_queue(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char first[] = { 0xa1, 0x02, 0x03, 0x04 };
    unsigned char second[] = { 0xb2, 0x02, 0x03, 0x04 };
    unsigned char third[] = { 0xc3, 0x02, 0x03, 0x04 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 1;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_audio_info.channels == (uint32_t)layout->channels);

    /* The first packet keeps PTS zero while queued; the next retry remains
     * backpressured so the FIFO preserves the initial timeline origin. */
    g_clock_pts_ns = 0;
    g_next_submit_status = WMP_ESPLUS_SUBMIT_BACKPRESSURE;
    submit_audio_sample(&callbacks, (char *)first, sizeof(first));
    assert(g_submit_count == 0);
    first[0] = 0xee; /* The queued payload must own a copy of the transport buffer. */

    g_clock_pts_ns = 100000000ull;
    g_next_submit_status = WMP_ESPLUS_SUBMIT_BACKPRESSURE;
    submit_audio_sample(&callbacks, (char *)second, sizeof(second));
    assert(g_submit_count == 0); /* FIFO head remains queued after transient backpressure. */

    /* Capacity returns: drain the FIFO in order, then submit the current packet. */
    g_clock_pts_ns = 132000000ull;
    submit_audio_sample(&callbacks, (char *)third, sizeof(third));
    assert(g_submit_count == 3);
    assert(g_submitted_first_byte[0] == 0xa1);
    assert(g_submitted_first_byte[1] == 0xb2);
    assert(g_submitted_first_byte[2] == 0xc3);
    assert(g_submitted_pts[0] == 0);
    assert(g_submitted_pts[1] == 32000000ull);
    assert(g_submitted_pts[2] == 64000000ull);
    callbacks.cleanup();
}

static void test_sustained_audio_backpressure_recovers(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char packets[7][4];
    unsigned i;

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 1;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    g_clock_pts_ns = 1000000000ull;
    for (i = 0; i < 6; ++i) {
        packets[i][0] = (unsigned char)(0x40u + i);
        packets[i][1] = 0x11;
        packets[i][2] = 0x22;
        packets[i][3] = 0x33;
        /* ESPlus remains backpressured throughout this burst. */
        g_next_submit_status = WMP_ESPLUS_SUBMIT_BACKPRESSURE;
        submit_audio_sample(&callbacks, (char *)packets[i], sizeof(packets[i]));
    }

    assert(g_submit_count == 0);
    assert(s_audio_pending_count != 0);
    assert(s_audio_pending_duration_ns <= AUDIO_PENDING_MAX_DURATION_NS);
    assert(s_audio_fifo_diag.queue_dropped != 0);

    /* Once ESPlus accepts packets again, the retained FIFO must drain in order
     * and the current packet must follow it rather than leaving audio wedged. */
    packets[6][0] = 0x46;
    packets[6][1] = 0x11;
    packets[6][2] = 0x22;
    packets[6][3] = 0x33;
    g_clock_pts_ns = 1200000000ull;
    submit_audio_sample(&callbacks, (char *)packets[6], sizeof(packets[6]));

    assert(g_submit_count == 4);
    assert(g_submitted_first_byte[0] == 0x40);
    assert(g_submitted_first_byte[1] == 0x41);
    assert(g_submitted_first_byte[2] == 0x42);
    assert(g_submitted_first_byte[3] == 0x46);
    assert(g_submitted_pts[0] == 0);
    assert(g_submitted_pts[1] == 32000000ull);
    assert(g_submitted_pts[2] == 64000000ull);
    assert(g_submitted_pts[3] == 96000000ull);
    assert(s_audio_pending_count == 0);
    assert(s_audio_pending_duration_ns == 0);

    callbacks.cleanup();
}

static void test_opus_passthrough(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x51, 0x62, 0x73, 0x84 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_DIRECT_SUBMIT) != 0);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) == 0);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_OPUS);
    assert(g_audio_info.channels == (uint32_t)layout->channels && g_audio_info.sample_rate == 48000);
    assert(g_audio_info.codec_data_size == (layout->channels == 2 ? 19u : 21u + (uint32_t)layout->channels));
    assert(memcmp(g_audio_info.codec_data, "OpusHead", 8) == 0);
    assert(((const unsigned char *)g_audio_info.codec_data)[9] == layout->channels);
    if (layout->channels == 2) {
        assert(((const unsigned char *)g_audio_info.codec_data)[18] == 0);
    } else {
        assert(((const unsigned char *)g_audio_info.codec_data)[18] == 1);
        assert(((const unsigned char *)g_audio_info.codec_data)[19] == opus.streams);
        assert(((const unsigned char *)g_audio_info.codec_data)[20] == opus.coupledStreams);
        for (int channel = 0; channel < layout->channels; ++channel)
            assert(((const unsigned char *)g_audio_info.codec_data)[21 + channel] == (unsigned char)channel);
    }

    g_clock_pts_ns = 987654321ull;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_submit_count == 1);
    assert(g_last_packet.type == WMP_ESPLUS_STREAM_AUDIO);
    assert(g_last_packet.data == frame && g_last_packet.size == sizeof(frame));
    assert(g_last_packet.pts_ns == 0);
    assert(g_last_packet.duration_ns == 10000000ull);
    assert(AudEsplus_GetActiveAudioCodec() == 1);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == 1u);
    callbacks.cleanup();
}

static void test_audio_pts_follow_packet_duration_not_callback_time(
    const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char first[] = { 0x61, 0x01 };
    unsigned char second[] = { 0x62, 0x02 };
    unsigned char third[] = { 0x63, 0x03 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    g_clock_pts_ns = 500000000ull;
    submit_audio_sample(&callbacks, (char *)first, sizeof(first));
    g_clock_pts_ns = 900000000ull;
    submit_audio_sample(&callbacks, (char *)second, sizeof(second));
    g_clock_pts_ns = 1400000000ull;
    submit_audio_sample(&callbacks, (char *)third, sizeof(third));

    assert(g_submit_count == 3);
    assert(g_submitted_pts[0] == 0);
    assert(g_submitted_pts[1] == 10000000ull);
    assert(g_submitted_pts[2] == 20000000ull);
    callbacks.cleanup();

    /* A new renderer session starts at zero even if the shared monotonic
     * stream clock already has a non-zero elapsed value. */
    reset_capture();
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);
    g_clock_pts_ns = 2500000000ull;
    submit_audio_sample(&callbacks, (char *)first, sizeof(first));
    assert(g_submit_count == 1);
    assert(g_submitted_pts[0] == 0);
    callbacks.cleanup();
}

static void test_opus_to_eac3_when_dd_is_requested(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x31, 0x42, 0x53, 0x64 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) != 0);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    /* DD is requested, but the host selected only OPUS: register software E-AC-3. */
    assert(g_transcoder_init_calls == 1);
    assert(g_transcoder_init_channels == layout->channels);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_EAC3);
    assert(g_audio_info.bitrate == 640000);
    assert(g_audio_info.channels == (uint32_t)layout->channels && g_audio_info.sample_rate == 48000);
    assert(g_audio_info.codec_data == NULL && g_audio_info.codec_data_size == 0);

    g_clock_pts_ns = 765432100ull;
    /* This assertion verifies the overlay-only transcode metric, so enable
     * performance-stat collection explicitly for this sample. */
    __atomic_store_n(&esplus_performance_stats_enabled, 1, __ATOMIC_RELEASE);
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    __atomic_store_n(&esplus_performance_stats_enabled, 0, __ATOMIC_RELEASE);
    assert(g_submit_count == 1);
    assert(g_last_packet.data == g_fake_eac3_packet);
    assert(g_last_packet.size == sizeof(g_fake_eac3_packet));
    assert(g_last_packet.duration_ns == 32000000ull);
    assert(g_last_packet.pts_ns == 0);
    assert(AudEsplus_GetActiveAudioCodec() == 3);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == 1u);
    assert(esplus_stats.audio_input_channels == (uint32_t)layout->channels);
    assert(esplus_stats.audio_transcode_latency_us == 2300);
    callbacks.cleanup();
    assert(g_transcoder_cleanup_calls >= 1);
}

static void test_opus_to_eac3_is_not_selected_when_dd_is_off(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);
    assert(g_transcoder_init_calls == 0);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_OPUS);
    callbacks.cleanup();
}

static void test_opus_to_ffmpeg_pcm_when_moonlight_processing_is_selected(
    const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x21, 0x32, 0x43, 0x54 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_MOONLIGHT_PCM);
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_opus_ffmpeg_init_calls == 1);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_PCM_S16LE);
    assert(g_audio_info.channels == (uint32_t)layout->channels);
    assert(g_audio_info.sample_rate == 48000);
    assert(AudEsplus_GetAudioProcessingRoute() == 2);
    if (layout->channels > 2)
        assert((AudEsplus_GetSurroundUpmixStatus() & 3) == 3);

    g_clock_pts_ns = 20000000ull;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_submit_count == 1);
    assert(g_last_packet.data != frame);
    assert(g_last_packet.size == 480u * (uint32_t)layout->channels * sizeof(int16_t));
    assert(g_last_packet.duration_ns == 10000000ull);
    assert(g_last_packet.pts_ns == 0);
    assert(AudEsplus_GetActiveAudioCodec() == 4);
    callbacks.cleanup();
}

static void test_opus_ffmpeg_fallback(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x21, 0x32, 0x43, 0x54 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);
    /* Keep the FFmpeg Opus decoder ready, but do not use it unless ESPlus rejects OPUS. */
    assert(g_opus_ffmpeg_init_calls == 1);
    assert(g_decoder_is_opus == 1);
    assert(g_dolby_decoder_channels == layout->channels);

    g_clock_pts_ns = 20000000ull;

    /* Model the rejected native player while the independent recovery worker
     * is rebuilding it. ESPlus must reject further compressed submissions. */
    g_fallback_blocked = 1;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_submit_count == 0);
    assert(g_dolby_decoder_process_calls == 0);
    /* The active player has registered OPUS even though no packet has been
     * accepted yet; the overlay must report the registered track immediately. */
    assert(AudEsplus_GetActiveAudioCodec() == 1);

    /* Model successful registration by the recovery worker. The readiness
     * flag is published only after PCM_S16LE has been registered. */
    {
        wmp_esplus_audio_info_t pcm_info;
        memset(&pcm_info, 0, sizeof(pcm_info));
        pcm_info.mime_type = WMP_ESPLUS_AUDIO_MIME_PCM_S16LE;
        pcm_info.channels = (uint32_t)layout->channels;
        pcm_info.sample_rate = 48000;
        assert(esplus_set_audio_info(&pcm_info) == 0);
    }
    assert(g_audio_registered);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_PCM_S16LE);
    assert(g_audio_info.codec_data == NULL && g_audio_info.codec_data_size == 0);
    assert(g_audio_info.channels == (uint32_t)layout->channels);
    assert(g_audio_info.sample_rate == 48000);
    g_fallback_blocked = 0;
    g_fallback_ready = 1;

    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));

    assert(g_submit_count == 1);
    assert(__atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED) == 4u);
    assert(__atomic_load_n(&esplus_stats.audio_channels, __ATOMIC_RELAXED) == (uint32_t)layout->channels);
    assert(g_last_packet.type == WMP_ESPLUS_STREAM_AUDIO);
    assert(g_last_packet.data == g_fake_dolby_pcm);
    assert(g_last_packet.data != frame);
    assert(g_dolby_decoder_process_calls == 1);
    assert(g_last_packet.size == 480u * (uint32_t)layout->channels * sizeof(int16_t));
    assert(g_last_packet.duration_ns == 10000000ull);
    assert(g_last_packet.pts_ns == 20000000ull);
    assert(AudEsplus_GetActiveAudioCodec() == 4);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == 1u);

    callbacks.cleanup();
}

static void test_opus_to_eac3_unsupported_layout_rejects_audio(void)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    const audio_test_layout_t *layout = &g_audio_layouts[2];

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    /* The production transcoder rejects layouts other than stereo and 5.1. */
    g_transcoder_init_result = -1;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == -1);
    assert(g_transcoder_init_calls == 1);
    assert(g_transcoder_init_channels == 8);
    /* Dolby was requested: never register native Opus as an implicit fallback. */
    assert(!g_audio_registered);
    assert(g_audio_info.mime_type == 0);
    assert(g_submit_count == 0);
    assert(AudEsplus_GetActiveAudioCodec() == 0);
}

static void test_audio_processing_route_classification(void)
{
    int candidate;
    __atomic_store_n(&s_audio_codec_candidate, 0, __ATOMIC_RELEASE);
    assert(AudEsplus_GetAudioProcessingRoute() == 0);
    for (candidate = 1; candidate <= 3; ++candidate) {
        __atomic_store_n(&s_audio_codec_candidate, candidate, __ATOMIC_RELEASE);
        assert(AudEsplus_GetAudioProcessingRoute() == 1);
    }
    for (candidate = 4; candidate <= 5; ++candidate) {
        __atomic_store_n(&s_audio_codec_candidate, candidate, __ATOMIC_RELEASE);
        assert(AudEsplus_GetAudioProcessingRoute() == 2);
    }
    __atomic_store_n(&s_audio_codec_candidate, 0, __ATOMIC_RELEASE);
}

#ifdef MOONLIGHT_REAL_TRANSCODER
extern void opus_eac3_transcoder_test_fail_graph_config(void);
extern int opus_eac3_transcoder_test_graph_config_error(void);
extern int opus_eac3_transcoder_test_last_failure_stage(void);
extern void opus_eac3_transcoder_test_last_failure_details(int *, int *, int *);

static void run_real_upmix_graph_failure_case(int packet_samples, int activate_mid_session)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    OpusMSEncoder *encoder;
    unsigned char mapping[6] = { 0, 1, 2, 3, 4, 5 };
    float pcm[480 * 6];
    unsigned char encoded[8192];
    int error = OPUS_OK;
    int packet_index;
    int initial_packets = activate_mid_session
        ? (packet_samples == 240 ? 5 : 2) : 0;

    reset_capture();
    make_opus_config(&opus, 6);
    opus.samplesPerFrame = (uint16_t)packet_samples;
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(AUDIO_CONFIGURATION_51_SURROUND, &opus, NULL, 0) == 0);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_EAC3);

    encoder = opus_multistream_encoder_create(48000, 6, 4, 2, mapping,
        OPUS_APPLICATION_AUDIO, &error);
    assert(encoder != NULL && error == OPUS_OK);

    for (packet_index = 0; packet_index < initial_packets; ++packet_index) {
        for (int i = 0; i < packet_samples * 6; ++i)
            pcm[i] = (float)((i + packet_index * 17) % 97 - 48) / 512.0f;
        const int bytes = opus_multistream_encode_float(encoder, pcm,
            packet_samples, encoded, (opus_int32)sizeof(encoded));
        assert(bytes > 0);
        g_clock_pts_ns = 1000000000ull +
            (uint64_t)packet_index * (uint64_t)packet_samples * 1000000000ull / 48000ull;
        submit_audio_sample(&callbacks, (char *)encoded, bytes);
        assert(g_video_renderer_error_count == 0);
        assert(__atomic_load_n(&s_opus_eac3_failed, __ATOMIC_ACQUIRE) == 0);
    }

    assert(opus_eac3_transcoder_set_upmix_enabled(1) == 0);
    opus_eac3_transcoder_test_fail_graph_config();

    for (packet_index = initial_packets; packet_index < initial_packets + 10; ++packet_index) {
        for (int i = 0; i < packet_samples * 6; ++i)
            pcm[i] = (float)((i + packet_index * 29) % 101 - 50) / 512.0f;
        const int bytes = opus_multistream_encode_float(encoder, pcm,
            packet_samples, encoded, (opus_int32)sizeof(encoded));
        assert(bytes > 0);
        g_clock_pts_ns = 1000000000ull +
            (uint64_t)packet_index * (uint64_t)packet_samples * 1000000000ull / 48000ull;
        submit_audio_sample(&callbacks, (char *)encoded, bytes);

        /* ar_decodePlay() must treat an optional graph failure as a successful
         * transcode with valid E-AC-3 frame sizing, not a renderer failure. */
        if (g_video_renderer_error_count != 0) {
            int failure_code = 0;
            uint32_t failure_count = 0;
            (void)opus_eac3_transcoder_get_upmix_failure(&failure_code, &failure_count);
            fprintf(stderr, "HARNESS DIAG: samples=%d activation_mid=%d packet=%d renderer_errors=%d failed=%d upmix_code=%d upmix_count=%u\\n",
                packet_samples, activate_mid_session, packet_index,
                g_video_renderer_error_count,
                __atomic_load_n(&s_opus_eac3_failed, __ATOMIC_ACQUIRE),
                failure_code, failure_count);
            int fifo_size = -1, fifo_space = -1, bypass_samples = -1;
            opus_eac3_transcoder_test_last_failure_details(
                &fifo_size, &fifo_space, &bypass_samples);
            fprintf(stderr, "HARNESS TRANSCODE FAILURE STAGE: %d fifo_size=%d fifo_space=%d bypass_samples=%d\\n",
                opus_eac3_transcoder_test_last_failure_stage(),
                fifo_size, fifo_space, bypass_samples);
        }
        assert(g_video_renderer_error_count == 0);
        assert(__atomic_load_n(&s_opus_eac3_failed, __ATOMIC_ACQUIRE) == 0);
    }

    assert(opus_eac3_transcoder_test_graph_config_error() == -EINVAL);
    {
        int failure_code = 0;
        uint32_t failure_count = 0;
        assert(opus_eac3_transcoder_get_upmix_failure(&failure_code, &failure_count) == 0);
        assert(failure_code == 6 && failure_count == 1);
        assert(opus_eac3_transcoder_frame_samples() == 1536);
    }

    opus_multistream_encoder_destroy(encoder);
    callbacks.cleanup();
    printf("PASS: ar_decodePlay graph-config AVERROR, samples=%d activation=%s; renderer errors=0, failed=0\n",
        packet_samples, activate_mid_session ? "mid-session" : "first packet");
}

int main(void)
{
    run_real_upmix_graph_failure_case(240, 0);
    run_real_upmix_graph_failure_case(480, 0);
    run_real_upmix_graph_failure_case(240, 1);
    run_real_upmix_graph_failure_case(480, 1);
    puts("WMP ar_decodePlay + native Opus ABI graph-failure harness passed.");
    return 0;
}
#else
int main(void)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    size_t i;

    test_audio_processing_route_classification();
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_DIRECT_SUBMIT) != 0);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) == 0);

    make_opus_config(&opus, 2);
    reset_capture();
    g_ac3 = 0;
    g_eac3 = 0;
    g_registration_result = -1;
    assert(callbacks.init(AUDIO_CONFIGURATION_STEREO, &opus, NULL, 0) != 0);
    assert(g_submit_count == 0);

    for (i = 0; i < sizeof(g_audio_layouts) / sizeof(g_audio_layouts[0]); ++i) {
        const audio_test_layout_t *layout = &g_audio_layouts[i];
        test_dolby_passthrough(0, layout);
        test_dolby_passthrough(1, layout);
        if (layout->channels == 2 || layout->channels == 6) {
            test_dolby_to_pcm_when_moonlight_processing_is_selected(0, layout);
            test_dolby_to_pcm_when_moonlight_processing_is_selected(1, layout);
        }
        test_transient_audio_submit_retry_queue(layout);
        test_sustained_audio_backpressure_recovers(layout);
        test_opus_passthrough(layout);
        test_pulseaudio_native_pcm_route(0, 0, layout);
        test_pulseaudio_native_pcm_route(1, 0, layout);
        test_pulseaudio_native_pcm_route(1, 1, layout);
        test_pulseaudio_native_pcm_route(1, 2, layout);
        test_audio_pts_follow_packet_duration_not_callback_time(layout);
        test_opus_to_eac3_is_not_selected_when_dd_is_off(layout);
        test_opus_to_ffmpeg_pcm_when_moonlight_processing_is_selected(layout);
        test_opus_ffmpeg_fallback(layout);
        if (layout->channels == 2 || layout->channels == 6)
            test_opus_to_eac3_when_dd_is_requested(layout);
    }
    test_opus_to_eac3_unsupported_layout_rejects_audio();
    test_pulseaudio_preserves_mono_and_opus_sample_rate();
    test_pulseaudio_write_failure_aborts();
    test_pulseaudio_async_error_aborts();
    test_pulseaudio_initialization_failure_aborts();
    puts("WMP audio passthrough tests passed (stereo, 5.1, 7.1).");
    return 0;
}

#endif /* MOONLIGHT_REAL_TRANSCODER */
