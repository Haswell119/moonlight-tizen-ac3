/*
 * esplus_player.c - shared native ESPlus player lifecycle for the WMP sinks.
 * The selected ADD or SET ABI is resolved once and all native calls pass
 * through the project-owned typed adapter. Moonlight Common C owns session
 * validity and disconnection. This module does not run a session watchdog or
 * decide that a session should be aborted. Packet delivery is direct; ESPlus
 * owns audio/video submit serialization and this module protects player lifetime.
 */
/* Expose POSIX.1-2008 condition-variable clock selection under -std=c11. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <pthread.h>
#include <errno.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dlfcn.h>
#ifdef MLT_TRACE
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "esplus_player.h"
#include "esplus_idr_gate.h"
#include "Limelight.h"
#include "esplus_stats.h"
#include "mldiag.h"
#include "mltrace.h"
#include "nudge_obs_transport.h"

/* The isolated NUDGE harness links this file without video_esplus.c. */
#if defined(__GNUC__)
extern uint64_t VidEsplus_GetTransportGeneration(void) __attribute__((weak));
#endif
#define WMP_ESPLUS_ERROR_NOT_SUPPORTED_FORMAT 0xfe6c1008u

/*
 * Ecore is provided by the TV firmware. Load it at runtime instead of linking
 * against it: Ecore_Wl2 pulls in a large firmware-specific EFL/Wayland/TBM
 * dependency tree that should not become a build-time sysroot requirement.
 */
static void *s_ecore_lib, *s_ecore_wl2_lib;
static int (*p_ecore_init)(void);
static int (*p_ecore_shutdown)(void);
static int (*p_ecore_wl2_init)(void);
static int (*p_ecore_wl2_shutdown)(void);
static void *(*p_ecore_wl2_display_connect)(const char *);
static void (*p_ecore_wl2_display_disconnect)(void *);
static void *(*p_ecore_wl2_window_new)(void *, void *, int, int, int, int);
static void (*p_ecore_wl2_window_show)(void *);
static void (*p_ecore_wl2_window_lower)(void *);
static void (*p_ecore_wl2_window_activate)(void *);
static void (*p_ecore_wl2_window_alpha_set)(void *, unsigned char);
static void (*p_ecore_wl2_window_free)(void *);
static void (*p_ecore_wl2_display_flush)(void *);
static void (*p_ecore_wl2_display_screen_size_get)(void *, int *, int *);
static void (*p_ecore_wl2_display_sync)(void *);
static void *(*p_ecore_main_loop_thread_safe_call_sync)(void *(*)(void *), void *);

#define ecore_init p_ecore_init
#define ecore_shutdown p_ecore_shutdown
#define ecore_wl2_init p_ecore_wl2_init
#define ecore_wl2_shutdown p_ecore_wl2_shutdown
#define ecore_wl2_display_connect p_ecore_wl2_display_connect
#define ecore_wl2_display_disconnect p_ecore_wl2_display_disconnect
#define ecore_wl2_window_new p_ecore_wl2_window_new
#define ecore_wl2_window_show p_ecore_wl2_window_show
#define ecore_wl2_window_lower p_ecore_wl2_window_lower
#define ecore_wl2_window_alpha_set p_ecore_wl2_window_alpha_set
#define ecore_wl2_window_free p_ecore_wl2_window_free
#define ecore_wl2_display_flush p_ecore_wl2_display_flush
#define ecore_wl2_display_screen_size_get p_ecore_wl2_display_screen_size_get
#define ecore_wl2_display_sync p_ecore_wl2_display_sync
#define ecore_main_loop_thread_safe_call_sync p_ecore_main_loop_thread_safe_call_sync


#define LOAD_ECORE(handle, symbol) do { \
    *(void **)(&p_##symbol) = dlsym((handle), #symbol); \
    if (!p_##symbol) goto fail; \
} while (0)

static int ecore_runtime_load(void)
{
    const char *error;

    if (s_ecore_lib && s_ecore_wl2_lib) return 1;

    s_ecore_lib = dlopen("libecore.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!s_ecore_lib) goto fail;

    s_ecore_wl2_lib = dlopen("libecore_wl2.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!s_ecore_wl2_lib) goto fail;

    LOAD_ECORE(s_ecore_lib, ecore_init);
    LOAD_ECORE(s_ecore_lib, ecore_shutdown);
    LOAD_ECORE(s_ecore_lib, ecore_main_loop_thread_safe_call_sync);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_init);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_shutdown);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_display_connect);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_display_disconnect);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_window_new);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_window_show);

    /* Optional across firmware versions. Their absence is not a load failure. */
    *(void **)(&p_ecore_wl2_window_lower) =
        dlsym(s_ecore_wl2_lib, "ecore_wl2_window_lower");
    *(void **)(&p_ecore_wl2_window_activate) =
        dlsym(s_ecore_wl2_lib, "ecore_wl2_window_activate");
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_window_alpha_set);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_window_free);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_display_flush);
    *(void **)(&p_ecore_wl2_display_screen_size_get) =
        dlsym(s_ecore_wl2_lib, "ecore_wl2_display_screen_size_get");
    *(void **)(&p_ecore_wl2_display_sync) =
        dlsym(s_ecore_wl2_lib, "ecore_wl2_display_sync");

    return 1;

fail:
    error = dlerror();
    (void)error;
    MLT("ecore runtime load failed: %s", error ? error : "missing required symbol");
    if (s_ecore_wl2_lib) dlclose(s_ecore_wl2_lib);
    if (s_ecore_lib) dlclose(s_ecore_lib);
    s_ecore_wl2_lib = s_ecore_lib = NULL;
    return 0;
}

static void ecore_runtime_unload(void)
{
    if (s_ecore_wl2_lib) dlclose(s_ecore_wl2_lib);
    if (s_ecore_lib) dlclose(s_ecore_lib);
    s_ecore_wl2_lib = s_ecore_lib = NULL;
}

static wmp_esplus_api_t s_api;
static wmp_esplus_adapter_t s_adapter;
static int s_legacy_mode_enabled;
static int s_low_latency_game_mode_enabled;
static int s_low_latency_audio_enabled;
static int s_low_latency_video_sync_enabled;
static volatile int s_game_mode_active;
/*
 * ESPlus player-option flags, matching the TV binding and Vibelight definitions.
 * Modern mode always requests VIDEO and DISABLE_PREROLL;
 * Game Mode, AudioSync, and VideoSync contribute only their explicitly configured
 * bits. If Game Mode is refused, the sole fallback removes GAME_MODE and preserves
 * every other bit.
 * Legacy mode submits exactly zero and does not try an alternative mask.
 */

/* Render a mask as its named flags; never expose opaque combined numbers in logs. */
static void esplus_format_low_latency_flags(int mode, char *buffer, size_t buffer_size)
{
    size_t used = 0;
    int count = 0;

#define APPEND_LOW_LATENCY_FLAG(flag, name) \
    do { \
        if ((mode & (flag)) != 0 && used < buffer_size) { \
            int written = snprintf(buffer + used, buffer_size - used, \
                                   "%s%s", count ? "|" : "", name); \
            if (written > 0) { \
                used += (size_t)written < buffer_size - used ? (size_t)written : buffer_size - used; \
                ++count; \
            } \
        } \
    } while (0)

    if (buffer_size == 0)
        return;
    buffer[0] = '\0';
    APPEND_LOW_LATENCY_FLAG(ESPLUS_LOW_LATENCY_AUDIO, "ESPLUS_LOW_LATENCY_AUDIO");
    APPEND_LOW_LATENCY_FLAG(ESPLUS_LOW_LATENCY_VIDEO, "ESPLUS_LOW_LATENCY_VIDEO");
    APPEND_LOW_LATENCY_FLAG(ESPLUS_LOW_LATENCY_DISABLE_SYNC, "ESPLUS_LOW_LATENCY_DISABLE_SYNC");
    APPEND_LOW_LATENCY_FLAG(ESPLUS_LOW_LATENCY_DISABLE_PREROLL, "ESPLUS_LOW_LATENCY_DISABLE_PREROLL");
    APPEND_LOW_LATENCY_FLAG(ESPLUS_LOW_LATENCY_DISABLE_VIDEO_QUALITY, "ESPLUS_LOW_LATENCY_DISABLE_VIDEO_QUALITY");
    APPEND_LOW_LATENCY_FLAG(ESPLUS_LOW_LATENCY_GAME_MODE, "ESPLUS_LOW_LATENCY_GAME_MODE");
    if (count == 0)
        snprintf(buffer, buffer_size, "NONE");
#undef APPEND_LOW_LATENCY_FLAG
}

static wmp_esplus_call_result_t esplus_apply_player_options(int legacy_mode,
                                                             int *selected_mode,
                                                             int *selected_raw_status)
{
    wmp_esplus_call_result_t result;
    const int modern_mode = ESPLUS_LOW_LATENCY_VIDEO |
        ESPLUS_LOW_LATENCY_DISABLE_PREROLL |
        (s_low_latency_game_mode_enabled ? ESPLUS_LOW_LATENCY_GAME_MODE : 0) |
        (s_low_latency_audio_enabled ? ESPLUS_LOW_LATENCY_AUDIO : 0) |
        (s_low_latency_video_sync_enabled ? 0 : ESPLUS_LOW_LATENCY_DISABLE_SYNC);
    const int modes[] = {
        legacy_mode ? 0 : modern_mode,
        (!legacy_mode && s_low_latency_game_mode_enabled)
            ? (modern_mode & ~ESPLUS_LOW_LATENCY_GAME_MODE) : modern_mode
    };
    const size_t mode_count = (!legacy_mode && s_low_latency_game_mode_enabled) ? 2u : 1u;
    size_t i;

    if (selected_mode) *selected_mode = 0;
    if (selected_raw_status) *selected_raw_status = INT_MIN;

    for (i = 0; i < mode_count; ++i) {
        int raw_status = INT_MIN;
        int mode = modes[i];
        char mode_flags[192];

        esplus_format_low_latency_flags(mode, mode_flags, sizeof(mode_flags));
        result = wmp_esplus_adapter_set_low_latency_mode(&s_adapter, mode, &raw_status);
        MLT_DIAG("ESPlus player options attempt=%lu legacy=%d flags=[%s] call_status=%d raw=%d",
                 (unsigned long)(i + 1), legacy_mode, mode_flags,
                 (int)result.status, raw_status);
        if (result.status == WMP_ESPLUS_CALL_SUCCESS) {
            if (selected_mode) *selected_mode = mode;
            if (selected_raw_status) *selected_raw_status = raw_status;
            return result;
        }
        if (result.status == WMP_ESPLUS_CALL_MISSING_FUNCTION ||
            result.status == WMP_ESPLUS_CALL_NOT_SUPPORTED ||
            result.status == WMP_ESPLUS_CALL_INVALID_ARGUMENT)
            return result;
    }
    return result;
}

/* True only when ESPlus accepted a mode containing DisablePreroll. */
static volatile int s_disable_preroll;
static void *s_pl;
static void *s_disp, *s_win;
static int s_ecore;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

void esplus_configure_player_options_for_next_player(
    int legacy_mode_enabled, int game_mode_enabled,
    int audio_sync_enabled, int video_sync_enabled)
{
    pthread_mutex_lock(&s_lock);
    __atomic_store_n(&s_legacy_mode_enabled, legacy_mode_enabled != 0, __ATOMIC_RELEASE);
    s_low_latency_game_mode_enabled = game_mode_enabled != 0;
    s_low_latency_audio_enabled = audio_sync_enabled != 0;
    s_low_latency_video_sync_enabled = video_sync_enabled != 0;
    pthread_mutex_unlock(&s_lock);
    MLT_DIAG("ESPlus player options legacy_mode=%d game_mode=%d audio_sync_enabled=%d video_sync_enabled=%d",
             legacy_mode_enabled != 0, game_mode_enabled != 0,
             audio_sync_enabled != 0, video_sync_enabled != 0);
}

/*
 * Native-call lifetime gate. This is deliberately independent of s_lock:
 * concurrent audio/video submissions may enter ESPlus together, while close
 * prevents new entries and waits for every admitted call to return.
 */
static pthread_mutex_t s_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_lifecycle_cond = PTHREAD_COND_INITIALIZER;
static unsigned s_lifecycle_active_calls;
static int s_lifecycle_accepting;

static int esplus_native_call_enter(void)
{
    int accepted;
    pthread_mutex_lock(&s_lifecycle_lock);
    accepted = s_lifecycle_accepting;
    if (accepted)
        ++s_lifecycle_active_calls;
    pthread_mutex_unlock(&s_lifecycle_lock);
    return accepted;
}

static void esplus_native_call_leave(void)
{
    pthread_mutex_lock(&s_lifecycle_lock);
    if (s_lifecycle_active_calls > 0)
        --s_lifecycle_active_calls;
    if (s_lifecycle_active_calls == 0)
        pthread_cond_broadcast(&s_lifecycle_cond);
    pthread_mutex_unlock(&s_lifecycle_lock);
}

static void esplus_native_calls_enable(void)
{
    pthread_mutex_lock(&s_lifecycle_lock);
    s_lifecycle_accepting = 1;
    pthread_mutex_unlock(&s_lifecycle_lock);
}

static pthread_mutex_t s_recovery_lock = PTHREAD_MUTEX_INITIALIZER;
static int opus_recovery_worker_start(void);
static void esplus_close_internal(void);
static void drain_audio_buffer_status_events(void);
static uint64_t esplus_mono_ns(void);
static void esplus_audio_rebuild_maybe_resume_locked(void);
static int prepare_watchdog_worker_start(void);
static int esplus_set_window_internal(int width, int height);
int esplus_set_window(int width, int height)
{
    int result;
    if (!esplus_native_call_enter()) return -1;
    result = esplus_set_window_internal(width, height);
    esplus_native_call_leave();
    return result;
}

static int esplus_start_prepare_if_ready(void);
static void esplus_prepare_watchdog_arm_locked(int stage, uint32_t timeout_ms);
static void esplus_prepare_watchdog_disarm_locked(void);
static pthread_t s_opus_recovery_thread;
static int s_opus_recovery_thread_started;
static unsigned s_player_generation;

/* Generation-scoped legacy seek coordination; never active with DisablePreroll. */
typedef enum {
    STARTUP_SYNC_CLOSED = 0,
    STARTUP_SYNC_IN_PROGRESS,
    STARTUP_SYNCED,
    STARTUP_SYNC_DEGRADED,
    STARTUP_SYNC_FAILED
} startup_sync_state_e;

enum {
    NATIVE_SEEK_OWNER_NONE = 0,
    NATIVE_SEEK_OWNER_STARTUP = 1,
    NATIVE_SEEK_OWNER_CATCHUP = 2
};

#define STARTUP_SYNC_THRESHOLD_MS 450u
#define STARTUP_SYNC_BUDGET_MS 12000u
#define STARTUP_SEEK_TIMEOUT_MS 3000u
#define STARTUP_SEEK_DIAGNOSTIC_DELAY_MS 250u

enum {
    CATCHUP_IDLE = 0,
    CATCHUP_PENDING,
    CATCHUP_COMPLETED,
    CATCHUP_FAILED
};

static volatile int s_startup_sync_state = STARTUP_SYNC_CLOSED;
static volatile int s_startup_sync_recovered;
static unsigned s_startup_sync_recovery_hits;
static volatile int s_session_active;
static uint64_t s_startup_expected_gen;
static volatile int s_startup_idr_ready;
static volatile int s_startup_clock_sample_valid;
static uint64_t s_startup_clock_sample_ms;
static volatile int s_startup_seek_started;
static volatile int s_startup_seek_required;
static volatile int s_startup_seek_done;
static volatile int s_startup_seek_call_in_flight;
static volatile int s_startup_seek_callback_fired;
static volatile int s_startup_retry_requested;
static uint64_t s_startup_sync_deadline_ms, s_startup_seek_deadline_ms;
static uint64_t s_startup_seek_attempts;
static volatile int s_native_seek_owner = NATIVE_SEEK_OWNER_NONE;
static volatile int s_native_seek_in_flight;
static uint64_t s_native_seek_seq;
static uint64_t s_seek_seq, s_active_seek_seq;
static int s_seek_call_in_flight, s_seek_callback_fired;
static volatile int s_catchup_state = CATCHUP_IDLE;

static volatile int s_catchup_completion_handled;
static uint64_t s_catchup_started_ms;
static int s_catchup_hits;
static int64_t s_corr_us;
static uint64_t s_tick_prev_ms;
static int s_base_n;
static int32_t s_base_min;
static int32_t s_lead0;

#define CATCHUP_SEEK_TIMEOUT_MS 12000u
#define NUDGE_FRESH_MS 100u
#define NUDGE_HYST_MS 10
#define NUDGE_BASE_TICKS 4
#define NUDGE_BACKOFF 4



#define ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY 128u
typedef struct {
    uint32_t sequence;
    unsigned player_generation;
    int stream;
    int status;
    uint64_t mono_timestamp_ms;
} esplus_audio_buffer_trace_slot_t;

static esplus_audio_buffer_trace_slot_t
    s_audio_buffer_trace_slots[ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY];
static uint32_t s_audio_buffer_trace_write_pos;
static uint32_t s_audio_buffer_trace_read_pos;
static uint32_t s_audio_buffer_trace_dropped;
static uint64_t s_audio_buffer_trace_dropped_reported;
static wmp_esplus_audio_info_t s_cached_opus_pcm_info;
static int s_cached_opus_pcm_info_valid;
static volatile int s_opus_fallback_error;
static volatile int s_opus_fallback_ready;
static int s_opus_fallback_attempted;
static wmp_esplus_video_info_t s_cached_video_info;
static void *s_cached_video_codec_data;
static int s_cached_video_info_valid;
static int s_cached_window_width, s_cached_window_height;
static pthread_cond_t s_state_cv = PTHREAD_COND_INITIALIZER;
static volatile int s_prepared, s_prepare_ok, s_started;
static volatile uint64_t s_video_start_completed_ms;
static int s_video_ready;
static int s_audio_ready;
static int s_prepare_failed, s_start_failed;
static int s_start_tried, s_player_closing;
static int s_start_submit_inflight;
static int s_first_video_submit_logged, s_first_audio_submit_logged;
static int s_first_video_prestart_logged, s_first_audio_prestart_logged;
static volatile int s_player_error;
static int s_audio_enabled = 1;
static int s_audio_registration_done;
static int s_prepare_requested;
static volatile int s_prepare_started;
static int s_video_preroll_ready, s_prepare_terminal;
static int s_prepare_call_inflight, s_prepare_close_waiting;
static pthread_t s_prepare_watchdog_thread;
static int s_prepare_watchdog_thread_started;
static uint64_t s_prepare_watchdog_deadline_ns, s_prepare_watchdog_epoch;
static unsigned s_prepare_watchdog_player_generation;
static int s_prepare_watchdog_stage;
static volatile uint64_t s_audio_preroll_first_ns, s_audio_preroll_packets, s_audio_preroll_bytes;
static volatile uint64_t s_audio_before_prepare, s_audio_before_ready;
static volatile uint32_t s_audio_preroll_codec;
static int s_audio_preroll_timed_out;
#ifdef WMP_ESPLUS_TRANSPORT_TEST_HOOKS
static volatile int s_test_video_feed_enabled = -1;
static volatile int s_test_video_ready = -1;
#endif
/* Give the host/capture/encoder path up to 5 s to deliver a complete IDR preroll. */
#define ESPLUS_PREROLL_TIMEOUT_MS 10000u
/* Audio registration is a separate client-side stage; keep its existing 3 s bound. */
#define ESPLUS_AUDIO_REGISTRATION_TIMEOUT_MS 10000u
#define ESPLUS_PREPARE_TIMEOUT_MS 10000u
#define ESPLUS_WATCHDOG_STAGE_NONE 0
#define ESPLUS_WATCHDOG_STAGE_PREROLL 1
#define ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION 2
#define ESPLUS_WATCHDOG_STAGE_PREPARE 3
#define ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL 4
#define ESPLUS_AUDIO_PREROLL_TIMEOUT_MS 3000u
static uint64_t s_idr_t0, s_idr_last;
static unsigned s_idr_n, s_video_tries;
static volatile int s_diag_submit_seen;
static volatile int s_diag_feeder_rejection_logged;
static volatile int s_diag_playback_clock_seen;
static volatile int s_diag_buffer_callbacks;
#define IDR_FIRST_MS 300
#define IDR_EVERY_MS 500
#define IDR_MAX 10

extern void LiRequestIdrFrame(void);

esplus_stats_t esplus_stats;
esplus_cfg_t esplus_cfg;
volatile int esplus_performance_stats_enabled;
static NudgeObsTransport s_nudge_obs_transport;
static int s_nudge_obs_transport_initialized;

static void nudge_observer_ensure_init_locked(void)
{
    if (!s_nudge_obs_transport_initialized) {
        nudge_obs_transport_init(&s_nudge_obs_transport, NULL);
        s_nudge_obs_transport_initialized = 1;
    }
}

static uint64_t s_last_video_pts_ms, s_last_audio_pts_ms;
static uint64_t s_nudge_obs_seek_seq;
static int s_last_audio_pts_valid; /* Protected by s_lock. */
static uint64_t s_last_video_t; /* monotonic time of newest accepted video packet */
volatile int s_need_idr;
static uint64_t s_stream_clock_origin_ns;
static uint64_t s_fps_t0;
static uint32_t s_fps_sub0;

void esplus_set_performance_stats_enabled(int enabled)
{
    pthread_mutex_lock(&s_lock);
    nudge_observer_ensure_init_locked();
    nudge_obs_transport_set_enabled(&s_nudge_obs_transport, enabled != 0);
    if (enabled) {
        s_fps_t0 = 0;
        s_fps_sub0 = __atomic_load_n(&esplus_stats.submitted, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.fps_submitted, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_total, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_min, UINT32_MAX, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_max, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_window_total, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_window_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_window_min, UINT32_MAX, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_window_max, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.capture_timing_window_total_us, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.capture_timing_window_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.capture_timing_window_min_us, UINT64_MAX, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.capture_timing_window_max_us, 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&esplus_performance_stats_enabled, enabled != 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lock);
}

static volatile uint32_t s_tick_seq;
static pthread_t s_smp_th;
static pthread_mutex_t s_smp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_smp_cv;
static int s_smp_run, s_smp_stop;

static int mlc_env_int(const char *name, int def)
{
    const char *v = getenv(name);
    char *end;
    long n;
    if (!v || !*v) return def;
    n = strtol(v, &end, 10);
    return *end || n < 0 ? def : (int)n;
}


static void load_cfg(void)
{
    const char *mode = getenv("MLENGINE_LATENCY_MODE");
    esplus_cfg.latency_mode = (!mode || !strcmp(mode, "nudge"))
        ? ESPLUS_LAT_NUDGE
        : !strcmp(mode, "arrival") ? ESPLUS_LAT_ARRIVAL : ESPLUS_LAT_OFF;
    esplus_cfg.target_depth_ms = mlc_env_int("MLENGINE_TARGET_DEPTH_MS", 100);
    esplus_cfg.nudge_max_ms_per_s = mlc_env_int("MLENGINE_NUDGE_MAX_MS_PER_S", 20);
    esplus_cfg.depth_poll_ms = mlc_env_int("MLENGINE_DEPTH_POLL_MS", 150);
    esplus_cfg.catchup_ms = mlc_env_int("MLENGINE_CATCHUP_MS", 150);
    if (esplus_cfg.depth_poll_ms < 50)
        esplus_cfg.depth_poll_ms = 50;
    if (!s_api.seek || !s_api.get_playing_time)
        esplus_cfg.catchup_ms = 0;
    if (!s_api.get_playing_time &&
        esplus_cfg.latency_mode == ESPLUS_LAT_NUDGE)
        esplus_cfg.latency_mode = ESPLUS_LAT_OFF;

    MLT("ordinary latency policy mode=%d target_depth_ms=%d nudge_limit_ms_per_s=%d catchup_threshold_ms=%d depth_poll_ms=%d clock_api=%d seek_api=%d family=%s",
        esplus_cfg.latency_mode, esplus_cfg.target_depth_ms,
        esplus_cfg.nudge_max_ms_per_s, esplus_cfg.catchup_ms,
        esplus_cfg.depth_poll_ms, s_api.get_playing_time != NULL,
        s_api.seek != NULL, wmp_esplus_family_name(s_api.selected_family));
}


static void nudge_reset(void)
{
    __atomic_store_n(&s_corr_us, 0, __ATOMIC_RELAXED);
    s_base_n = 0;
    s_base_min = 0;
    s_lead0 = 0;
}

static void nudge_update(int32_t lead, uint64_t now_ms)
{
    int64_t error_ms, step_us, cap_us, correction_us;

    if (esplus_cfg.latency_mode != ESPLUS_LAT_NUDGE)
        return;
    if (s_base_n < NUDGE_BASE_TICKS) {
        if (s_base_n == 0 || lead < s_base_min)
            s_base_min = lead;
        if (++s_base_n < NUDGE_BASE_TICKS)
            return;
        s_lead0 = s_base_min > 0 ? s_base_min : 1;
        MLT("NUDGE baseline lead_ms=%d target_ms=%d", s_lead0,
            esplus_cfg.target_depth_ms);
    }
    if (!s_tick_prev_ms || now_ms <= s_tick_prev_ms)
        return;

    error_ms = (int64_t)lead - esplus_cfg.target_depth_ms;
    step_us = (int64_t)esplus_cfg.nudge_max_ms_per_s *
        (int64_t)(now_ms - s_tick_prev_ms);
    correction_us = __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED);
    if (error_ms > NUDGE_HYST_MS)
        correction_us += error_ms * 1000 < step_us ? error_ms * 1000 : step_us;
    else if (error_ms < -NUDGE_HYST_MS)
        correction_us -= -error_ms * 1000 < step_us * NUDGE_BACKOFF
            ? -error_ms * 1000 : step_us * NUDGE_BACKOFF;

    cap_us = ((int64_t)s_lead0 - esplus_cfg.target_depth_ms) * 1000;
    if (cap_us < 0) cap_us = 0;
    if (correction_us > cap_us) correction_us = cap_us;
    if (correction_us > 1000000) correction_us = 1000000;
    if (correction_us < -1000000) correction_us = -1000000;
    __atomic_store_n(&s_corr_us, correction_us, __ATOMIC_RELAXED);
}

uint64_t esplus_mono_ms(void);

int esplus_catchup_completed(void)
{
    return __atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE) == CATCHUP_COMPLETED;
}

int esplus_get_nudge_diagnostic(NudgeObsTransportSnapshot *out)
{
    if (!out) return -1;
    if (!s_nudge_obs_transport_initialized ||
        !nudge_obs_transport_is_enabled(&s_nudge_obs_transport)) {
        memset(out, 0, sizeof(*out));
        out->diagnostic.state = NUDGE_DIAG_UNAVAILABLE;
        out->diagnostic.severity = NUDGE_SEVERITY_NONE;
        out->candidate = NUDGE_DIAG_UNAVAILABLE;
        return 0;
    }
    nudge_obs_transport_consume(&s_nudge_obs_transport, esplus_mono_ms(), out);
    return 0;
}

uint32_t esplus_sample_seq(void) { return s_tick_seq; }
uint64_t esplus_mono_ms(void);


int esplus_video_ready(void)
{
#ifdef WMP_ESPLUS_TRANSPORT_TEST_HOOKS
    int test_override = __atomic_load_n(&s_test_video_ready, __ATOMIC_ACQUIRE);
    if (test_override >= 0)
        return test_override;
#endif
    uint64_t playing_ms = 0;
    uint64_t now_ms = esplus_mono_ms();
    int ready = 0;

    /* Modern mode bypasses Legacy synchronization and correction gates.
     * ESPlus-accepted DisablePreroll separately controls prepare and feed readiness. */
    if (!__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&s_lock);
        ready = s_pl != NULL &&
            __atomic_load_n(&s_started, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&esplus_stats.submitted, __ATOMIC_ACQUIRE) > 0;
        pthread_mutex_unlock(&s_lock);
        return ready;
    }

    pthread_mutex_lock(&s_lock);
    if (s_pl && __atomic_load_n(&s_started, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE) ==
            STARTUP_SYNC_IN_PROGRESS) {
        int state = __atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE);
        int startup_video_evidence =
            __atomic_load_n(&esplus_stats.submitted, __ATOMIC_ACQUIRE) > 0 &&
            __atomic_load_n(&s_startup_idr_ready, __ATOMIC_ACQUIRE);
        int startup_seek_timeout =
            __atomic_load_n(&s_native_seek_owner, __ATOMIC_ACQUIRE) ==
                NATIVE_SEEK_OWNER_STARTUP &&
            __atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE) &&
            s_startup_seek_deadline_ms && now_ms >= s_startup_seek_deadline_ms;
        int startup_budget_timeout =
            s_startup_sync_deadline_ms && now_ms >= s_startup_sync_deadline_ms;

        if (startup_video_evidence && (startup_seek_timeout || startup_budget_timeout)) {
            __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_DEGRADED, __ATOMIC_RELEASE);
            state = STARTUP_SYNC_DEGRADED;
            if (startup_seek_timeout)
                MLT("startup sync: seek callback timed out; entering DEGRADED with native seek still correlated");
            if (startup_budget_timeout)
                MLT("startup sync: %u ms correction budget expired; entering DEGRADED",
                    STARTUP_SYNC_BUDGET_MS);
        }

        if (state == STARTUP_SYNC_IN_PROGRESS &&
            __atomic_load_n(&s_startup_seek_started, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&s_startup_seek_done, __ATOMIC_ACQUIRE) &&
            startup_video_evidence &&
            !__atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE) &&
            wmp_esplus_adapter_get_playing_time(&s_adapter, &playing_ms)) {
            if (!__atomic_load_n(&s_startup_clock_sample_valid, __ATOMIC_ACQUIRE)) {
                s_startup_clock_sample_ms = playing_ms;
                __atomic_store_n(&s_startup_clock_sample_valid, 1, __ATOMIC_RELEASE);
            } else if (playing_ms > s_startup_clock_sample_ms) {
                int64_t residual = (int64_t)s_last_video_pts_ms - (int64_t)playing_ms;
                uint64_t magnitude = residual < 0
                    ? (uint64_t)(-residual) : (uint64_t)residual;
                if (magnitude <= STARTUP_SYNC_THRESHOLD_MS) {
                    __atomic_store_n(&s_startup_sync_state, STARTUP_SYNCED, __ATOMIC_RELEASE);
                    state = STARTUP_SYNCED;
                    MLT("startup sync: residual_depth_ms=%lld within threshold=%u; SYNCED",
                        (long long)residual, STARTUP_SYNC_THRESHOLD_MS);
                } else if (s_startup_sync_deadline_ms &&
                           now_ms < s_startup_sync_deadline_ms) {
                    __atomic_store_n(&s_startup_retry_requested, 1, __ATOMIC_RELEASE);
                    __atomic_store_n(&s_startup_clock_sample_valid, 0, __ATOMIC_RELEASE);
                    MLT("startup sync: residual_depth_ms=%lld exceeds threshold=%u; retry requested",
                        (long long)residual, STARTUP_SYNC_THRESHOLD_MS);
                } else {
                    __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_DEGRADED, __ATOMIC_RELEASE);
                    state = STARTUP_SYNC_DEGRADED;
                    MLT("startup sync: residual_depth_ms=%lld exceeds threshold; no retry budget remains",
                        (long long)residual);
                }
            }
        }
        ready = state == STARTUP_SYNCED || state == STARTUP_SYNC_DEGRADED;
    }
    {
        int state = __atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE);
        ready = s_pl != NULL &&
            __atomic_load_n(&s_started, __ATOMIC_ACQUIRE) &&
            (state == STARTUP_SYNCED || state == STARTUP_SYNC_DEGRADED);
    }
    if (ready)
        __atomic_store_n(&s_session_active, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lock);

    return ready;
}


#ifndef WMP_ESPLUS_TRANSPORT_TEST
void esplus_startup_idr_accepted(uint64_t generation, int64_t pts_ms)
{
    (void)pts_ms; /* Used only by optional diagnostics builds. */
    if (!__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE))
        return;
    if (generation == __atomic_load_n(&s_startup_expected_gen, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE) ==
            STARTUP_SYNC_IN_PROGRESS &&
        __atomic_load_n(&s_startup_seek_started, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s_startup_clock_sample_valid, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_idr_ready, 1, __ATOMIC_RELEASE);
        MLT_DIAG("startup sync: accepted target-generation IDR generation=%llu pts_ms=%lld",
            (unsigned long long)generation, (long long)pts_ms);
    }
}
#endif

static uint64_t esplus_mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void esplus_prepare_watchdog_arm_locked(int stage, uint32_t timeout_ms)
{
    ++s_prepare_watchdog_epoch;
    s_prepare_watchdog_stage = stage;
    s_prepare_watchdog_player_generation = __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
    s_prepare_watchdog_deadline_ns = esplus_mono_ns() + (uint64_t)timeout_ms * 1000000ull;
    pthread_cond_broadcast(&s_state_cv);
}
static void esplus_prepare_watchdog_disarm_locked(void)
{
    ++s_prepare_watchdog_epoch;
    s_prepare_watchdog_stage = ESPLUS_WATCHDOG_STAGE_NONE;
    s_prepare_watchdog_deadline_ns = 0;
    pthread_cond_broadcast(&s_state_cv);
}
extern void VidEsplus_BeginPlayerRebuild(void);
extern uint64_t VidEsplus_GetTransportGeneration(void);
extern void VidEsplus_NotifyVideoReady(void);
static void esplus_prepare_watchdog_expire(unsigned player_generation,
        uint64_t watchdog_epoch, uint64_t transport_generation, int stage)
{
    int valid = 0, report_failure = 0;
    pthread_mutex_lock(&s_recovery_lock);
    pthread_mutex_lock(&s_lock);
    if (s_player_generation == player_generation &&
        s_prepare_watchdog_epoch == watchdog_epoch &&
        s_prepare_watchdog_deadline_ns == 0 && s_prepare_requested &&
        !s_prepare_failed && !s_prepare_terminal &&
        !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE)) {
        if (stage == ESPLUS_WATCHDOG_STAGE_PREROLL) valid = !s_video_preroll_ready;
        else if (stage == ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION)
            valid = (s_video_preroll_ready ||
                     __atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE)) &&
                s_audio_enabled && !s_audio_registration_done;
        else if (stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL)
            valid = s_video_preroll_ready && s_audio_enabled && s_audio_registration_done &&
                !__atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&s_audio_preroll_packets, __ATOMIC_ACQUIRE) &&
                !s_audio_preroll_timed_out;
        else if (stage == ESPLUS_WATCHDOG_STAGE_PREPARE)
            valid = __atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE) &&
                !(__atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok &&
                  (__atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE) ||
                   (__atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) &&
                    (!s_audio_enabled || __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE)))));
        if (valid && stage != ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL) {
            s_prepare_terminal = 1;
            __atomic_store_n(&s_player_closing, 1, __ATOMIC_RELEASE);
            esplus_prepare_watchdog_disarm_locked();
        }
    }
    pthread_mutex_unlock(&s_lock);
    if (valid && stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL) {
        if (VidEsplus_GetTransportGeneration() == transport_generation) {
            pthread_mutex_lock(&s_lock);
            if (s_player_generation == player_generation &&
                s_prepare_watchdog_epoch == watchdog_epoch &&
                s_prepare_requested && !s_prepare_started && !s_prepare_failed &&
                !s_prepare_terminal && !s_audio_preroll_packets) {
                s_audio_preroll_timed_out = 1;
                esplus_prepare_watchdog_disarm_locked();
            } else {
                valid = 0;
            }
            pthread_mutex_unlock(&s_lock);
            if (valid) {
                MLT("audio preroll timeout: no packet received within %ums; continuing prepare_async without audio preroll",
                    ESPLUS_AUDIO_PREROLL_TIMEOUT_MS);
                pthread_mutex_unlock(&s_recovery_lock);
                (void)esplus_start_prepare_if_ready();
                return;
            }
        } else {
            pthread_mutex_lock(&s_lock);
            if (s_player_generation == player_generation && s_prepare_requested &&
                !s_prepare_started && !s_prepare_failed)
                esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL,
                                                   ESPLUS_AUDIO_PREROLL_TIMEOUT_MS);
            pthread_mutex_unlock(&s_lock);
            valid = 0;
        }
    }
    if (valid && VidEsplus_GetTransportGeneration() == transport_generation) {
        MLT("ESPlus startup watchdog timeout stage=%d player_generation=%u transport_generation=%llu",
            stage, player_generation, (unsigned long long)transport_generation);
        VidEsplus_BeginPlayerRebuild();
        esplus_close_internal();
        pthread_mutex_lock(&s_lock);
        s_prepare_terminal = 1;
        s_prepare_failed = 1;
        s_prepare_requested = 0;
        __atomic_store_n(&s_prepare_started, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_player_error, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s_player_closing, 1, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&s_state_cv);
        pthread_mutex_unlock(&s_lock);
        report_failure = 1;
    } else if (valid) {
        pthread_mutex_lock(&s_lock);
        s_prepare_terminal = 0;
        __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
        if (s_prepare_requested && !s_prepare_failed)
            esplus_prepare_watchdog_arm_locked(stage,
                stage == ESPLUS_WATCHDOG_STAGE_PREPARE ? ESPLUS_PREPARE_TIMEOUT_MS :
                stage == ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION ? ESPLUS_AUDIO_REGISTRATION_TIMEOUT_MS :
                stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL ? ESPLUS_AUDIO_PREROLL_TIMEOUT_MS :
                ESPLUS_PREROLL_TIMEOUT_MS);
        pthread_cond_broadcast(&s_state_cv);
        pthread_mutex_unlock(&s_lock);
    }
    pthread_mutex_unlock(&s_recovery_lock);
    if (report_failure) LiReportVideoRendererError();
}
static void *prepare_watchdog_worker(void *unused)
{
    (void)unused;
    for (;;) {
        unsigned player_generation;
        uint64_t watchdog_epoch, transport_generation;
        int stage;
        pthread_mutex_lock(&s_lock);
        for (;;) {
            uint64_t now_ns, remaining_ns;
            struct timespec wake;
            if (!s_prepare_watchdog_deadline_ns) {
                pthread_cond_wait(&s_state_cv, &s_lock);
                continue;
            }
            now_ns = esplus_mono_ns();
            if (now_ns >= s_prepare_watchdog_deadline_ns) {
                player_generation = s_prepare_watchdog_player_generation;
                watchdog_epoch = s_prepare_watchdog_epoch;
                stage = s_prepare_watchdog_stage;
                s_prepare_watchdog_deadline_ns = 0;
                break;
            }
            remaining_ns = s_prepare_watchdog_deadline_ns - now_ns;
            if (remaining_ns > 100000000ull) remaining_ns = 100000000ull;
            clock_gettime(CLOCK_REALTIME, &wake);
            wake.tv_sec += (time_t)(remaining_ns / 1000000000ull);
            wake.tv_nsec += (long)(remaining_ns % 1000000000ull);
            if (wake.tv_nsec >= 1000000000L) { ++wake.tv_sec; wake.tv_nsec -= 1000000000L; }
            (void)pthread_cond_timedwait(&s_state_cv, &s_lock, &wake);
        }
        pthread_mutex_unlock(&s_lock);
        transport_generation = VidEsplus_GetTransportGeneration();
        esplus_prepare_watchdog_expire(player_generation, watchdog_epoch,
                                        transport_generation, stage);
    }
    return NULL;
}

#ifdef WMP_ESPLUS_TRANSPORT_TEST_HOOKS
int esplus_prepare_watchdog_test_fire(int stage, unsigned callback_mask,
                                      int stale_player, int stale_transport)
{
    unsigned player_generation;
    uint64_t watchdog_epoch, transport_generation;
    int terminal;
    pthread_mutex_lock(&s_lock);
    s_prepare_terminal = 0;
    __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
    s_prepare_requested = 1;
    s_prepare_failed = 0;
    s_audio_preroll_timed_out = 0;
    __atomic_store_n(&s_audio_preroll_packets, 0, __ATOMIC_RELEASE);
    s_video_preroll_ready = stage != ESPLUS_WATCHDOG_STAGE_PREROLL;
    s_audio_enabled = stage == ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION ||
                      stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL;
    s_audio_registration_done = stage != ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION;
    __atomic_store_n(&s_prepare_started, stage == ESPLUS_WATCHDOG_STAGE_PREPARE, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_ready, (callback_mask & 1u) != 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_ready, (callback_mask & 2u) != 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_prepared, (callback_mask & 4u) != 0, __ATOMIC_RELEASE);
    s_prepare_ok = (callback_mask & 8u) != 0;
    ++s_prepare_watchdog_epoch;
    s_prepare_watchdog_stage = stage;
    s_prepare_watchdog_deadline_ns = 0;
    player_generation = __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
    if (stale_player) ++player_generation;
    s_prepare_watchdog_player_generation = player_generation;
    watchdog_epoch = s_prepare_watchdog_epoch;
    pthread_mutex_unlock(&s_lock);

    transport_generation = VidEsplus_GetTransportGeneration();
    if (stale_transport)
        transport_generation = transport_generation ? transport_generation - 1 : UINT64_MAX;
    esplus_prepare_watchdog_expire(player_generation, watchdog_epoch,
                                   transport_generation, stage);

    pthread_mutex_lock(&s_lock);
    terminal = s_prepare_terminal;
    pthread_mutex_unlock(&s_lock);
    return terminal;
}

int esplus_prepare_watchdog_test_is_armed(void)
{
    int armed;
    pthread_mutex_lock(&s_lock);
    armed = s_prepare_watchdog_deadline_ns != 0;
    pthread_mutex_unlock(&s_lock);
    return armed;
}
void esplus_prepare_watchdog_test_set_call_inflight(int active)
{
    pthread_mutex_lock(&s_lock);
    s_prepare_call_inflight = active != 0;
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
}
int esplus_prepare_watchdog_test_is_waiting_for_call(void)
{
    int waiting;
    pthread_mutex_lock(&s_lock);
    waiting = s_prepare_close_waiting;
    pthread_mutex_unlock(&s_lock);
    return waiting;
}
#endif

static int prepare_watchdog_worker_start(void)
{
    if (s_prepare_watchdog_thread_started) return 0;
    if (pthread_create(&s_prepare_watchdog_thread, NULL, prepare_watchdog_worker, NULL) != 0)
        return -1;
    pthread_detach(s_prepare_watchdog_thread);
    s_prepare_watchdog_thread_started = 1;
    return 0;
}
int esplus_video_feed_enabled(void)
{
#ifdef WMP_ESPLUS_TRANSPORT_TEST_HOOKS
    int override = __atomic_load_n(&s_test_video_feed_enabled, __ATOMIC_ACQUIRE);
    if (override >= 0) return override;
#endif
    return __atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) ||
        (__atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE) &&
         __atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok);
}
#ifdef WMP_ESPLUS_TRANSPORT_TEST_HOOKS
void esplus_video_feed_test_set(int enabled)
{
    __atomic_store_n(&s_test_video_feed_enabled, enabled, __ATOMIC_RELEASE);
}
void esplus_video_ready_test_set(int ready)
{
    __atomic_store_n(&s_test_video_ready, ready, __ATOMIC_RELEASE);
}
#endif

void esplus_video_preroll_ready(void)
{
    pthread_mutex_lock(&s_lock);
    if (!__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) && !s_prepare_terminal) {
        s_video_preroll_ready = 1;
        if (s_prepare_requested && !__atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE) && s_audio_enabled && !s_audio_registration_done)
            esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION,
                                               ESPLUS_AUDIO_REGISTRATION_TIMEOUT_MS);
    }
    pthread_mutex_unlock(&s_lock);
    MLT("video preroll ready: complete access units and current-generation IDR retained");
    (void)esplus_start_prepare_if_ready();
}
void esplus_audio_preroll_record(uint32_t bytes, uint32_t codec)
{
    uint64_t now_ns = esplus_mono_ns(), expected = 0;
    (void)__atomic_compare_exchange_n(&s_audio_preroll_first_ns, &expected, now_ns, 0,
                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_audio_preroll_packets, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_audio_preroll_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_preroll_codec, codec, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&s_audio_before_prepare, 1, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&s_audio_before_ready, 1, __ATOMIC_RELAXED);
    (void)esplus_start_prepare_if_ready();
}


void esplus_stream_clock_reset(void)
{
    __atomic_store_n(&s_stream_clock_origin_ns, 0, __ATOMIC_RELEASE);
}

unsigned esplus_player_generation(void)
{
    return __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
}

static void esplus_audio_rebuild_maybe_resume_locked(void)
{
    unsigned generation;
    /* Caller holds s_lock. Preserve the global s_lock -> audio-mutex order. */
    if (!s_audio_enabled ||
        !__atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE) ||
        !esplus_stream_clock_pts_ns() ||
        __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) ||
        s_prepare_terminal || s_prepare_failed || s_start_failed ||
        __atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE))
        return;
    generation = __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
    AudEsplus_EndAudioRebuild(generation);
}

void esplus_stream_clock_start(void)
{
    uint64_t expected = 0;
    uint64_t now = esplus_mono_ns();
    (void)__atomic_compare_exchange_n(&s_stream_clock_origin_ns, &expected, now,
                                      0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
}

uint64_t esplus_stream_clock_pts_ns(void)
{
    uint64_t origin = __atomic_load_n(&s_stream_clock_origin_ns, __ATOMIC_ACQUIRE);
    uint64_t now;
    if (!origin) return 0;
    now = esplus_mono_ns();
    return now >= origin ? now - origin : 0;
}

uint64_t esplus_mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}



int esplus_video_sync_status(void)
{
    int state;
    if (!__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE))
        return 1;
    state = __atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE);
    if (state == STARTUP_SYNCED)
        return 1;
    if (state == STARTUP_SYNC_DEGRADED)
        return __atomic_load_n(&s_startup_sync_recovered, __ATOMIC_ACQUIRE) ? 1 : 3;
    if (state == STARTUP_SYNC_IN_PROGRESS)
        return __atomic_load_n(&s_native_seek_owner, __ATOMIC_ACQUIRE) ==
                   NATIVE_SEEK_OWNER_STARTUP &&
               __atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE) ? 2 : 0;
    return 4;
}

static void esplus_startup_sync_tick(uint64_t now_ms)
{
    uint64_t target_pts_ms = 0;
    uint64_t seek_seq = 0;
    uint64_t start_ms = 0;
    int32_t depth_ms = 0;
    int audio_enabled = 0;
    int do_seek = 0;
    int request_idr = 0;

    if (!__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE))
        return;

    pthread_mutex_lock(&s_lock);
    if (!s_pl || !__atomic_load_n(&s_started, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s_lock);
        return;
    }

    if (__atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE) ==
        STARTUP_SYNC_CLOSED) {
        start_ms = __atomic_load_n(&s_video_start_completed_ms, __ATOMIC_ACQUIRE);
        __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_IN_PROGRESS, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_sync_recovered, 0, __ATOMIC_RELEASE);
        s_startup_sync_recovery_hits = 0;
        __atomic_store_n(&s_session_active, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_seek_started, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_seek_required, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_seek_done, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_idr_ready, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_clock_sample_valid, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_retry_requested, 0, __ATOMIC_RELEASE);
        s_startup_sync_deadline_ms = start_ms + STARTUP_SYNC_BUDGET_MS;
        __atomic_store_n(&s_startup_expected_gen, VidEsplus_GetTransportGeneration(),
                         __ATOMIC_RELEASE);
        MLT("startup sync: ordinary-preroll synchronization started generation=%llu budget_ms=%u",
            (unsigned long long)__atomic_load_n(&s_startup_expected_gen, __ATOMIC_ACQUIRE),
            STARTUP_SYNC_BUDGET_MS);
    }

    if (__atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE) !=
        STARTUP_SYNC_IN_PROGRESS) {
        pthread_mutex_unlock(&s_lock);
        return;
    }

    if (!s_api.get_playing_time) {
        __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_DEGRADED, __ATOMIC_RELEASE);
        __atomic_store_n(&s_session_active, 1, __ATOMIC_RELEASE);
        MLT("startup sync: playback clock unavailable; continuing DEGRADED without correction seeks");
        pthread_mutex_unlock(&s_lock);
        return;
    }

    if (!__atomic_load_n(&s_startup_seek_started, __ATOMIC_ACQUIRE)) {
        start_ms = __atomic_load_n(&s_video_start_completed_ms, __ATOMIC_ACQUIRE);
        if (!start_ms || now_ms < start_ms ||
            now_ms - start_ms < STARTUP_SEEK_DIAGNOSTIC_DELAY_MS) {
            pthread_mutex_unlock(&s_lock);
            return;
        }
        if (!wmp_esplus_adapter_get_playing_time(&s_adapter, &target_pts_ms) ||
            target_pts_ms == 0 || s_last_video_pts_ms == 0) {
            pthread_mutex_unlock(&s_lock);
            return;
        }
        depth_ms = (int32_t)((int64_t)s_last_video_pts_ms - (int64_t)target_pts_ms);
        __atomic_store_n(&s_startup_seek_started, 1, __ATOMIC_RELEASE);
        if (!s_startup_sync_deadline_ms)
            s_startup_sync_deadline_ms = start_ms + STARTUP_SYNC_BUDGET_MS;
        if ((uint64_t)(depth_ms < 0 ? -(int64_t)depth_ms : depth_ms) >
            STARTUP_SYNC_THRESHOLD_MS && s_api.seek) {
            do_seek = 1;
            audio_enabled = s_audio_enabled;
            target_pts_ms = s_last_video_pts_ms;
        } else if ((uint64_t)(depth_ms < 0 ? -(int64_t)depth_ms : depth_ms) >
                   STARTUP_SYNC_THRESHOLD_MS) {
            __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_DEGRADED, __ATOMIC_RELEASE);
            __atomic_store_n(&s_session_active, 1, __ATOMIC_RELEASE);
            request_idr = 1;
            MLT("startup sync: seek API unavailable at depth=%d ms; continuing DEGRADED",
                depth_ms);
        } else {
            __atomic_store_n(&s_startup_seek_done, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s_startup_expected_gen, VidEsplus_GetTransportGeneration(),
                             __ATOMIC_RELEASE);
            request_idr = 1;
            MLT("startup sync: initial depth=%d ms within threshold=%u; waiting for current-generation IDR",
                depth_ms, STARTUP_SYNC_THRESHOLD_MS);
        }
    } else if (s_api.seek &&
               __atomic_exchange_n(&s_startup_retry_requested, 0, __ATOMIC_ACQ_REL) &&
               __atomic_load_n(&s_startup_seek_done, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE) &&
               s_startup_sync_deadline_ms && now_ms < s_startup_sync_deadline_ms) {
        do_seek = 1;
        audio_enabled = s_audio_enabled;
        target_pts_ms = s_last_video_pts_ms;
        depth_ms = esplus_stats.depth_ms;
    }

    if (do_seek) {
        seek_seq = ++s_startup_seek_attempts;
        if (!seek_seq) seek_seq = ++s_startup_seek_attempts;
        __atomic_store_n(&s_startup_seek_required, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_seek_done, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_seek_call_in_flight, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s_startup_seek_callback_fired, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_STARTUP, __ATOMIC_RELEASE);
        __atomic_store_n(&s_native_seek_seq, seek_seq, __ATOMIC_RELEASE);
        __atomic_store_n(&s_native_seek_in_flight, 1, __ATOMIC_RELEASE);
        s_startup_seek_deadline_ms = now_ms + STARTUP_SEEK_TIMEOUT_MS;
    }
    pthread_mutex_unlock(&s_lock);

    if (request_idr)
        LiRequestIdrFrame();

    if (do_seek) {
        int audio_barrier = !audio_enabled || AudEsplus_BeginCatchupSeek();
        int video_barrier = 0;
        int accepted = 0;
        int seek_raw = INT_MIN;
        uint64_t previous_generation = 0;

        if (audio_barrier)
            video_barrier = VidEsplus_BeginSeek();
        if (audio_barrier && video_barrier &&
            esplus_native_call_enter()) {
            previous_generation = VidEsplus_GetTransportGeneration();
            accepted = wmp_esplus_adapter_seek(&s_adapter, target_pts_ms, &seek_raw);
            esplus_native_call_leave();
        }

        if (accepted) {
            __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
            if (audio_enabled) {
                pthread_mutex_lock(&s_lock);
                s_last_audio_pts_valid = 0;
                pthread_mutex_unlock(&s_lock);
            }
            __atomic_store_n(&s_startup_expected_gen, previous_generation + 1,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&s_startup_idr_ready, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_startup_clock_sample_valid, 0, __ATOMIC_RELEASE);
            VidEsplus_EndSeek(1);
            if (audio_enabled)
                AudEsplus_EndCatchupSeek(1);
                    if (VidEsplus_GetTransportGeneration() != previous_generation + 1) {
                pthread_mutex_lock(&s_lock);
                __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_DEGRADED, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&s_lock);
                MLT("startup sync: accepted seek but transport generation did not advance as expected");
            }
        } else {
            if (video_barrier)
                VidEsplus_EndSeek(0);
            if (audio_enabled && audio_barrier)
                AudEsplus_EndCatchupSeek(0);
            pthread_mutex_lock(&s_lock);
            __atomic_store_n(&s_startup_seek_call_in_flight, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_startup_seek_required, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_startup_seek_done, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_seq, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_in_flight, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_NONE, __ATOMIC_RELEASE);
            __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_DEGRADED, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&s_lock);
            MLT("startup sync: seek not accepted/barrier unavailable raw=%d; continuing DEGRADED",
                seek_raw);
        }

        pthread_mutex_lock(&s_lock);
        __atomic_store_n(&s_startup_seek_call_in_flight, 0, __ATOMIC_RELEASE);
        if (accepted && __atomic_load_n(&s_startup_seek_callback_fired, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_startup_seek_done, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s_startup_seek_required, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_seq, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_in_flight, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_NONE, __ATOMIC_RELEASE);
            s_startup_seek_deadline_ms = 0;
        }
        pthread_mutex_unlock(&s_lock);
        if (accepted)
            LiRequestIdrFrame();
    }
}


void esplus_sample_tick(uint64_t now_ms)
{
    uint64_t play = 0;
    NudgeObsRecord obs_record;
    uint32_t obs_epoch = 0;
    int publish_obs = 0;
    memset(&obs_record, 0, sizeof(obs_record));
    uint64_t catchup_pts_ms = 0;
    uint64_t catchup_seq = 0;
    int request_idr = 0;
    int do_catchup_seek = 0;
    int catchup_audio_enabled = 0;

    pthread_mutex_lock(&s_lock);
    esplus_stats.audio_depth_ms = INT32_MIN;
    esplus_stats.audio_depth_aligned_ms = INT32_MIN;

    if (s_pl && __atomic_load_n(&s_started, __ATOMIC_ACQUIRE)) {
        /* Seek completion timeout is independent of playback-clock availability. */
        if (__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE) == CATCHUP_PENDING &&
            now_ms >= s_catchup_started_ms &&
            now_ms - s_catchup_started_ms >= CATCHUP_SEEK_TIMEOUT_MS) {
            __atomic_store_n(&s_catchup_state, CATCHUP_FAILED, __ATOMIC_RELEASE);
            s_active_seek_seq = 0;
            MLT("catch-up seek callback timeout after %u ms; retaining native callback correlation",
                CATCHUP_SEEK_TIMEOUT_MS);
        }
        int need_clock =
            __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE) ||
            (__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE) &&
             __atomic_load_n(&s_session_active, __ATOMIC_ACQUIRE) == 1 &&
             (esplus_cfg.latency_mode == ESPLUS_LAT_NUDGE || esplus_cfg.catchup_ms > 0)) ||
            __atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE) ==
                STARTUP_SYNC_IN_PROGRESS;

        if (need_clock && wmp_esplus_adapter_get_playing_time(&s_adapter, &play)) {
            int64_t depth = (int64_t)s_last_video_pts_ms - (int64_t)play;
            int32_t depth_ms = depth > INT32_MAX ? INT32_MAX :
                depth < INT32_MIN + 1LL ? INT32_MIN + 1 : (int32_t)depth;

            esplus_stats.playing_ms = play > UINT32_MAX ? UINT32_MAX : (uint32_t)play;
            esplus_stats.depth_ms = depth_ms;
            if (s_last_audio_pts_valid) {
                int64_t audio_depth = (int64_t)s_last_audio_pts_ms - (int64_t)play;
                int64_t correction_ms =
                    __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED) / 1000;
                int64_t aligned;
                if (audio_depth > INT32_MAX) audio_depth = INT32_MAX;
                if (audio_depth < INT32_MIN + 1LL) audio_depth = INT32_MIN + 1;
                esplus_stats.audio_depth_ms = (int32_t)audio_depth;
                aligned = audio_depth - correction_ms;
                if (aligned > INT32_MAX) aligned = INT32_MAX;
                if (aligned < INT32_MIN + 1LL) aligned = INT32_MIN + 1;
                esplus_stats.audio_depth_aligned_ms = (int32_t)aligned;
            }

            if (__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&s_session_active, __ATOMIC_ACQUIRE) == 1) {
                uint64_t age_ms = s_last_video_t && now_ms >= s_last_video_t
                    ? now_ms - s_last_video_t : UINT64_MAX;
                int fresh = age_ms <= NUDGE_FRESH_MS;
                int32_t lead = depth_ms;
                int catchup_state =
                    __atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE);
                int catchup_completed_now = 0;

                if (fresh && age_ms <= INT32_MAX) {
                    int64_t lead64 = (int64_t)depth_ms + (int64_t)age_ms;
                    lead = lead64 > INT32_MAX ? INT32_MAX :
                        lead64 < INT32_MIN + 1LL ? INT32_MIN + 1 : (int32_t)lead64;
                }

                if (catchup_state == CATCHUP_COMPLETED &&
                    !__atomic_exchange_n(&s_catchup_completion_handled, 1,
                                         __ATOMIC_ACQ_REL)) {
                    nudge_reset();
                    s_tick_prev_ms = 0;
                    catchup_completed_now = 1;
                    MLT("catch-up completion handled; NUDGE baseline reset");
                }

                if (!catchup_completed_now && play > 0 && fresh &&
                    esplus_cfg.latency_mode == ESPLUS_LAT_NUDGE &&
                    !__atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE) &&
                    catchup_state != CATCHUP_PENDING)
                    nudge_update(lead, now_ms);

                if (__atomic_load_n(&s_startup_sync_state, __ATOMIC_ACQUIRE) ==
                        STARTUP_SYNC_DEGRADED &&
                    !__atomic_load_n(&s_startup_sync_recovered, __ATOMIC_ACQUIRE) &&
                    play > 0 && fresh &&
                    !__atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE)) {
                    int recovered_by_catchup =
                        catchup_state == CATCHUP_COMPLETED &&
                        esplus_cfg.catchup_ms > 0 &&
                        depth_ms <= esplus_cfg.catchup_ms;
                    int64_t nudge_error =
                        (int64_t)lead - esplus_cfg.target_depth_ms;
                    int recovered_by_nudge =
                        esplus_cfg.latency_mode == ESPLUS_LAT_NUDGE &&
                        s_base_n >= NUDGE_BASE_TICKS &&
                        nudge_error >= -NUDGE_HYST_MS &&
                        nudge_error <= NUDGE_HYST_MS;
                    if (recovered_by_catchup || recovered_by_nudge) {
                        if (s_startup_sync_recovery_hits < 4)
                            ++s_startup_sync_recovery_hits;
                        if (s_startup_sync_recovery_hits >=
                            (recovered_by_catchup ? 2u : 4u)) {
                            __atomic_store_n(&s_startup_sync_recovered, 1,
                                             __ATOMIC_RELEASE);
                            MLT("startup sync: DEGRADED state recovered by %s; clearing convergence indicator",
                                recovered_by_catchup ? "catch-up" : "NUDGE");
                        }
                    } else {
                        s_startup_sync_recovery_hits = 0;
                    }
                }

                if (play > 0 && esplus_cfg.catchup_ms > 0 &&
                    catchup_state == CATCHUP_IDLE &&
                    !__atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE)) {
                    if (depth_ms > esplus_cfg.catchup_ms) {
                        if (s_catchup_hits < 2)
                            ++s_catchup_hits;
                    } else {
                        s_catchup_hits = 0;
                    }
                    if (s_catchup_hits >= 2 && s_last_video_pts_ms > 0) {
                        catchup_seq = ++s_seek_seq;
                        if (!catchup_seq) catchup_seq = ++s_seek_seq;
                        s_active_seek_seq = catchup_seq;
                        catchup_pts_ms = s_last_video_pts_ms;
                        catchup_audio_enabled = s_audio_enabled;
                        s_catchup_started_ms = now_ms;
                        __atomic_store_n(&s_catchup_completion_handled, 0, __ATOMIC_RELEASE);
                        __atomic_store_n(&s_catchup_state, CATCHUP_PENDING, __ATOMIC_RELEASE);
                        __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_CATCHUP, __ATOMIC_RELEASE);
                        __atomic_store_n(&s_native_seek_seq, catchup_seq, __ATOMIC_RELEASE);
                        __atomic_store_n(&s_native_seek_in_flight, 1, __ATOMIC_RELEASE);
                        s_seek_call_in_flight = 1;
                        s_seek_callback_fired = 0;
                        do_catchup_seek = 1;
                        s_catchup_hits = 0;
                        MLT("catch-up scheduled seq=%llu depth_ms=%d threshold_ms=%d",
                            (unsigned long long)catchup_seq, depth_ms,
                            esplus_cfg.catchup_ms);
                    }
                }

                s_tick_prev_ms = now_ms;
            }
        }

        if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
            uint32_t submitted = __atomic_load_n(&esplus_stats.submitted, __ATOMIC_RELAXED);
            if (submitted > 0) {
                if (!s_fps_t0) {
                    s_fps_t0 = now_ms;
                    s_fps_sub0 = submitted;
                } else if (now_ms > s_fps_t0 && now_ms - s_fps_t0 >= 1000) {
                    uint64_t elapsed = now_ms - s_fps_t0;
                    uint32_t accepted = submitted - s_fps_sub0;
                    esplus_stats.fps_submitted =
                        (uint32_t)(((uint64_t)accepted * 1000ull) / elapsed);
                    s_fps_t0 = now_ms;
                    s_fps_sub0 = submitted;
                }
            }
        }
    }

    /* Preserve the independent initial IDR request path. */
    if (s_pl && s_prepare_requested && s_video_tries == 0 && s_idr_n < IDR_MAX) {
        if (!s_idr_t0) s_idr_t0 = now_ms;
        else if (now_ms - s_idr_t0 >= IDR_FIRST_MS &&
                 (!s_idr_last || now_ms - s_idr_last >= IDR_EVERY_MS)) {
            s_idr_last = now_ms;
            ++s_idr_n;
            request_idr = 1;
        }
    }
    if (nudge_obs_transport_is_enabled(&s_nudge_obs_transport)) {
        uint64_t age_ms = s_last_video_t && now_ms >= s_last_video_t
            ? now_ms - s_last_video_t : UINT64_MAX;
        int fresh = age_ms <= NUDGE_FRESH_MS;
        int64_t lead = (int64_t)esplus_stats.depth_ms +
            (fresh ? (int64_t)age_ms : 0);
        int64_t correction_us = __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED);
        int64_t cap_us = ((int64_t)s_lead0 - esplus_cfg.target_depth_ms) * 1000;
        obs_record.t_mono_ms = now_ms;
        obs_record.lead_ms = lead > INT32_MAX ? INT32_MAX :
            lead < INT32_MIN ? INT32_MIN : (int32_t)lead;
        obs_record.target_ms = esplus_cfg.target_depth_ms;
        obs_record.correction_us = correction_us;
        obs_record.player_gen = s_player_generation;
        obs_record.seek_seq = s_nudge_obs_seek_seq;
        if (play > 0 && fresh)
            obs_record.flags |= NUDGE_OBS_F_VALID;
        if (__atomic_load_n(&s_session_active, __ATOMIC_ACQUIRE) == 1 &&
            esplus_cfg.latency_mode == ESPLUS_LAT_NUDGE)
            obs_record.flags |= NUDGE_OBS_F_NUDGE_ACTIVE;
        if (s_base_n >= NUDGE_BASE_TICKS)
            obs_record.flags |= NUDGE_OBS_F_BASELINE_READY;
        if (__atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE))
            obs_record.flags |= NUDGE_OBS_F_SEEK_IN_FLIGHT;
        if (play > 0 && fresh && cap_us > 0 && correction_us >= cap_us)
            obs_record.flags |= NUDGE_OBS_F_SATURATED;
        obs_epoch = nudge_obs_transport_epoch(&s_nudge_obs_transport);
        publish_obs = obs_epoch != 0;
    }
    ++s_tick_seq;
    pthread_mutex_unlock(&s_lock);

    if (publish_obs)
        (void)nudge_obs_transport_publish(&s_nudge_obs_transport,
                                          &obs_record, obs_epoch);

    esplus_startup_sync_tick(now_ms);
    /* Drive startup synchronization from the sampler even if the host only
     * polls video-ready once; the host latch remains a separate consumer. */
    (void)esplus_video_ready();

    if (do_catchup_seek) {
        int audio_barrier = !catchup_audio_enabled || AudEsplus_BeginCatchupSeek();
        int video_barrier = 0;
        int accepted = 0;
        int seek_raw = INT_MIN;

        if (audio_barrier)
            video_barrier = VidEsplus_BeginSeek();
        if (audio_barrier && video_barrier && esplus_native_call_enter()) {
            accepted = wmp_esplus_adapter_seek(&s_adapter, catchup_pts_ms, &seek_raw);
            esplus_native_call_leave();
        }

        if (accepted) {
            __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
            if (catchup_audio_enabled) {
                pthread_mutex_lock(&s_lock);
                s_last_audio_pts_valid = 0;
                pthread_mutex_unlock(&s_lock);
            }
            VidEsplus_EndSeek(1);
            if (catchup_audio_enabled)
                AudEsplus_EndCatchupSeek(1);
            pthread_mutex_lock(&s_lock);
            s_nudge_obs_seek_seq = catchup_seq;
            s_seek_call_in_flight = 0;
            if (s_seek_callback_fired &&
                __atomic_load_n(&s_native_seek_seq, __ATOMIC_ACQUIRE) == catchup_seq) {
                s_seek_callback_fired = 0;
                s_active_seek_seq = 0;
                __atomic_store_n(&s_native_seek_seq, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&s_native_seek_in_flight, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_NONE, __ATOMIC_RELEASE);
                __atomic_store_n(&s_catchup_state, CATCHUP_COMPLETED, __ATOMIC_RELEASE);
                __atomic_store_n(&s_catchup_completion_handled, 0, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&s_lock);
            MLT("catch-up native seek accepted seq=%llu target_pts_ms=%llu; awaiting seek_done",
                (unsigned long long)catchup_seq,
                (unsigned long long)catchup_pts_ms);
        } else {
            if (video_barrier)
                VidEsplus_EndSeek(0);
            if (catchup_audio_enabled && audio_barrier)
                AudEsplus_EndCatchupSeek(0);
            pthread_mutex_lock(&s_lock);
            s_seek_call_in_flight = 0;
            s_seek_callback_fired = 0;
            s_active_seek_seq = 0;
            if (__atomic_load_n(&s_native_seek_seq, __ATOMIC_ACQUIRE) == catchup_seq) {
                __atomic_store_n(&s_native_seek_seq, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&s_native_seek_in_flight, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_NONE, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&s_catchup_state, CATCHUP_FAILED, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&s_lock);
            MLT("catch-up seek aborted/rejected seq=%llu raw=%d audio_barrier=%d video_barrier=%d",
                (unsigned long long)catchup_seq, seek_raw, audio_barrier, video_barrier);
        }
        if (accepted)
            LiRequestIdrFrame();
    }

    if (request_idr)
        LiRequestIdrFrame();
}

static void *sampler(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&s_smp_mu);
    while (!s_smp_stop) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        t.tv_sec += esplus_cfg.depth_poll_ms / 1000;
        t.tv_nsec += (long)(esplus_cfg.depth_poll_ms % 1000) * 1000000L;
        if (t.tv_nsec >= 1000000000L) {
            ++t.tv_sec;
            t.tv_nsec -= 1000000000L;
        }
        if (pthread_cond_timedwait(&s_smp_cv, &s_smp_mu, &t) == 0 || s_smp_stop)
            continue;
        pthread_mutex_unlock(&s_smp_mu);
        esplus_sample_tick(esplus_mono_ms());
        drain_audio_buffer_status_events();
        pthread_mutex_lock(&s_smp_mu);
    }
    pthread_mutex_unlock(&s_smp_mu);
    return NULL;
}

static void sampler_start(void)
{
    pthread_condattr_t attr;
    if (s_smp_run || esplus_cfg.depth_poll_ms < 50)
        return;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&s_smp_cv, &attr);
    pthread_condattr_destroy(&attr);
    s_smp_stop = 0;
    s_smp_run = pthread_create(&s_smp_th, NULL, sampler, NULL) == 0;
}

static void sampler_stop(void)
{
    if (!s_smp_run) return;
    pthread_mutex_lock(&s_smp_mu);
    s_smp_stop = 1;
    pthread_cond_signal(&s_smp_cv);
    pthread_mutex_unlock(&s_smp_mu);
    pthread_join(s_smp_th, NULL);
    pthread_cond_destroy(&s_smp_cv);
    s_smp_run = 0;
}

static void on_prepared(bool ok, void *context)
{
    int report_failure = 0;
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring prepare callback from retired ESPlus instance");
        return;
    }
    /* The format rejection already owns recovery. No follow-up callback is required. */
    if (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring prepare callback after OPUS format rejection");
        return;
    }
    MLT_DIAG("prepare_async_done callback ENTER ok=%d", ok ? 1 : 0);
    pthread_mutex_lock(&s_lock);
    s_prepare_ok = ok ? 1 : 0;
    __atomic_store_n(&s_prepared, 1, __ATOMIC_RELEASE);
    if (!ok) {
        s_prepare_failed = 1;
        if (!__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
            report_failure = !__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL);
        }
    }
    if (!ok || __atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE) ||
        (__atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) &&
         (!s_audio_enabled || __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE))))
        esplus_prepare_watchdog_disarm_locked();
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
    MLT_DIAG("prepare_async_done callback state recorded ok=%d", ok ? 1 : 0);
    if (ok && __atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("DisablePreroll prepare completed; enabling queued video feed without ready_to_prepare callbacks");
        VidEsplus_NotifyVideoReady();
    }

    mldiag_player("pdone", ok ? 1 : 0);
    if (!ok) {
            MLT("prepare_async_done=false; start() skipped");
        if (report_failure && !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE))
            LiReportVideoRendererError();
        MLT_DIAG("prepare_async_done callback EXIT ok=0");
        return;
    }
    MLT_DIAG("prepare_async_done callback EXIT ok=1");
}
static void on_ready(wmp_esplus_stream_e stream, void *context)
{
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE))
        return;
    MLT_DIAG("ready_to_prepare callback ENTER stream=%d", (int)stream);
    pthread_mutex_lock(&s_lock);
    if (!__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        if (stream == WMP_ESPLUS_STREAM_VIDEO)
            __atomic_store_n(&s_video_ready, 1, __ATOMIC_RELEASE);
        else if (stream == WMP_ESPLUS_STREAM_AUDIO)
            __atomic_store_n(&s_audio_ready, 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok &&
            __atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) &&
            (!s_audio_enabled || __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE)))
            esplus_prepare_watchdog_disarm_locked();
        pthread_cond_broadcast(&s_state_cv);
        esplus_audio_rebuild_maybe_resume_locked();
    }
    pthread_mutex_unlock(&s_lock);
    if (stream == WMP_ESPLUS_STREAM_VIDEO) VidEsplus_NotifyVideoReady();
    MLT_DIAG("ready_to_prepare callback state recorded stream=%d", (int)stream);
    MLT_DIAG("ready_to_prepare callback EXIT stream=%d", (int)stream);
}
static void on_eos(void *context)
{
    (void)context;
}

static void on_error(int error, void *context)
{
    const char *description;
    int report_failure = 0;
    int opus_fallback_error = 0;
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring error callback from retired ESPlus instance code=0x%08x", (unsigned)error);
        return;
    }

    {
        int native_reference = esplus_native_call_enter();
        description = native_reference
            ? wmp_esplus_adapter_get_error_string(&s_adapter, error) : NULL;
        if (native_reference)
            esplus_native_call_leave();
    }
    if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&esplus_stats.errors, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.last_error, (uint32_t)error, __ATOMIC_RELAXED);
    }

    /*
     * Tizen 5.0 accepts OPUS registration and fails later during preroll when
     * trackrenderer receives the first packet. 0xfe6c1008 is
     * EPPLAYER_ERROR_NOT_SUPPORTED_FORMAT. This rejection alone schedules a
     * full player rebuild; no follow-up callback from this instance is required.
     */
    if ((uint32_t)error == WMP_ESPLUS_ERROR_NOT_SUPPORTED_FORMAT &&
        __atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED) == 1u &&
        !__atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s_opus_fallback_error, 1, __ATOMIC_RELEASE);
        opus_fallback_error = 1;
        MLT("OPUS format rejected during preroll; scheduling immediate PCM player rebuild");
        /* Do not take s_lock from a native callback: it may be re-entered
         * synchronously by submit while that mutex is held. The worker uses a
         * timed condition wait as a lost-wakeup safeguard. */
        pthread_cond_broadcast(&s_state_cv);
    }

    /* ESPlusPlayer may invoke this on its own thread. Never tear down the
     * player from the callback: latch the error and ask Common C to terminate
     * through its normal asynchronous connectionTerminated path. */
    if (!opus_fallback_error && !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        report_failure = !__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL);
        if (pthread_mutex_trylock(&s_lock) == 0) {
            if (!__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE))
                s_prepare_failed = 1;
            pthread_cond_broadcast(&s_state_cv);
            pthread_mutex_unlock(&s_lock);
        }
        else {
            /* submit may hold s_lock while the native API calls back inline.
             * The atomic error flag is checked immediately after that call. */
            pthread_cond_broadcast(&s_state_cv);
        }
    }

    (void)description; /* MLT may compile to a no-op in native unit tests. */
    MLT("ESPlus player error code=0x%08x (%d): %s",
        (unsigned)error, error, description ? description : "unavailable");
    if (report_failure && !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE))
        LiReportVideoRendererError();
}
static void esplus_audio_buffer_trace_push(
    unsigned player_generation, wmp_esplus_stream_e stream,
    wmp_esplus_buffer_status_e status, uint64_t mono_timestamp_ms)
{
    uint32_t pos = __atomic_load_n(&s_audio_buffer_trace_write_pos, __ATOMIC_RELAXED);

    for (;;) {
        uint32_t read_pos = __atomic_load_n(&s_audio_buffer_trace_read_pos, __ATOMIC_ACQUIRE);
        uint32_t next;

        /*
         * Use 32-bit atomics here: they are native-width on the 32-bit
         * Tizen ARM targets, unlike potentially lock-backed 64-bit atomics.
         * A stale producer snapshot behind read_pos is rebased; modular
         * subtraction still handles the normal uint32_t counter wrap.
         */
        if ((uint32_t)(pos - read_pos) > UINT32_MAX / 2u)
            pos = read_pos;

        if (pos - read_pos >= ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY) {
            __atomic_fetch_add(&s_audio_buffer_trace_dropped, 1, __ATOMIC_RELAXED);
            return;
        }

        next = pos + 1;
        if (__atomic_compare_exchange_n(&s_audio_buffer_trace_write_pos, &pos, next,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            break;
    }

    {
        esplus_audio_buffer_trace_slot_t *slot =
            &s_audio_buffer_trace_slots[pos % ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY];

        slot->player_generation = player_generation;
        slot->stream = (int)stream;
        slot->status = (int)status;
        slot->mono_timestamp_ms = mono_timestamp_ms;

        /* Publish only after every scalar field is complete. */
        __atomic_store_n(&slot->sequence, pos + 1, __ATOMIC_RELEASE);
    }
}

size_t esplus_audio_buffer_status_drain(
    esplus_audio_buffer_status_event_t *events, size_t capacity)
{
    size_t count = 0;

    if (!events || capacity == 0)
        return 0;

    while (count < capacity) {
        uint32_t pos = __atomic_load_n(&s_audio_buffer_trace_read_pos, __ATOMIC_RELAXED);
        uint32_t write_pos = __atomic_load_n(&s_audio_buffer_trace_write_pos, __ATOMIC_ACQUIRE);
        uint32_t available = write_pos - pos;
        esplus_audio_buffer_trace_slot_t *slot;
        uint32_t published;

        /* Modular distance also handles write_pos wrapping past UINT32_MAX. */
        if (available == 0 || available > UINT32_MAX / 2u)
            break;

        slot = &s_audio_buffer_trace_slots[pos % ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY];
        published = __atomic_load_n(&slot->sequence, __ATOMIC_ACQUIRE);
        if (published != pos + 1)
            break; /* A producer reserved this ticket but has not published it. */

        events[count].player_generation = slot->player_generation;
        events[count].stream = slot->stream;
        events[count].status = slot->status;
        events[count].mono_timestamp_ms = slot->mono_timestamp_ms;
        ++count;

        /* Release this slot for reuse only after the record has been copied. */
        __atomic_store_n(&s_audio_buffer_trace_read_pos, pos + 1, __ATOMIC_RELEASE);
    }

    return count;
}

uint64_t esplus_audio_buffer_status_dropped(void)
{
    return (uint64_t)__atomic_load_n(&s_audio_buffer_trace_dropped, __ATOMIC_ACQUIRE);
}

/* Single consumer: sampler thread while active, then close thread after join. */
static void drain_audio_buffer_status_events(void)
{
    esplus_audio_buffer_status_event_t events[ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY];
    size_t count, i;
    uint64_t dropped;

    count = esplus_audio_buffer_status_drain(
        events, ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY);
    for (i = 0; i < count; ++i) {
        MLT_DIAG("audio buffer_status generation=%u stream=%d status=%d mono_ms=%llu",
            events[i].player_generation, events[i].stream, events[i].status,
            (unsigned long long)events[i].mono_timestamp_ms);
    }

    dropped = esplus_audio_buffer_status_dropped();
    if (dropped != s_audio_buffer_trace_dropped_reported) {
        MLT("audio buffer_status trace dropped_total=%llu dropped_delta=%llu",
            (unsigned long long)dropped,
            (unsigned long long)(dropped - s_audio_buffer_trace_dropped_reported));
        s_audio_buffer_trace_dropped_reported = dropped;
    }
}

static void on_buffer(wmp_esplus_stream_e stream, wmp_esplus_buffer_status_e status, void *context)
{
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE))
        return;
    if (stream == WMP_ESPLUS_STREAM_AUDIO) {
        /*
         * Native callbacks may be reentrant while esplus_submit_internal()
         * holds s_lock. This path is deliberately lock-free and does not
         * touch video counters or associate queue events with packet IDs.
         */
        esplus_audio_buffer_trace_push(
            context ? (unsigned)(uintptr_t)context
                    : __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE),
            stream, status, esplus_mono_ms());
        return;
    }

    /*
     * The overlay reports video queue events. Samsung defines UNDERRUN as
     * the ES packet queue becoming empty; it is not a dropped frame or proof
     * of a visible playback stall. Keep the existing video counters isolated.
     */
    if (stream != WMP_ESPLUS_STREAM_VIDEO)
        return;
    {
        int n = __atomic_fetch_add(&s_diag_buffer_callbacks, 1, __ATOMIC_RELAXED);
        if (n < 8)
            MLT_DIAG("video buffer_status callback #%d status=%d", n + 1, (int)status);
    }
    if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
        if (status == WMP_ESPLUS_BUFFER_STATUS_UNDERRUN)
            __atomic_fetch_add(&esplus_stats.underruns, 1, __ATOMIC_RELAXED);
        else if (status == WMP_ESPLUS_BUFFER_STATUS_OVERRUN)
            __atomic_fetch_add(&esplus_stats.overruns, 1, __ATOMIC_RELAXED);
    }
}


static void on_seek_done(void *context)
{
    uint64_t seek_seq;

    if (context && (unsigned)(uintptr_t)context !=
        __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring seek_done callback from retired ESPlus instance");
        return;
    }
    /* Hard isolation, including callbacks arriving after a mode transition. */
    if (!__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring seek_done callback outside Legacy mode");
        return;
    }

    pthread_mutex_lock(&s_lock);
    seek_seq = __atomic_load_n(&s_native_seek_seq, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE) ||
        seek_seq == 0) {
        MLT_DIAG("ignoring unowned seek_done callback generation=%u",
            (unsigned)(uintptr_t)context);
        pthread_mutex_unlock(&s_lock);
        return;
    }

    if (__atomic_load_n(&s_native_seek_owner, __ATOMIC_ACQUIRE) ==
        NATIVE_SEEK_OWNER_STARTUP) {
        if (__atomic_load_n(&s_startup_seek_call_in_flight, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_startup_seek_callback_fired, 1, __ATOMIC_RELEASE);
            MLT_DIAG("startup seek_done callback arrived synchronously seq=%llu",
                (unsigned long long)seek_seq);
        } else {
            __atomic_store_n(&s_startup_seek_done, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s_startup_seek_required, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_seq, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_in_flight, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_NONE, __ATOMIC_RELEASE);
            s_startup_seek_deadline_ms = 0;
            MLT("startup seek completed seq=%llu; awaiting transport resynchronization",
                (unsigned long long)seek_seq);
        }
    } else if (__atomic_load_n(&s_native_seek_owner, __ATOMIC_ACQUIRE) ==
               NATIVE_SEEK_OWNER_CATCHUP) {
        if (s_seek_call_in_flight) {
            s_seek_callback_fired = 1;
            MLT_DIAG("catch-up seek_done callback arrived synchronously seq=%llu",
                (unsigned long long)seek_seq);
        } else {
            __atomic_store_n(&s_native_seek_seq, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_native_seek_in_flight, 0, __ATOMIC_RELEASE);
            s_active_seek_seq = 0;
            if (__atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE) == CATCHUP_PENDING) {
                __atomic_store_n(&s_catchup_state, CATCHUP_COMPLETED, __ATOMIC_RELEASE);
                __atomic_store_n(&s_catchup_completion_handled, 0, __ATOMIC_RELEASE);
                MLT("catch-up seek completed seq=%llu", (unsigned long long)seek_seq);
            } else {
                MLT_DIAG("late catch-up callback seq=%llu after state=%d; native correlation released",
                    (unsigned long long)seek_seq,
                    __atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE));
            }
        }
    } else {
        MLT_DIAG("ignoring seek_done callback with unknown owner=%d seq=%llu",
            __atomic_load_n(&s_native_seek_owner, __ATOMIC_ACQUIRE),
            (unsigned long long)seek_seq);
    }
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
}

static void on_conflict(void *context)
{
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE))
        return;
    /* Record the native condition; Common C remains responsible for session state. */
    if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
        __atomic_store_n(&esplus_stats.recovery_state, 2, __ATOMIC_RELAXED);
    MLT("ESPlus resource conflict");
}

int esplus_detect_abi_family(void)
{
    wmp_esplus_api_t probe_api;
    char report[2048];
    wmp_esplus_probe_result_e result;
    wmp_esplus_family_e family;

    memset(&probe_api, 0, sizeof(probe_api));
    memset(report, 0, sizeof(report));
    result = wmp_esplus_probe(&probe_api, report, sizeof(report));
    family = result == WMP_ESPLUS_PROBE_OK
        ? probe_api.selected_family : WMP_ESPLUS_FAMILY_NONE;
    MLT("ESPlus ABI preflight=%s family=%s: %s",
        wmp_esplus_probe_result_name(result),
        wmp_esplus_family_name(family), report);
    wmp_esplus_close(&probe_api);
    return (int)family;
}

int esplus_create_open(void)
{
    char report[2048];
    wmp_esplus_probe_result_e probe;
    wmp_esplus_call_result_t opened;
    wmp_esplus_callbacks_t callbacks;

    pthread_mutex_lock(&s_lock);
    if (opus_recovery_worker_start() != 0 || prepare_watchdog_worker_start() != 0) {
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    if (s_prepare_terminal || __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    if (s_pl) {
        pthread_mutex_unlock(&s_lock);
        return 1;
    }

    memset(&s_api, 0, sizeof(s_api));
    memset(&s_adapter, 0, sizeof(s_adapter));
    memset(report, 0, sizeof(report));
    probe = wmp_esplus_probe(&s_api, report, sizeof(report));
    MLT("ESPlus probe=%s family=%s: %s",
        wmp_esplus_probe_result_name(probe),
        wmp_esplus_family_name(s_api.selected_family), report);
    if (probe != WMP_ESPLUS_PROBE_OK) {
        wmp_esplus_close(&s_api);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    load_cfg();
    memset(&esplus_stats, 0, sizeof(esplus_stats));
    /* Playback-clock metrics remain unavailable until the optional native query succeeds. */
    esplus_stats.depth_ms = INT32_MIN;
    esplus_stats.audio_depth_ms = INT32_MIN;
    esplus_stats.audio_depth_aligned_ms = INT32_MIN;
    esplus_stats.playing_ms = UINT32_MAX;
    __atomic_store_n(&s_prepared, 0, __ATOMIC_RELEASE);
    s_prepare_ok = 0;
    __atomic_store_n(&s_video_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_ready, !s_audio_enabled, __ATOMIC_RELEASE);
    __atomic_store_n(&s_disable_preroll, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_game_mode_active, 0, __ATOMIC_RELEASE);
    s_prepare_failed = s_start_failed = 0;
    s_prepare_requested = 0;
    __atomic_store_n(&s_prepare_started, 0, __ATOMIC_RELEASE);
    s_prepare_call_inflight = 0;
    s_prepare_close_waiting = 0;
    s_video_preroll_ready = 0;
    s_audio_registration_done = 0;
    esplus_prepare_watchdog_disarm_locked();
    __atomic_store_n(&s_audio_preroll_first_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_preroll_packets, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_preroll_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_before_prepare, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_before_ready, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_preroll_codec, 0, __ATOMIC_RELAXED);
    s_audio_preroll_timed_out = 0;
    __atomic_store_n(&s_opus_fallback_error, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_opus_fallback_ready, 0, __ATOMIC_RELEASE);
    s_opus_fallback_attempted = 0;
    __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
    s_start_tried = 0;
    __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_start_completed_ms, 0, __ATOMIC_RELEASE);

    __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_CLOSED, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_sync_recovered, 0, __ATOMIC_RELEASE);
    s_startup_sync_recovery_hits = 0;
    __atomic_store_n(&s_session_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_expected_gen, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_idr_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_clock_sample_valid, 0, __ATOMIC_RELEASE);
    s_startup_clock_sample_ms = 0;
    __atomic_store_n(&s_startup_seek_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_seek_required, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_seek_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_retry_requested, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_seek_call_in_flight, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_seek_callback_fired, 0, __ATOMIC_RELEASE);
    s_startup_sync_deadline_ms = s_startup_seek_deadline_ms = 0;
    s_startup_seek_attempts = 0;
    __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&s_native_seek_in_flight, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_native_seek_seq, 0, __ATOMIC_RELEASE);
    s_seek_seq = s_active_seek_seq = 0;
    s_seek_call_in_flight = s_seek_callback_fired = 0;
    __atomic_store_n(&s_catchup_state, CATCHUP_IDLE, __ATOMIC_RELEASE);
    __atomic_store_n(&s_catchup_completion_handled, 0, __ATOMIC_RELEASE);
    s_catchup_started_ms = 0;
    s_catchup_hits = 0;
    __atomic_store_n(&s_corr_us, 0, __ATOMIC_RELAXED);
    s_tick_prev_ms = 0;
    s_base_n = 0;
    s_base_min = 0;
    s_lead0 = 0;

    s_pl = wmp_esplus_adapter_create(&s_api);
    if (!s_pl) {
        wmp_esplus_close(&s_api);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.error = on_error;
    callbacks.buffer_status = on_buffer;
    callbacks.resource_conflicted = on_conflict;
    callbacks.eos = on_eos;
    callbacks.seek_done = on_seek_done;
    callbacks.ready_to_prepare = on_ready;
    callbacks.prepare_async_done = on_prepared;
    __atomic_add_fetch(&s_player_generation, 1, __ATOMIC_ACQ_REL);
    if (wmp_esplus_adapter_bind(&s_adapter, &s_api, s_pl, &callbacks,
                                (void *)(uintptr_t)s_player_generation) != 0) {
        MLT("ESPlus callback registration failed");
        (void)wmp_esplus_adapter_close(&s_adapter);
        if (s_api.destroy)
            (void)wmp_esplus_adapter_destroy(&s_adapter);
        wmp_esplus_adapter_unbind(&s_adapter);
        s_pl = NULL;
        wmp_esplus_close(&s_api);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    opened = wmp_esplus_adapter_open(&s_adapter);
    mldiag_player("open", opened.raw_status);
    if (opened.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("ESPlus open failed status=%d raw=%d", (int)opened.status, opened.raw_status);
        (void)wmp_esplus_adapter_close(&s_adapter);
        if (s_api.destroy)
            (void)wmp_esplus_adapter_destroy(&s_adapter);
        wmp_esplus_adapter_unbind(&s_adapter);
        s_pl = NULL;
        wmp_esplus_close(&s_api);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }


    {
        int selected_mode = 0;
        int raw_status = INT_MIN;
        int legacy_mode = __atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE);
        wmp_esplus_call_result_t low_latency =
            esplus_apply_player_options(legacy_mode, &selected_mode, &raw_status);
        char selected_flags[192];
        esplus_format_low_latency_flags(selected_mode, selected_flags, sizeof(selected_flags));
        MLT_DIAG("ESPlus player options apply phase=post_open_pre_prepare abi=%s legacy=%d selected_flags=[%s] call_status=%d raw=%d expected_player_state=Idle_or_StreamReady observed_player_state=not_exposed",
                 wmp_esplus_family_name(s_api.selected_family), legacy_mode,
                 selected_flags, (int)low_latency.status, raw_status);
        __atomic_store_n(&s_game_mode_active,
            low_latency.status == WMP_ESPLUS_CALL_SUCCESS &&
            (selected_mode & ESPLUS_LOW_LATENCY_GAME_MODE) != 0, __ATOMIC_RELEASE);
        if (!legacy_mode && low_latency.status == WMP_ESPLUS_CALL_SUCCESS &&
            (selected_mode & ESPLUS_LOW_LATENCY_DISABLE_PREROLL) != 0) {
            __atomic_store_n(&s_disable_preroll, 1, __ATOMIC_RELEASE);
            MLT_DIAG("ESPlus startup policy=disable_preroll accepted flag=ESPLUS_LOW_LATENCY_DISABLE_PREROLL");
        } else {
            __atomic_store_n(&s_disable_preroll, 0, __ATOMIC_RELEASE);
            if (low_latency.status != WMP_ESPLUS_CALL_SUCCESS)
                MLT_DIAG("ESPlus low-latency attempts exhausted abi=%s call_status=%d raw=%d",
                         wmp_esplus_family_name(s_api.selected_family),
                         (int)low_latency.status, raw_status);
        }
    }
    esplus_native_calls_enable();
    pthread_mutex_unlock(&s_lock);
    return 1;
}

static int result_to_int(wmp_esplus_call_result_t result)
{
    if (result.status == WMP_ESPLUS_CALL_SUCCESS) return 0;
    /* ADD's native false result is zero; never let it look like success to callers. */
    return result.raw_status == INT_MIN || result.raw_status == 0
        ? -1 : result.raw_status;
}

int esplus_set_video_info(const wmp_esplus_video_info_t *info)
{
    wmp_esplus_call_result_t result;
    if (!esplus_native_call_enter()) return -1;
    result = wmp_esplus_adapter_set_video_info(&s_adapter, info);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("video stream registration failed status=%d raw=%d", (int)result.status, result.raw_status);
        esplus_native_call_leave();
        return result_to_int(result);
    }

    if (info) {
        uint32_t registered_format = 0;
        switch (info->mime_type) {
        case WMP_ESPLUS_VIDEO_MIME_H264: registered_format = VIDEO_FORMAT_MASK_H264; break;
        case WMP_ESPLUS_VIDEO_MIME_HEVC: registered_format = VIDEO_FORMAT_MASK_H265; break;
        case WMP_ESPLUS_VIDEO_MIME_AV1: registered_format = VIDEO_FORMAT_MASK_AV1; break;
        default: registered_format = 0; break;
        }
        __atomic_store_n(&esplus_stats.video_format, registered_format, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.video_width, info->width, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.video_height, info->height, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.video_fps,
            info->frame_rate ? info->frame_rate : (info->frame_rate_den ? info->frame_rate_num / info->frame_rate_den : info->frame_rate_num), __ATOMIC_RELAXED);
        void *codec_copy = NULL;
        if (info->codec_data && info->codec_data_size) {
            codec_copy = malloc(info->codec_data_size);
            if (!codec_copy) {
                pthread_mutex_lock(&s_lock);
                s_cached_video_info_valid = 0;
                pthread_mutex_unlock(&s_lock);
                MLT("cannot cache video codec data for player recovery");
                esplus_native_call_leave();
                return -1;
            }
            memcpy(codec_copy, info->codec_data, info->codec_data_size);
        }

        pthread_mutex_lock(&s_lock);
        free(s_cached_video_codec_data);
        s_cached_video_codec_data = codec_copy;
        s_cached_video_info = *info;
        s_cached_video_info.codec_data = s_cached_video_codec_data;
        s_cached_video_info_valid = 1;
        pthread_mutex_unlock(&s_lock);
    }
    esplus_native_call_leave();
    return 0;
}

int esplus_set_audio_info(const wmp_esplus_audio_info_t *info)
{
    wmp_esplus_call_result_t result;
    if (!esplus_native_call_enter()) return -1;
    uint32_t registered_codec = 0;
    if (info && info->mime_type == WMP_ESPLUS_AUDIO_MIME_OPUS) {
        pthread_mutex_lock(&s_lock);
        s_cached_opus_pcm_info = *info;
        s_cached_opus_pcm_info.mime_type = WMP_ESPLUS_AUDIO_MIME_PCM_S16LE;
        s_cached_opus_pcm_info.sample_rate = 48000;
        s_cached_opus_pcm_info.codec_data = NULL;
        s_cached_opus_pcm_info.codec_data_size = 0;
        s_cached_opus_pcm_info_valid = 1;
        pthread_mutex_unlock(&s_lock);
    }
    result = wmp_esplus_adapter_set_audio_info(&s_adapter, info);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("audio stream registration failed status=%d raw=%d", (int)result.status, result.raw_status);
        esplus_native_call_leave();
        return result_to_int(result);
    }

    /* The overlay reports only the format accepted by the active player.
     * This function is also used by the OPUS-to-PCM recovery registration. */
    if (info) {
        switch (info->mime_type) {
        case WMP_ESPLUS_AUDIO_MIME_OPUS: registered_codec = 1; break;
        case WMP_ESPLUS_AUDIO_MIME_AC3: registered_codec = 2; break;
        case WMP_ESPLUS_AUDIO_MIME_EAC3: registered_codec = 3; break;
        case WMP_ESPLUS_AUDIO_MIME_PCM_S16LE: registered_codec = 4; break;
        default: registered_codec = 0; break;
        }
        __atomic_store_n(&esplus_stats.audio_codec, registered_codec, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_channels, info->channels, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_sample_rate, info->sample_rate, __ATOMIC_RELAXED);
    }
    esplus_native_call_leave();
    return result_to_int(result);
}


/* Always-on diagnostics: preserve the last completed stage if Ecore blocks. */
#define WINDOW_DIAG(stage) do { \
    struct timespec _window_diag_ts; \
    clock_gettime(CLOCK_MONOTONIC, &_window_diag_ts); \
    MLT("window_diag stage=%s mono_ms=%llu tid=%lu", (stage), \
        (unsigned long long)((uint64_t)_window_diag_ts.tv_sec * 1000ull + \
                             (uint64_t)_window_diag_ts.tv_nsec / 1000000ull), \
        (unsigned long)pthread_self()); \
} while (0)

static int s_window_reveal_requested;

static void *window_reveal_main(void *arg)
{
    (void)arg;
    if (s_win && p_ecore_wl2_window_alpha_set) {
        /* Keep the native surface active during ESPlus startup; only move it
         * behind the HTML UI once the first video packet has been accepted. */
        if (p_ecore_wl2_window_lower)
            ecore_wl2_window_lower(s_win);
        ecore_wl2_window_alpha_set(s_win, 1);
        if (s_disp) ecore_wl2_display_flush(s_disp);
        MLT("Wayland video window lowered and revealed (alpha=1)");
    }
    return NULL;
}

void esplus_reveal_window(void)
{
    if (!esplus_native_call_enter()) return;
    if (!s_win || !p_ecore_wl2_window_alpha_set) {
        esplus_native_call_leave();
        return;
    }
    if (__atomic_exchange_n(&s_window_reveal_requested, 1, __ATOMIC_ACQ_REL)) {
        esplus_native_call_leave();
        return;
    }
    if (ecore_main_loop_thread_safe_call_sync)
        ecore_main_loop_thread_safe_call_sync(window_reveal_main, NULL);
    else
        __atomic_store_n(&s_window_reveal_requested, 0, __ATOMIC_RELEASE);
    esplus_native_call_leave();
}

struct win_req { int w, h, rc; };

static void *win_create_main(void *arg)
{
    struct win_req *r = arg;
    int sw = 0, sh = 0;
    wmp_esplus_call_result_t display_result, mode_result;
    int n;

    WINDOW_DIAG("callback_enter");
    WINDOW_DIAG("before_ecore_wl2_init");
    n = ecore_wl2_init();
    MLT("window_diag stage=after_ecore_wl2_init rc=%d", n);
    if (n <= 0) {
        MLT("window setup failed: ecore_wl2_init returned %d", n);
        r->rc = -1;
        return NULL;
    }
    s_ecore = 1;

    WINDOW_DIAG("before_display_connect");
    s_disp = ecore_wl2_display_connect(NULL);
    MLT("window_diag stage=after_display_connect display=%p", s_disp);
    if (!s_disp) {
        MLT("window setup failed: Wayland display connection unavailable");
        r->rc = -1;
        return NULL;
    }

    if (ecore_wl2_display_screen_size_get) {
        if (ecore_wl2_display_sync) {
            WINDOW_DIAG("before_initial_display_sync");
            ecore_wl2_display_sync(s_disp);
            WINDOW_DIAG("after_initial_display_sync");
        }
        WINDOW_DIAG("before_screen_size_get");
        ecore_wl2_display_screen_size_get(s_disp, &sw, &sh);
        MLT("window_diag stage=after_screen_size_get size=%dx%d", sw, sh);
    }
    if (sw <= 0 || sh <= 0) {
        sw = 1920;
        sh = 1080;
    }

    WINDOW_DIAG("before_window_new");
    s_win = ecore_wl2_window_new(s_disp, NULL, 0, 0, sw, sh);
    MLT("window_diag stage=after_window_new window=%p", s_win);
    if (!s_win) {
        MLT("window setup failed: ecore_wl2_window_new returned NULL");
        r->rc = -1;
        return NULL;
    }

    __atomic_store_n(&s_window_reveal_requested, 0, __ATOMIC_RELEASE);
    WINDOW_DIAG("before_window_alpha_set");
    ecore_wl2_window_alpha_set(s_win, 0);
    WINDOW_DIAG("after_window_alpha_set");
    WINDOW_DIAG("before_window_show");
    ecore_wl2_window_show(s_win);
    WINDOW_DIAG("after_window_show");
    if (p_ecore_wl2_window_activate) {
        WINDOW_DIAG("before_window_activate");
        p_ecore_wl2_window_activate(s_win);
        WINDOW_DIAG("after_window_activate");
    }
    WINDOW_DIAG("before_display_flush");
    ecore_wl2_display_flush(s_disp);
    WINDOW_DIAG("after_display_flush");
    if (ecore_wl2_display_sync) {
        WINDOW_DIAG("before_final_display_sync");
        ecore_wl2_display_sync(s_disp);
        WINDOW_DIAG("after_final_display_sync");
    }

    WINDOW_DIAG("before_set_ecore_display");
    display_result = wmp_esplus_adapter_set_ecore_display(
        &s_adapter, 1 /* OVERLAY */, s_win, 0, 0, sw, sh);
    MLT("window_diag stage=after_set_ecore_display status=%d raw=%d",
        (int)display_result.status, display_result.raw_status);
    if (display_result.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("window setup failed: set_ecore_display status=%d raw=%d",
            (int)display_result.status, display_result.raw_status);
        r->rc = -2;
        return NULL;
    }

    WINDOW_DIAG("before_set_display_mode");
    mode_result = wmp_esplus_adapter_set_display_mode(&s_adapter, 0 /* LETTER_BOX */);
    MLT("window_diag stage=after_set_display_mode status=%d raw=%d",
        (int)mode_result.status, mode_result.raw_status);
    if (mode_result.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("window setup warning: optional set_display_mode status=%d raw=%d",
            (int)mode_result.status, mode_result.raw_status);
    }

    r->rc = 0;
    WINDOW_DIAG("callback_exit_success");
    return NULL;
}

static void *win_destroy_main(void *arg)
{
    (void)arg;
    WINDOW_DIAG("destroy_callback_enter");
    if (s_win) {
        WINDOW_DIAG("before_window_free");
        ecore_wl2_window_free(s_win);
        s_win = NULL;
        WINDOW_DIAG("after_window_free");
    }
    if (s_disp) {
        WINDOW_DIAG("before_display_disconnect");
        ecore_wl2_display_disconnect(s_disp);
        s_disp = NULL;
        WINDOW_DIAG("after_display_disconnect");
    }
    if (s_ecore) {
        WINDOW_DIAG("before_ecore_wl2_shutdown");
        ecore_wl2_shutdown();
        s_ecore = 0;
        WINDOW_DIAG("after_ecore_wl2_shutdown");
    }
    WINDOW_DIAG("destroy_callback_exit");
    return NULL;
}

static int esplus_set_window_internal(int width, int height)
{
    struct win_req req;
    int n;

    if (!s_pl || width <= 0 || height <= 0) {
        MLT("esplus_set_window rejected invalid state pl=%p size=%dx%d",
            s_pl, width, height);
        return -1;
    }
    WINDOW_DIAG("set_window_enter");
    MLT("window_diag requested_size=%dx%d player=%p", width, height, s_pl);
    WINDOW_DIAG("before_ecore_runtime_load");
    if (!ecore_runtime_load()) {
        WINDOW_DIAG("ecore_runtime_load_failed");
        return -1;
    }
    MLT("window_diag stage=after_ecore_runtime_load sync_fn=%p", p_ecore_main_loop_thread_safe_call_sync);

    WINDOW_DIAG("before_ecore_init");
    n = ecore_init();
    MLT("window_diag stage=after_ecore_init rc=%d", n);
    if (n <= 0) {
        MLT("window setup failed: ecore_init returned %d", n);
        ecore_runtime_unload();
        return -1;
    }

    req.w = width;
    req.h = height;
    req.rc = -1;
    WINDOW_DIAG("before_thread_safe_call_sync_create");
    ecore_main_loop_thread_safe_call_sync(win_create_main, &req);
    MLT("window_diag stage=after_thread_safe_call_sync_create callback_rc=%d", req.rc);

    if (req.rc != 0) {
        ecore_main_loop_thread_safe_call_sync(win_destroy_main, NULL);
        ecore_shutdown();
        ecore_runtime_unload();
        MLT("esplus_set_window failed (%s)",
            req.rc == -2 ? "set_ecore_display" : "Wayland window setup");
        return -1;
    }
    WINDOW_DIAG("set_window_success_before_cache");
    pthread_mutex_lock(&s_lock);
    s_cached_window_width = width;
    s_cached_window_height = height;
    pthread_mutex_unlock(&s_lock);
    WINDOW_DIAG("set_window_return_success");
    return 0;
}

static int esplus_start_prepare_if_ready(void)
{
    wmp_esplus_call_result_t result;
    int requested, audio_enabled, audio_registered, started, failed, have_player;
    int preroll_ready, disable_preroll;
    pthread_mutex_lock(&s_lock);
    requested = s_prepare_requested;
    audio_enabled = s_audio_enabled;
    audio_registered = s_audio_registration_done;
    started = __atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE);
    failed = s_prepare_failed;
    have_player = s_pl != NULL;
    preroll_ready = s_video_preroll_ready;
    disable_preroll = __atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE);
    if (!requested || (!preroll_ready && !disable_preroll) ||
        (audio_enabled && !audio_registered) ||
        started || failed || !have_player || s_prepare_terminal ||
        __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s_lock);
        /*
         * This readiness check is called from recurring video/audio paths.
         * Logging every ineligible call floods the diagnostic log (especially
         * once prepare_async has already started). State transitions and the
         * actual prepare/preroll decisions are logged at their call sites.
         */
        return 0;
    }
    if (audio_enabled && !disable_preroll &&
        !__atomic_load_n(&s_audio_preroll_packets, __ATOMIC_ACQUIRE) &&
        !s_audio_preroll_timed_out) {
        esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL,
                                           ESPLUS_AUDIO_PREROLL_TIMEOUT_MS);
        pthread_mutex_unlock(&s_lock);
        MLT_DIAG("prepare_async WAITING_AUDIO_PREROLL timeout_ms=%u", ESPLUS_AUDIO_PREROLL_TIMEOUT_MS);
        return 0;
    }
    if (s_prepare_watchdog_stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL)
        esplus_prepare_watchdog_disarm_locked();
    if (!esplus_native_call_enter()) {
        pthread_mutex_unlock(&s_lock);
        return -1;
    }
    __atomic_store_n(&s_prepare_started, 1, __ATOMIC_RELEASE); /* exactly once, before dropping the lock */
    s_prepare_call_inflight = 1;
    esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_PREPARE, ESPLUS_PREPARE_TIMEOUT_MS);
    pthread_mutex_unlock(&s_lock);
    MLT("audio preroll telemetry first_ns=%llu packets=%llu bytes=%llu before_prepare=%llu before_ready_to_prepare_audio=%llu codec=%u audio_enabled=%d audio_registered=%d audio_ready=%d video_preroll_ready=%d prepare_started=1",
        (unsigned long long)__atomic_load_n(&s_audio_preroll_first_ns, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_preroll_packets, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_preroll_bytes, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_before_prepare, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_before_ready, __ATOMIC_RELAXED),
        __atomic_load_n(&s_audio_preroll_codec, __ATOMIC_RELAXED),
        audio_enabled, audio_registered,
        __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE), preroll_ready);

    MLT_DIAG("prepare_async CALL about_to_enter");
    result = wmp_esplus_adapter_prepare_async(&s_adapter);
    MLT_DIAG("prepare_async RETURN status=%d raw=%d", (int)result.status, result.raw_status);
    MLT("prepare_async -> status=%d raw=%d", (int)result.status, result.raw_status);
    mldiag_player("prep", result.raw_status);
    if (result.status == WMP_ESPLUS_CALL_SUCCESS)
        sampler_start();
    esplus_native_call_leave();

    pthread_mutex_lock(&s_lock);
    s_prepare_call_inflight = 0;
    {
        int closing = __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) || s_prepare_terminal;
        if (result.status != WMP_ESPLUS_CALL_SUCCESS && !closing) {
            s_prepare_failed = 1;
            esplus_prepare_watchdog_disarm_locked();
        }
        pthread_cond_broadcast(&s_state_cv);
        pthread_mutex_unlock(&s_lock);
        if (closing) return 0;
    }
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        if (!__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL))
            LiReportVideoRendererError();
        return result_to_int(result);
    }
    return 0;
}

void esplus_set_audio_enabled(int enabled)
{
    pthread_mutex_lock(&s_lock);
    s_audio_enabled = enabled != 0;
    __atomic_store_n(&s_audio_ready, !s_audio_enabled, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
}

void esplus_audio_registration_complete(int success)
{
    pthread_mutex_lock(&s_lock);
    s_audio_registration_done = success != 0;
    if (!success) {
        s_prepare_failed = 1;
        pthread_cond_broadcast(&s_state_cv);
    }
    pthread_mutex_unlock(&s_lock);
    MLT_DIAG("audio_registration_complete success=%d audio_enabled=%d preroll_packets=%llu preroll_bytes=%llu first_packet_ns=%llu mono_ns=%llu",
             success != 0, __atomic_load_n(&s_audio_enabled, __ATOMIC_ACQUIRE),
             (unsigned long long)__atomic_load_n(&s_audio_preroll_packets, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&s_audio_preroll_bytes, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&s_audio_preroll_first_ns, __ATOMIC_RELAXED),
             (unsigned long long)esplus_mono_ns());
    if (!success) MLT("audio stream registration failed");
    if (!success) {
        pthread_mutex_lock(&s_lock);
        esplus_prepare_watchdog_disarm_locked();
        pthread_mutex_unlock(&s_lock);
    }
    if (success) (void)esplus_start_prepare_if_ready();
}

int esplus_prepare(void)
{
    int already_requested;

    pthread_mutex_lock(&s_lock);
    if (!s_pl || __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) ||
        s_prepare_terminal) {
        pthread_mutex_unlock(&s_lock);
        return -1;
    }
    already_requested = s_prepare_requested;
    if (!already_requested) {
        __atomic_store_n(&s_prepared, 0, __ATOMIC_RELEASE);
        s_prepare_ok = 0;
        __atomic_store_n(&s_video_ready, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_audio_ready, !s_audio_enabled, __ATOMIC_RELEASE);
        s_prepare_failed = 0;
        s_start_failed = 0;
        s_start_tried = 0;
        s_start_submit_inflight = 0;
        s_first_video_submit_logged = 0;
        s_first_audio_submit_logged = 0;
        s_first_video_prestart_logged = 0;
        s_first_audio_prestart_logged = 0;
        s_prepare_requested = 1;
        __atomic_store_n(&s_prepare_started, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_started, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_video_start_completed_ms, 0, __ATOMIC_RELEASE);
        if (!s_video_preroll_ready &&
            !__atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE))
            esplus_prepare_watchdog_arm_locked(
                ESPLUS_WATCHDOG_STAGE_PREROLL, ESPLUS_PREROLL_TIMEOUT_MS);
        else if (s_audio_enabled && !s_audio_registration_done)
            esplus_prepare_watchdog_arm_locked(
                ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION,
                ESPLUS_AUDIO_REGISTRATION_TIMEOUT_MS);
        s_idr_t0 = s_idr_last = 0;
        s_idr_n = s_video_tries = 0;
        s_last_video_pts_ms = s_last_audio_pts_ms = 0;
        s_last_audio_pts_valid = 0;
        s_last_video_t = 0;
        __atomic_store_n(&s_need_idr, 0, __ATOMIC_RELEASE);
        s_fps_t0 = 0;
    }
    pthread_mutex_unlock(&s_lock);

    if (already_requested) {
        MLT_DIAG("esplus_prepare duplicate request ignored");
    } else {
        MLT_DIAG("esplus_prepare state initialized; evaluating prepare_async");
    }
    return esplus_start_prepare_if_ready();
}


/* Direct packet delivery: ESPlus serializes SubmitPacket internally. */
static wmp_esplus_submit_result_t esplus_submit_internal(
    const wmp_esplus_packet_t *packet,
    esplus_video_submit_diagnostic_t *video_diagnostic,
    esplus_audio_submit_diagnostic_t *audio_diagnostic)
{
    wmp_esplus_submit_result_t result = { WMP_ESPLUS_SUBMIT_NOT_PREPARED, INT_MIN };
    wmp_esplus_call_result_t started = { WMP_ESPLUS_CALL_SUCCESS, INT_MIN };
    wmp_esplus_packet_t adjusted_packet;
    const wmp_esplus_packet_t *submit_packet = packet;
    uint64_t completed_ms, start_enter_ns = 0, start_return_ns = 0;
    uint64_t audio_clock_pts_ns = 0;
    int start_player = 0, report_start_failure = 0;
    int log_first_video = 0, log_first_audio = 0;
    int log_start_video_accepted = 0;
    int prepared_state = 0, prepare_ok_state = 0;
    int start_tried_state = 0, start_failed_state = 0;
    int start_submit_inflight_state = 0;

    if (video_diagnostic) {
        memset(video_diagnostic, 0, sizeof(*video_diagnostic));
        video_diagnostic->pts_ns_effective =
            packet && packet->type == WMP_ESPLUS_STREAM_VIDEO ? packet->pts_ns : 0;
        video_diagnostic->submit_result = result;
    }
    if (audio_diagnostic) {
        memset(audio_diagnostic, 0, sizeof(*audio_diagnostic));
        audio_diagnostic->status = result.status;
        audio_diagnostic->raw_status = result.raw_status;
        audio_diagnostic->mono_submit_enter_ms = esplus_mono_ms();
    }
    if (!packet) {
        result.status = WMP_ESPLUS_SUBMIT_INVALID_PACKET;
        if (video_diagnostic) video_diagnostic->submit_result = result;
        if (audio_diagnostic) audio_diagnostic->status = result.status;
        return result;
    }

    /*
     * A successful prepare callback enables startup. The first subsequent
     * video packet owns the one-time start and is submitted immediately after
     * start succeeds. This function never retains a packet while waiting.
     */
    pthread_mutex_lock(&s_lock);
    if (audio_diagnostic) {
        audio_diagnostic->player_generation =
            __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
        audio_diagnostic->audio_enabled = s_audio_enabled;
        audio_diagnostic->audio_ready = __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE);
        audio_diagnostic->video_ready = __atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE);
        audio_diagnostic->prepared = __atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE);
        audio_diagnostic->started = __atomic_load_n(&s_started, __ATOMIC_ACQUIRE);
        audio_clock_pts_ns = esplus_stream_clock_pts_ns();
        audio_diagnostic->video_clock_initialized =
            __atomic_load_n(&s_stream_clock_origin_ns, __ATOMIC_ACQUIRE) != 0;
        audio_diagnostic->video_clock_pts_nonzero = audio_clock_pts_ns != 0;
    } else {
        audio_clock_pts_ns = esplus_stream_clock_pts_ns();
    }

    if (__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s_lock);
        if (video_diagnostic) video_diagnostic->submit_result = result;
        if (audio_diagnostic) audio_diagnostic->status = result.status;
        return result;
    }

    /*
     * In the normal preroll mode, video waits for its own ready_to_prepare
     * callback because ESPlus may need elementary-stream data to finish
     * asynchronous preparation. DisablePreroll is the explicit exception:
     * its contract omits those callbacks, so queued video is released only
     * after prepare_async_done(true).
     */
    if (packet->type == WMP_ESPLUS_STREAM_VIDEO &&
        !__atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) &&
        !(__atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE) &&
          __atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok)) {
        pthread_mutex_unlock(&s_lock);
        if (video_diagnostic) video_diagnostic->submit_result = result;
        if (audio_diagnostic) audio_diagnostic->status = result.status;
        return result;
    }

    /*
     * In normal mode audio may be fed during preparation after its own
     * readiness callback and once the shared video clock exists. With
     * DisablePreroll, the callback is absent: audio instead remains blocked
     * until prepare succeeds, start() succeeds, and the video clock is valid.
     * In both modes the first-video start hand-off keeps audio gated until
     * that first video packet is accepted.
     */
    if (packet->type == WMP_ESPLUS_STREAM_AUDIO &&
        (!s_audio_enabled ||
         (!__atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE) &&
          !(__atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok &&
            __atomic_load_n(&s_started, __ATOMIC_ACQUIRE))) ||
         audio_clock_pts_ns == 0 ||
         (__atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE) &&
          !__atomic_load_n(&s_started, __ATOMIC_ACQUIRE)) ||
         s_start_submit_inflight)) {
        int log_prestart_audio = !s_first_audio_prestart_logged;
        if (log_prestart_audio) s_first_audio_prestart_logged = 1;
        prepared_state = __atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE);
        prepare_ok_state = s_prepare_ok;
        start_tried_state = s_start_tried;
        start_failed_state = s_start_failed;
        start_submit_inflight_state = s_start_submit_inflight;
        result.status = WMP_ESPLUS_SUBMIT_REJECTED;
        pthread_mutex_unlock(&s_lock);
        if (log_prestart_audio)
            MLT_DIAG("ESPlus audio not yet feedable; packet discarded pts_ns=%llu audio_ready=%d clock_pts_ns=%llu start_inflight=%d prepared=%d prepare_ok=%d start_tried=%d start_failed=%d",
                     (unsigned long long)packet->pts_ns,
                     __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE),
                     (unsigned long long)audio_clock_pts_ns,
                     start_submit_inflight_state,
                     prepared_state, prepare_ok_state,
                     start_tried_state, start_failed_state);
        if (audio_diagnostic) audio_diagnostic->status = result.status;
        return result;
    }

    if (s_prepare_failed || s_start_failed ||
        (__atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && !s_prepare_ok) ||
        __atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE)) {
        result.status = WMP_ESPLUS_SUBMIT_REJECTED;
        pthread_mutex_unlock(&s_lock);
        if (video_diagnostic) video_diagnostic->submit_result = result;
        if (audio_diagnostic) audio_diagnostic->status = result.status;
        return result;
    }

    /*
     * start() is deliberately deferred until prepare_async_done(true).
     * Before that callback, ready video and audio packets are submitted
     * immediately rather than being blocked by the prepared-state gate.
     */
    if (packet->type == WMP_ESPLUS_STREAM_VIDEO &&
        __atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok &&
        !__atomic_load_n(&s_started, __ATOMIC_ACQUIRE)) {
        if (s_start_tried) {
            pthread_mutex_unlock(&s_lock);
            if (video_diagnostic) video_diagnostic->submit_result = result;
            if (audio_diagnostic) audio_diagnostic->status = result.status;
            return result;
        }
        s_start_tried = 1;
        s_start_submit_inflight = 1;
        start_player = 1;
    }

    /* Lock order matches close: s_lock -> lifecycle_lock. */
    if (!esplus_native_call_enter()) {
        if (start_player)
            s_start_submit_inflight = 0;
        pthread_mutex_unlock(&s_lock);
        if (video_diagnostic) video_diagnostic->submit_result = result;
        if (audio_diagnostic) audio_diagnostic->status = result.status;
        return result;
    }
    pthread_mutex_unlock(&s_lock);

    if (start_player) {
        start_enter_ns = esplus_mono_ns();
        MLT_DIAG("ESPlus start CALL reason=first_video_packet_after_prepare pts_ns=%llu mono_ns=%llu",
                 (unsigned long long)packet->pts_ns,
                 (unsigned long long)start_enter_ns);
        started = wmp_esplus_adapter_start(&s_adapter);
        start_return_ns = esplus_mono_ns();
        MLT_DIAG("ESPlus start RETURN status=%d raw=%d duration_us=%llu mono_ns=%llu",
                 (int)started.status, started.raw_status,
                 (unsigned long long)((start_return_ns - start_enter_ns) / 1000ull),
                 (unsigned long long)start_return_ns);

        pthread_mutex_lock(&s_lock);
        if (started.status == WMP_ESPLUS_CALL_SUCCESS &&
            !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_started, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s_video_start_completed_ms, esplus_mono_ms(), __ATOMIC_RELEASE);
        } else {
            s_start_failed = 1;
            s_start_submit_inflight = 0;
            report_start_failure = !__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL);
        }
        pthread_cond_broadcast(&s_state_cv);
        pthread_mutex_unlock(&s_lock);

        if (started.status == WMP_ESPLUS_CALL_SUCCESS &&
            !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE))
            MLT_DIAG("ESPlus start state=STARTED first_video_pts_ns=%llu",
                     (unsigned long long)packet->pts_ns);
        else if (started.status == WMP_ESPLUS_CALL_SUCCESS)
            MLT_DIAG("ESPlus start succeeded but player entered closing state; first video packet discarded");

        if (started.status != WMP_ESPLUS_CALL_SUCCESS ||
            __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
            result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
            result.raw_status = started.raw_status;
            esplus_native_call_leave();
            if (report_start_failure &&
                started.status != WMP_ESPLUS_CALL_SUCCESS)
                LiReportVideoRendererError();
            if (video_diagnostic) video_diagnostic->submit_result = result;
            if (audio_diagnostic) audio_diagnostic->status = result.status;
            return result;
        }
    }

    pthread_mutex_lock(&s_lock);
    if (packet->type == WMP_ESPLUS_STREAM_VIDEO) {
        log_first_video = !s_first_video_submit_logged;
        if (log_first_video) s_first_video_submit_logged = 1;
    } else if (packet->type == WMP_ESPLUS_STREAM_AUDIO) {
        log_first_audio = !s_first_audio_submit_logged;
        if (log_first_audio) s_first_audio_submit_logged = 1;
    }
    pthread_mutex_unlock(&s_lock);
    if (log_first_video || log_first_audio)
        MLT_DIAG("ESPlus first SubmitPacket BEGIN stream=%s pts_ns=%llu started=%d prepared=%d mono_ms=%llu",
                 packet->type == WMP_ESPLUS_STREAM_VIDEO ? "video" : "audio",
                 (unsigned long long)packet->pts_ns,
                 __atomic_load_n(&s_started, __ATOMIC_ACQUIRE),
                 __atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE),
                 (unsigned long long)esplus_mono_ms());

    if (audio_diagnostic) {
        audio_diagnostic->native_called = 1;
        audio_diagnostic->mono_native_enter_ms = esplus_mono_ms();
    }

    if (packet->type == WMP_ESPLUS_STREAM_VIDEO &&
        __atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&s_session_active, __ATOMIC_ACQUIRE) == 1 &&
        esplus_cfg.latency_mode == ESPLUS_LAT_NUDGE &&
        !__atomic_load_n(&s_native_seek_in_flight, __ATOMIC_ACQUIRE)) {
        int64_t correction_us = __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED);
        if (correction_us != 0) {
            uint64_t correction_ns = (uint64_t)(correction_us < 0
                ? -correction_us : correction_us) * 1000ull;
            adjusted_packet = *packet;
            if (correction_us > 0)
                adjusted_packet.pts_ns = packet->pts_ns > correction_ns
                    ? packet->pts_ns - correction_ns : 0;
            else
                adjusted_packet.pts_ns = UINT64_MAX - packet->pts_ns < correction_ns
                    ? UINT64_MAX : packet->pts_ns + correction_ns;
            submit_packet = &adjusted_packet;
            MLT_DIAG("NUDGE PTS raw_ns=%llu effective_ns=%llu correction_us=%lld",
                (unsigned long long)packet->pts_ns,
                (unsigned long long)adjusted_packet.pts_ns,
                (long long)correction_us);
        }
    }
    if (video_diagnostic)
        video_diagnostic->pts_ns_effective = submit_packet->pts_ns;
    result = wmp_esplus_adapter_submit(&s_adapter, submit_packet);
    completed_ms = esplus_mono_ms();

    if (log_first_video || log_first_audio)
        MLT_DIAG("ESPlus first SubmitPacket RETURN stream=%s status=%d raw=%d pts_ns=%llu mono_ms=%llu",
                 packet->type == WMP_ESPLUS_STREAM_VIDEO ? "video" : "audio",
                 (int)result.status, result.raw_status,
                 (unsigned long long)packet->pts_ns,
                 (unsigned long long)completed_ms);

    if (audio_diagnostic) {
        audio_diagnostic->mono_native_return_ms = completed_ms;
        audio_diagnostic->mono_submit_return_ms = completed_ms;
        audio_diagnostic->status = result.status;
        audio_diagnostic->raw_status = result.raw_status;
    }
    if (video_diagnostic) {
        video_diagnostic->pts_ns_effective = submit_packet->pts_ns;
        video_diagnostic->mono_submit_completed_ms = completed_ms;
        video_diagnostic->submit_result = result;
    }

    pthread_mutex_lock(&s_lock);
    if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS) {
        if (packet->type == WMP_ESPLUS_STREAM_VIDEO) {
            s_last_video_pts_ms = submit_packet->pts_ns / 1000000ull;
            s_last_video_t = completed_ms;
            __atomic_fetch_add(&esplus_stats.submitted, 1, __ATOMIC_RELAXED);
            if (s_start_submit_inflight) {
                s_start_submit_inflight = 0;
                log_start_video_accepted = 1;
            }
        } else if (packet->type == WMP_ESPLUS_STREAM_AUDIO) {
            s_last_audio_pts_ms = submit_packet->pts_ns / 1000000ull;
            s_last_audio_pts_valid = 1;
        }
    }
    pthread_mutex_unlock(&s_lock);

    if (log_start_video_accepted)
        MLT_DIAG("ESPlus first video packet accepted; audio submission gate released pts_ns=%llu",
                 (unsigned long long)packet->pts_ns);

    esplus_native_call_leave();
    if (__atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE))
        pthread_cond_broadcast(&s_state_cv);
    /* These values feed MLT_DIAG; keep -Werror harness builds clean when
     * tracing is compiled out and the diagnostic macro becomes a no-op. */
    (void)start_enter_ns;
    (void)start_return_ns;
    (void)prepared_state;
    (void)prepare_ok_state;
    (void)start_tried_state;
    (void)start_failed_state;
    (void)start_submit_inflight_state;
    return result;
}

#ifndef WMP_ESPLUS_TRANSPORT_TEST
wmp_esplus_submit_result_t esplus_submit(const wmp_esplus_packet_t *packet)
{
    return esplus_submit_internal(packet, NULL, NULL);
}

wmp_esplus_submit_result_t esplus_submit_video(
    const wmp_esplus_packet_t *packet,
    esplus_video_submit_diagnostic_t *diagnostic)
{
    if (!packet || packet->type != WMP_ESPLUS_STREAM_VIDEO) {
        wmp_esplus_submit_result_t result = { WMP_ESPLUS_SUBMIT_INVALID_PACKET, INT_MIN };
        if (diagnostic) {
            memset(diagnostic, 0, sizeof(*diagnostic));
            diagnostic->submit_result = result;
        }
        return result;
    }
    return esplus_submit_internal(packet, diagnostic, NULL);
}
#endif

wmp_esplus_submit_result_t esplus_submit_audio(
    const wmp_esplus_packet_t *packet,
    esplus_audio_submit_diagnostic_t *diagnostic)
{
    if (!packet || packet->type != WMP_ESPLUS_STREAM_AUDIO) {
        wmp_esplus_submit_result_t result = { WMP_ESPLUS_SUBMIT_INVALID_PACKET, INT_MIN };
        if (diagnostic) {
            memset(diagnostic, 0, sizeof(*diagnostic));
            diagnostic->status = result.status;
            diagnostic->raw_status = result.raw_status;
        }
        return result;
    }
    return esplus_submit_internal(packet, NULL, diagnostic);
}

int esplus_video_payload_copy_verified(void)
{
    int verified = 0;
    if (!esplus_native_call_enter())
        return 0;
    if (s_api.selected_family == WMP_ESPLUS_FAMILY_SET)
        verified = wmp_esplus_adapter_validate_video_packet_abi(&s_adapter);
    esplus_native_call_leave();
    return verified;
}

uint64_t esplus_video_start_completed_mono_ms(void)
{
    return __atomic_load_n(&s_video_start_completed_ms, __ATOMIC_ACQUIRE);
}

#ifndef WMP_ESPLUS_TRANSPORT_TEST
int esplus_low_latency_mode_active(void)
{
    return __atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE);
}

int esplus_game_mode_active(void)
{
    return __atomic_load_n(&s_game_mode_active, __ATOMIC_ACQUIRE);
}

#endif

int esplus_legacy_mode_active(void)
{
    return __atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE);
}

int esplus_opus_fallback_ready(void)
{
    return __atomic_load_n(&s_opus_fallback_ready, __ATOMIC_ACQUIRE);
}

static void *opus_recovery_worker(void *arg)
{
    (void)arg;
    for (;;) {
        wmp_esplus_audio_info_t pcm_info;
        int have_pcm;
        pthread_mutex_lock(&s_lock);
        while (!__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE)) {
            struct timespec wake;
            clock_gettime(CLOCK_REALTIME, &wake);
            wake.tv_nsec += 100000000L;
            if (wake.tv_nsec >= 1000000000L) {
                ++wake.tv_sec;
                wake.tv_nsec -= 1000000000L;
            }
            (void)pthread_cond_timedwait(&s_state_cv, &s_lock, &wake);
        }
        pcm_info = s_cached_opus_pcm_info;
        have_pcm = s_cached_opus_pcm_info_valid;
        pthread_mutex_unlock(&s_lock);
        if (!have_pcm) {
            MLT("OPUS fallback cannot start: PCM parameters were not cached before preroll");
            if (!__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL))
                LiReportVideoRendererError();
            pthread_mutex_lock(&s_lock);
            while (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE))
                pthread_cond_wait(&s_state_cv, &s_lock);
            pthread_mutex_unlock(&s_lock);
            continue;
        }
        MLT("OPUS fallback worker starting full ESPlus rebuild without waiting for another callback");
        if (esplus_recover_opus_as_pcm(&pcm_info) != 0) {
            /* A failed attempt is terminal for this player. Wait for its normal
             * teardown to clear the request instead of retrying in a hot loop. */
            pthread_mutex_lock(&s_lock);
            while (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE))
                pthread_cond_wait(&s_state_cv, &s_lock);
            pthread_mutex_unlock(&s_lock);
        }
    }
    return NULL;
}

static int opus_recovery_worker_start(void)
{
    if (s_opus_recovery_thread_started) return 0;
    if (pthread_create(&s_opus_recovery_thread, NULL, opus_recovery_worker, NULL) != 0) {
        MLT("cannot create OPUS recovery worker");
        return -1;
    }
    pthread_detach(s_opus_recovery_thread);
    s_opus_recovery_thread_started = 1;
    return 0;
}

extern void VidEsplus_BeginPlayerRebuild(void);
extern void VidEsplus_CancelPlayerRebuild(void);
extern void VidEsplus_ResetAfterPlayerRebuild(void);
extern void VidEsplus_CompletePlayerRebuild(void);

int esplus_recover_opus_as_pcm(const wmp_esplus_audio_info_t *pcm_info)
{
    int width, height, have_video_config, failure_already_reported;
    wmp_esplus_video_info_t video_info;

    if (!pcm_info || pcm_info->mime_type != WMP_ESPLUS_AUDIO_MIME_PCM_S16LE ||
        !__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE))
        return -1;

    pthread_mutex_lock(&s_recovery_lock);
    if (s_opus_fallback_attempted) {
        pthread_mutex_unlock(&s_recovery_lock);
        LiReportVideoRendererError();
        return -1;
    }
    s_opus_fallback_attempted = 1;

    pthread_mutex_lock(&s_lock);
    width = s_cached_window_width;
    height = s_cached_window_height;
    video_info = s_cached_video_info;
    if (s_cached_video_codec_data)
        video_info.codec_data = s_cached_video_codec_data;
    have_video_config = s_cached_video_info_valid && width > 0 && height > 0;
    pthread_mutex_unlock(&s_lock);

    if (!have_video_config) {
        MLT("OPUS fallback cannot rebuild ESPlus: cached video configuration unavailable");
        pthread_mutex_unlock(&s_recovery_lock);
        LiReportVideoRendererError();
        return -1;
    }

    MLT("rebuilding ESPlus player after OPUS preroll rejection");
    if (!AudEsplus_BeginAudioRebuild()) {
        MLT("OPUS fallback: audio lifecycle is already closing or rebuilding");
        pthread_mutex_unlock(&s_recovery_lock);
        LiReportVideoRendererError();
        return -1;
    }
    VidEsplus_BeginPlayerRebuild();
    esplus_close_internal();
    if (!esplus_create_open()) {
        MLT("OPUS fallback: ESPlus player create/open failed");
        VidEsplus_CancelPlayerRebuild();
        pthread_mutex_unlock(&s_recovery_lock);
        LiReportVideoRendererError();
        return -1;
    }
    VidEsplus_ResetAfterPlayerRebuild();
    /* The failed OPUS registration is not the replacement track's metadata. */
    __atomic_store_n(&esplus_stats.audio_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_sample_rate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
    if (esplus_set_window(width, height) != 0) {
        MLT("OPUS fallback: video window recreation failed");
        goto fail_player;
    }
    if (esplus_set_video_info(&video_info) != 0) {
        MLT("OPUS fallback: video stream re-registration failed");
        goto fail_player;
    }
    if (esplus_set_audio_info(pcm_info) != 0) {
        MLT("OPUS fallback: PCM stream registration failed");
        goto fail_player;
    }

    esplus_audio_registration_complete(1);
    if (esplus_prepare() != 0) {
        MLT("OPUS fallback: prepare request failed");
        goto fail_player;
    }
    VidEsplus_CompletePlayerRebuild();
    LiRequestIdrFrame();
    __atomic_store_n(&s_opus_fallback_ready, 1, __ATOMIC_RELEASE);
    MLT("OPUS fallback: new ESPlus instance registered for PCM_S16LE");
    pthread_mutex_unlock(&s_recovery_lock);
    return 0;

fail_player:
    VidEsplus_CancelPlayerRebuild();
    failure_already_reported =
        __atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE) != 0;
    esplus_close_internal();
    pthread_mutex_unlock(&s_recovery_lock);
    if (!failure_already_reported)
        LiReportVideoRendererError();
    return -1;
}


static void esplus_close_internal(void)
{
    wmp_esplus_call_result_t stopped = { WMP_ESPLUS_CALL_SUCCESS, INT_MIN };
    wmp_esplus_call_result_t closed = { WMP_ESPLUS_CALL_SUCCESS, INT_MIN };
    wmp_esplus_call_result_t destroyed = { WMP_ESPLUS_CALL_SUCCESS, INT_MIN };

    /*
     * Lock order is s_lock -> lifecycle_lock. Closing the admission gate while
     * holding s_lock makes this the linearization point: calls admitted before
     * it are counted; calls arriving after it cannot enter the native object.
     */
    pthread_mutex_lock(&s_lock);
    pthread_mutex_lock(&s_lifecycle_lock);
    s_lifecycle_accepting = 0;
    __atomic_add_fetch(&s_player_generation, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_player_closing, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lifecycle_lock);
    pthread_cond_broadcast(&s_state_cv);
    while (s_prepare_call_inflight) {
        MLT_DIAG("player close waiting for in-flight native prepare_async call");
        s_prepare_close_waiting = 1;
        pthread_cond_wait(&s_state_cv, &s_lock);
    }
    s_prepare_close_waiting = 0;
    pthread_mutex_unlock(&s_lock);

    /* No new API call can enter; wait for every previously admitted call. */
    pthread_mutex_lock(&s_lifecycle_lock);
    while (s_lifecycle_active_calls != 0)
        pthread_cond_wait(&s_lifecycle_cond, &s_lifecycle_lock);
    pthread_mutex_unlock(&s_lifecycle_lock);

    /* The sampler has its own lifetime: join it before stopping/destroying ESPlus. */
    MLT("ESPlus close phase=sampler_stop_begin");
    sampler_stop();
    if (s_nudge_obs_transport_initialized)
        nudge_obs_transport_set_enabled(&s_nudge_obs_transport, false);
    MLT("ESPlus close phase=sampler_stop_complete");

    if (s_pl) {
        MLT("ESPlus close phase=adapter_stop_begin");
        stopped = wmp_esplus_adapter_stop(&s_adapter);
        MLT("ESPlus close phase=adapter_stop_return status=%d raw=%d",
            (int)stopped.status, stopped.raw_status);
        MLT("ESPlus close phase=adapter_close_begin");
        closed = wmp_esplus_adapter_close(&s_adapter);
        MLT("ESPlus close phase=adapter_close_return status=%d raw=%d",
            (int)closed.status, closed.raw_status);
        if (s_api.destroy) {
            MLT("ESPlus close phase=adapter_destroy_begin");
            destroyed = wmp_esplus_adapter_destroy(&s_adapter);
            MLT("ESPlus close phase=adapter_destroy_return status=%d raw=%d",
                (int)destroyed.status, destroyed.raw_status);
        }
        if (stopped.status != WMP_ESPLUS_CALL_SUCCESS ||
            closed.status != WMP_ESPLUS_CALL_SUCCESS ||
            (s_api.destroy && destroyed.status != WMP_ESPLUS_CALL_SUCCESS))
            MLT("ESPlus teardown warning: stop status=%d raw=%d close status=%d raw=%d destroy status=%d raw=%d",
                (int)stopped.status, stopped.raw_status,
                (int)closed.status, closed.raw_status,
                (int)destroyed.status, destroyed.raw_status);
        wmp_esplus_adapter_unbind(&s_adapter);
    }

    drain_audio_buffer_status_events();

    pthread_mutex_lock(&s_lock);
    s_pl = NULL;
    esplus_prepare_watchdog_disarm_locked();
    s_video_preroll_ready = 0;
    __atomic_store_n(&s_prepared, 0, __ATOMIC_RELEASE);
    s_prepare_ok = 0;
    __atomic_store_n(&s_video_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_ready, !s_audio_enabled, __ATOMIC_RELEASE);
    s_prepare_failed = 0;
    s_start_failed = 0;
    s_prepare_requested = 0;
    __atomic_store_n(&s_prepare_started, 0, __ATOMIC_RELEASE);
    s_prepare_call_inflight = 0;
    s_prepare_close_waiting = 0;
    s_audio_registration_done = 0;
    __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_opus_fallback_error, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_opus_fallback_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_start_completed_ms, 0, __ATOMIC_RELEASE);

    __atomic_store_n(&s_startup_sync_state, STARTUP_SYNC_CLOSED, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_sync_recovered, 0, __ATOMIC_RELEASE);
    s_startup_sync_recovery_hits = 0;
    __atomic_store_n(&s_session_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_expected_gen, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_idr_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_clock_sample_valid, 0, __ATOMIC_RELEASE);
    s_startup_clock_sample_ms = 0;
    __atomic_store_n(&s_startup_seek_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_seek_call_in_flight, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_startup_seek_callback_fired, 0, __ATOMIC_RELEASE);
    s_startup_sync_deadline_ms = s_startup_seek_deadline_ms = 0;
    s_startup_seek_attempts = 0;
    __atomic_store_n(&s_native_seek_owner, NATIVE_SEEK_OWNER_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&s_native_seek_in_flight, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_native_seek_seq, 0, __ATOMIC_RELEASE);
    s_seek_seq = s_active_seek_seq = 0;
    s_seek_call_in_flight = s_seek_callback_fired = 0;
    __atomic_store_n(&s_catchup_state, CATCHUP_IDLE, __ATOMIC_RELEASE);
    s_start_tried = 0;
    s_start_submit_inflight = 0;
    s_first_video_submit_logged = 0;
    s_first_audio_submit_logged = 0;
    s_first_video_prestart_logged = 0;
    s_first_audio_prestart_logged = 0;
    s_idr_t0 = s_idr_last = 0;
    s_idr_n = s_video_tries = 0;
    s_last_video_pts_ms = s_last_audio_pts_ms = 0;
    s_last_audio_pts_valid = 0;
    s_last_video_t = 0;
    __atomic_store_n(&s_need_idr, 0, __ATOMIC_RELEASE);
    s_fps_t0 = 0;
    /* dlclose is serialized with create_open by s_lock. */
    wmp_esplus_close(&s_api);
    memset(&s_adapter, 0, sizeof(s_adapter));
    if (!s_prepare_terminal)
        __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);

    if (s_win || s_disp || s_ecore) {
        if (ecore_main_loop_thread_safe_call_sync)
            ecore_main_loop_thread_safe_call_sync(win_destroy_main, NULL);
        if (p_ecore_shutdown && s_ecore_lib)
            ecore_shutdown();
        ecore_runtime_unload();
    } else {
        ecore_runtime_unload();
    }
}

void esplus_close(void)
{
    pthread_mutex_lock(&s_recovery_lock);
    esplus_close_internal();
    pthread_mutex_lock(&s_lock);
    s_prepare_terminal = 0;
    __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
    pthread_mutex_unlock(&s_recovery_lock);
}


