#ifndef ESPLUS_PLAYER_H
#define ESPLUS_PLAYER_H

#include <stddef.h>
#include <stdint.h>

#include "wmp_esplus_adapter.h"
#include "esplus_idr_gate.h"

int esplus_detect_abi_family(void);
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
/* Publishes SESSION_ACTIVE while the audio FIFO lock is held. */
void esplus_session_mark_active(void);

#ifdef WMP_ESPLUS_PACING_HARNESS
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
#ifdef WMP_ESPLUS_PACING_HARNESS
void esplus_video_feed_test_set(int enabled);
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
/* True only for the SET ABI whose synchronous input-payload copy was audited. */
int esplus_video_payload_copy_verified(void);
int esplus_video_ready(void);
int esplus_video_sync_status(void);
int esplus_session_active(void);
int esplus_session_activate(void);
/* Serialize accepted catch-up seeks with the asynchronous video transport. */
void VidEsplus_BeginSeek(void);
void VidEsplus_EndSeek(int accepted);
void VidEsplus_NotifyVideoReady(void);
uint64_t VidEsplus_GetTransportGeneration(void);
void EsplusDiag_RecordFirstGenIdr(
    uint64_t gen,
    int64_t pts_ms,
    uint64_t accepted_mono_ms);
/*
 * SET-only experimental ESPlus controls for the TV validation harness.
 * They are disabled unless WMP_ESPLUS_EXPERIMENTAL_FLUSH=1 is present in the
 * native service environment. These controls do not alter normal startup.
 */
int esplus_experimental_flush_set_enabled(int enabled);
/* Test IDs: 1=A video, 2=B audio, 3=C sequential A/V, 4=D parallel A/V, 5=E repeated sequential A/V. */
int esplus_experimental_run_flush_test(int test_id, unsigned cycles, unsigned timeout_ms);
wmp_esplus_call_result_t esplus_experimental_flush_and_wait(
    wmp_esplus_stream_e stream, unsigned timeout_ms);
int esplus_experimental_set_low_latency_mode(int mode, int *raw_status);

void esplus_close(void);

#endif
