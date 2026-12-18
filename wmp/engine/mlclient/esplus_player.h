#ifndef ESPLUS_PLAYER_H
#define ESPLUS_PLAYER_H

#include <stddef.h>
#include <stdint.h>

#include "wmp_esplus_adapter.h"
#include "nudge_obs_transport.h"
#include "esplus_idr_gate.h"

/* ESPlus low-latency mode flags; values match Samsung's ESPlayer binding. */
enum {
    ESPLUS_LOW_LATENCY_AUDIO = 0x0001,
    ESPLUS_LOW_LATENCY_VIDEO = 0x0010,
    ESPLUS_LOW_LATENCY_DISABLE_SYNC = 0x0100,
    ESPLUS_LOW_LATENCY_DISABLE_PREROLL = 0x0200,
    ESPLUS_LOW_LATENCY_DISABLE_VIDEO_QUALITY = 0x1000,
    ESPLUS_LOW_LATENCY_GAME_MODE = 0x2000,

    ESPLUS_LOW_LATENCY_BASIC_MASK =
        ESPLUS_LOW_LATENCY_VIDEO |
        ESPLUS_LOW_LATENCY_DISABLE_SYNC |
        ESPLUS_LOW_LATENCY_DISABLE_PREROLL,

    ESPLUS_LOW_LATENCY_GAME_MASK =
        ESPLUS_LOW_LATENCY_BASIC_MASK |
        ESPLUS_LOW_LATENCY_GAME_MODE |
        ESPLUS_LOW_LATENCY_AUDIO
};

int esplus_detect_abi_family(void);
void esplus_configure_player_options_for_next_player(
    int legacy_mode_enabled, int game_mode_enabled,
    int audio_sync_enabled, int video_sync_enabled);
int esplus_create_open(void);
int esplus_set_video_info(const wmp_esplus_video_info_t *info);
int esplus_set_audio_info(const wmp_esplus_audio_info_t *info);
int esplus_set_window(int width, int height);
/* Reveal the initially transparent video window after the first video submit. */
void esplus_reveal_window(void);
int esplus_prepare(void);
void esplus_video_preroll_ready(void);
int esplus_video_feed_enabled(void);
void esplus_audio_preroll_record(uint32_t bytes, uint32_t codec);
unsigned esplus_player_generation(void);
int AudEsplus_BeginAudioRebuild(void);
void AudEsplus_EndAudioRebuild(unsigned generation);

#ifdef WMP_ESPLUS_TRANSPORT_TEST_HOOKS
#define ESPLUS_TEST_WATCHDOG_PREROLL 1
#define ESPLUS_TEST_WATCHDOG_AUDIO_REGISTRATION 2
#define ESPLUS_TEST_WATCHDOG_PREPARE 3
#define ESPLUS_TEST_WATCHDOG_AUDIO_PREROLL 4
int esplus_prepare_watchdog_test_fire(int stage, unsigned callback_mask,
                                      int stale_player, int stale_transport);
int esplus_prepare_watchdog_test_is_armed(void);
void esplus_prepare_watchdog_test_set_call_inflight(int active);
int esplus_prepare_watchdog_test_is_waiting_for_call(void);
#endif
#ifdef WMP_ESPLUS_TRANSPORT_TEST_HOOKS
void esplus_video_feed_test_set(int enabled);
#define ESPLUS_TEST_STARTUP_SYNC_IN_PROGRESS 1
#define ESPLUS_TEST_STARTUP_SYNCED 2
#define ESPLUS_TEST_STARTUP_SYNC_DEGRADED 3
#endif
void esplus_set_audio_enabled(int enabled);
void esplus_audio_registration_complete(int success);
/* True after an OPUS format rejection has been recovered by a fresh PCM player registration. */
int esplus_opus_fallback_ready(void);
int esplus_recover_opus_as_pcm(const wmp_esplus_audio_info_t *pcm_info);
/* Shared monotonic PTS origin: set by the first video frame, read by audio. */
void esplus_stream_clock_reset(void);
void esplus_stream_clock_start(void);
uint64_t esplus_stream_clock_pts_ns(void);
typedef struct {
    uint64_t pts_ns_effective;
    uint64_t mono_submit_completed_ms;
    wmp_esplus_submit_result_t submit_result;
} esplus_video_submit_diagnostic_t;

typedef struct {
    unsigned player_generation;
    int audio_enabled;
    int audio_ready;
    int video_ready;
    int prepared;
    int started;
    int video_clock_initialized;
    int video_clock_pts_nonzero;
    int native_called;
    int status;
    int raw_status;
    uint64_t mono_submit_enter_ms;
    uint64_t mono_native_enter_ms;
    uint64_t mono_native_return_ms;
    uint64_t mono_submit_return_ms;
} esplus_audio_submit_diagnostic_t;

typedef struct {
    unsigned player_generation;
    int stream;
    int status;
    uint64_t mono_timestamp_ms;
} esplus_audio_buffer_status_event_t;

/* Single-consumer drain; call outside s_lock and transport mutexes. */
size_t esplus_audio_buffer_status_drain(
    esplus_audio_buffer_status_event_t *events, size_t capacity);
uint64_t esplus_audio_buffer_status_dropped(void);

wmp_esplus_submit_result_t esplus_submit(const wmp_esplus_packet_t *packet);
wmp_esplus_submit_result_t esplus_submit_video(
    const wmp_esplus_packet_t *packet,
    esplus_video_submit_diagnostic_t *diagnostic);
wmp_esplus_submit_result_t esplus_submit_audio(
    const wmp_esplus_packet_t *packet,
    esplus_audio_submit_diagnostic_t *diagnostic);
uint64_t esplus_video_start_completed_mono_ms(void);
int esplus_low_latency_mode_active(void);
int esplus_game_mode_active(void);
int esplus_legacy_mode_active(void);
/* True only for the SET ABI whose synchronous input-payload copy was audited. */
int esplus_video_payload_copy_verified(void);
int esplus_video_ready(void);
/* 0=syncing, 1=ready/recovered, 2=startup seek pending, 3=degraded, 4=inactive. */
int esplus_video_sync_status(void);
/* Single-consumer diagnostic snapshot for the WMP statistics worker. */
int esplus_get_nudge_diagnostic(NudgeObsTransportSnapshot *out);
int esplus_catchup_completed(void);
void esplus_startup_idr_accepted(uint64_t generation, int64_t pts_ms);
void VidEsplus_NotifyVideoReady(void);
uint64_t VidEsplus_GetTransportGeneration(void);
int VidEsplus_BeginSeek(void);
void VidEsplus_EndSeek(int accepted);
int AudEsplus_BeginCatchupSeek(void);
void AudEsplus_EndCatchupSeek(int accepted);
void esplus_close(void);

#endif
