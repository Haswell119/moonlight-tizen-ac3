#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Exercise the production policy and callback state directly. */
#include "../engine/mlclient/esplus_player.c"

static uint64_t test_clock_ns;
static uint64_t test_playing_ms;
static uint64_t test_transport_generation;
static int test_clock_available = 1;
static int test_seek_accepted = 1;
static int test_seek_callback_synchronous;
static int test_audio_barrier_available = 1;
static int test_video_barrier_available = 1;
static unsigned test_seek_calls;
static unsigned test_audio_begin_calls;
static unsigned test_audio_end_calls;
static unsigned test_video_begin_calls;
static unsigned test_video_end_calls;
static int test_audio_end_accepted;

int __wrap_clock_gettime(clockid_t clock_id, struct timespec *value)
{
    if (!value) return -1;
    if (clock_id != CLOCK_MONOTONIC) {
        value->tv_sec = 0;
        value->tv_nsec = 0;
        return 0;
    }
    value->tv_sec = (time_t)(test_clock_ns / 1000000000ull);
    value->tv_nsec = (long)(test_clock_ns % 1000000000ull);
    return 0;
}

uint64_t VidEsplus_GetTransportGeneration(void)
{
    return test_transport_generation;
}

int VidEsplus_BeginSeek(void)
{
    ++test_video_begin_calls;
    return test_video_barrier_available;
}

void VidEsplus_EndSeek(int accepted)
{
    ++test_video_end_calls;
    if (accepted) ++test_transport_generation;
}

int AudEsplus_BeginCatchupSeek(void)
{
    ++test_audio_begin_calls;
    return test_audio_barrier_available;
}

void AudEsplus_EndCatchupSeek(int accepted)
{
    ++test_audio_end_calls;
    test_audio_end_accepted = accepted;
}

int wmp_esplus_adapter_get_playing_time(wmp_esplus_adapter_t *adapter,
                                        uint64_t *playing_time_ms)
{
    (void)adapter;
    if (!playing_time_ms || !test_clock_available) return 0;
    *playing_time_ms = test_playing_ms;
    return 1;
}

int wmp_esplus_adapter_seek(wmp_esplus_adapter_t *adapter,
                            uint64_t playing_time_ms, int *raw_status)
{
    (void)adapter;
    (void)playing_time_ms;
    ++test_seek_calls;
    if (raw_status) *raw_status = 0;
    if (test_seek_callback_synchronous)
        on_seek_done((void *)(uintptr_t)s_player_generation);
    return test_seek_accepted;
}

void LiRequestIdrFrame(void) {}

static void enable_legacy_mode_for_test(void)
{
    __atomic_store_n(&s_legacy_mode_enabled, 1, __ATOMIC_RELEASE);
}

static void reset_test_state(void)
{
    memset(&esplus_cfg, 0, sizeof(esplus_cfg));
    memset(&esplus_stats, 0, sizeof(esplus_stats));
    esplus_cfg.latency_mode = ESPLUS_LAT_NUDGE;
    esplus_cfg.target_depth_ms = 100;
    esplus_cfg.nudge_max_ms_per_s = 20;
    esplus_cfg.depth_poll_ms = 150;
    esplus_cfg.catchup_ms = 0;

    memset(&s_api, 0, sizeof(s_api));
    s_api.get_playing_time = (void *)1;
    s_api.seek = (void *)1;
    s_pl = (void *)1;
    s_started = 1;
    s_player_closing = 0;
    s_player_generation = 7;
    s_disable_preroll = 0;
    /* Production defaults to modern mode; each legacy-policy test opts in. */
    __atomic_store_n(&s_legacy_mode_enabled, 0, __ATOMIC_RELEASE);
    s_audio_enabled = 1;
    s_last_video_pts_ms = 0;
    s_last_video_t = 0;
    s_last_audio_pts_valid = 0;
    s_video_start_completed_ms = 1000;
    s_startup_sync_state = STARTUP_SYNC_CLOSED;
    s_session_active = 0;
    s_startup_expected_gen = 0;
    s_startup_idr_ready = 0;
    s_startup_clock_sample_valid = 0;
    s_startup_clock_sample_ms = 0;
    s_startup_seek_started = 0;
    s_startup_seek_required = 0;
    s_startup_seek_done = 0;
    s_startup_seek_call_in_flight = 0;
    s_startup_seek_callback_fired = 0;
    s_startup_retry_requested = 0;
    s_startup_sync_deadline_ms = 0;
    s_startup_seek_deadline_ms = 0;
    s_startup_seek_attempts = 0;
    s_native_seek_owner = NATIVE_SEEK_OWNER_NONE;
    s_native_seek_in_flight = 0;
    s_native_seek_seq = 0;
    s_seek_seq = 0;
    s_active_seek_seq = 0;
    s_seek_call_in_flight = 0;
    s_seek_callback_fired = 0;
    s_catchup_state = CATCHUP_IDLE;
    s_catchup_completion_handled = 0;
    s_catchup_started_ms = 0;
    s_catchup_hits = 0;
    s_corr_us = 0;
    s_tick_prev_ms = 0;
    s_base_n = 0;
    s_base_min = 0;
    s_lead0 = 0;
    s_prepare_requested = 0;
    s_video_tries = 1;
    s_idr_n = IDR_MAX;
    s_tick_seq = 0;
    s_fps_t0 = 0;
    s_fps_sub0 = 0;
    esplus_performance_stats_enabled = 0;

    test_clock_ns = 1000000000ull;
    test_playing_ms = 1000;
    test_transport_generation = 1;
    test_clock_available = 1;
    test_seek_accepted = 1;
    test_seek_callback_synchronous = 0;
    test_audio_barrier_available = 1;
    test_video_barrier_available = 1;
    test_seek_calls = 0;
    test_audio_begin_calls = 0;
    test_audio_end_calls = 0;
    test_video_begin_calls = 0;
    test_video_end_calls = 0;
    test_audio_end_accepted = -1;

    esplus_native_calls_enable();
}

static void test_nudge_ramp_and_limits(void)
{
    reset_test_state();
    enable_legacy_mode_for_test();
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 300;
    s_tick_prev_ms = 1000;
    nudge_update(200, 1100);
    assert(s_corr_us == 2000);
    /* Match esplus_sample_tick(): advance the previous-sample timestamp. */
    s_tick_prev_ms = 1100;
    nudge_update(250, 1200);
    assert(s_corr_us == 4000);

    s_corr_us = 999000;
    s_lead0 = 3000;
    s_tick_prev_ms = 1200;
    nudge_update(3000, 1300);
    assert(s_corr_us == 1000000);

    s_corr_us = 50000;
    s_tick_prev_ms = 1300;
    nudge_update(89, 1400); /* Negative error uses the faster backoff. */
    assert(s_corr_us < 50000);
}

static void test_startup_seek_and_async_callback(void)
{
    reset_test_state();
    enable_legacy_mode_for_test();
    s_last_video_pts_ms = 3000;
    test_playing_ms = 1000;

    esplus_startup_sync_tick(1250);
    assert(s_startup_sync_state == STARTUP_SYNC_IN_PROGRESS);
    assert(test_seek_calls == 1);
    assert(test_audio_begin_calls == 1 && test_audio_end_calls == 1);
    assert(test_audio_end_accepted == 1);
    assert(test_video_begin_calls == 1 && test_video_end_calls == 1);
    assert(s_native_seek_in_flight == 1);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_STARTUP);
    assert(s_startup_expected_gen == 2);
    assert(s_startup_seek_done == 0);

    on_seek_done((void *)(uintptr_t)s_player_generation);
    assert(s_native_seek_in_flight == 0);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_NONE);
    assert(s_startup_seek_done == 1);
}


static void test_startup_requires_target_idr_and_clock_progress(void)
{
    reset_test_state();
    enable_legacy_mode_for_test();
    s_last_video_pts_ms = 3000;
    test_playing_ms = 2800;
    esplus_stats.submitted = 1;

    esplus_startup_sync_tick(1250);
    assert(s_startup_sync_state == STARTUP_SYNC_IN_PROGRESS);
    assert(s_startup_seek_done == 1);
    assert(s_startup_expected_gen == 1);
    assert(s_startup_idr_ready == 0);

    /* A clock sample or elapsed time alone cannot release readiness. */
    assert(esplus_video_ready() == 0);
    esplus_startup_idr_accepted(1, 3000);
    assert(s_startup_idr_ready == 1);
    assert(esplus_video_ready() == 0);

    test_playing_ms = 2850;
    test_clock_ns += 100000000ull;
    assert(esplus_video_ready() == 1);
    assert(s_startup_sync_state == STARTUP_SYNCED);
    assert(s_session_active == 1);
}

static void test_startup_seek_synchronous_callback(void)
{
    reset_test_state();
    enable_legacy_mode_for_test();
    s_last_video_pts_ms = 3000;
    test_playing_ms = 1000;
    test_seek_callback_synchronous = 1;

    esplus_startup_sync_tick(1250);
    assert(test_seek_calls == 1);
    assert(s_startup_seek_done == 1);
    assert(s_native_seek_in_flight == 0);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_NONE);
}

static void test_catchup_seek_and_callback(void)
{
    reset_test_state();
    enable_legacy_mode_for_test();
    s_startup_sync_state = STARTUP_SYNCED;
    s_session_active = 1;
    s_last_video_pts_ms = 1000;
    s_last_video_t = 1000;
    test_playing_ms = 500;
    esplus_cfg.catchup_ms = 150;

    esplus_sample_tick(1100);
    assert(s_catchup_state == CATCHUP_IDLE);
    esplus_sample_tick(1250);
    assert(test_seek_calls == 1);
    assert(s_catchup_state == CATCHUP_PENDING);
    assert(s_native_seek_in_flight == 1);
    assert(test_audio_begin_calls == 1 && test_audio_end_calls == 1);
    assert(test_audio_end_accepted == 1);
    assert(test_video_begin_calls == 1 && test_video_end_calls == 1);

    on_seek_done((void *)(uintptr_t)s_player_generation);
    assert(s_catchup_state == CATCHUP_COMPLETED);
    assert(s_native_seek_in_flight == 0);
    esplus_sample_tick(1400);
    assert(s_catchup_completion_handled == 1);
    assert(s_base_n == 0 && s_corr_us == 0);
}

static void test_modern_mode_disables_legacy_sync_mechanisms(void)
{
    reset_test_state();
    /* Modern mode is the production default, even with DISABLE_PREROLL set. */
    assert(__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE) == 0);
    s_disable_preroll = 1;
    s_session_active = 1;
    s_last_video_pts_ms = 5000;
    s_last_video_t = 1000;
    test_playing_ms = 1000;
    esplus_cfg.catchup_ms = 150;

    esplus_startup_sync_tick(1500);
    esplus_sample_tick(1500);
    esplus_sample_tick(1650);
    assert(s_startup_sync_state == STARTUP_SYNC_CLOSED);
    assert(test_seek_calls == 0);
    assert(test_audio_begin_calls == 0 && test_video_begin_calls == 0);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(s_corr_us == 0);
}

static void test_seek_rejection_releases_both_barriers(void)
{
    reset_test_state();
    enable_legacy_mode_for_test();
    s_last_video_pts_ms = 3000;
    test_playing_ms = 1000;
    test_seek_accepted = 0;

    esplus_startup_sync_tick(1250);
    assert(test_seek_calls == 1);
    assert(s_startup_sync_state == STARTUP_SYNC_DEGRADED);
    assert(s_native_seek_in_flight == 0);
    assert(test_audio_end_calls == 1 && test_audio_end_accepted == 0);
    assert(test_video_end_calls == 1);
}

int main(void)
{
    test_nudge_ramp_and_limits();
    test_startup_seek_and_async_callback();
    test_startup_seek_synchronous_callback();
    test_startup_requires_target_idr_and_clock_progress();
    test_catchup_seek_and_callback();
    test_modern_mode_disables_legacy_sync_mechanisms();
    test_seek_rejection_releases_both_barriers();
    puts("NUDGE/startup/catch-up tests passed");
    return 0;
}
