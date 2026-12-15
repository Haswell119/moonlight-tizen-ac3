#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <time.h>

/* Keep the production implementation in this translation unit so its static
 * NUDGE state and callbacks are exercised directly by the tests. */
#include "../engine/mlclient/esplus_player.c"

static uint64_t test_clock_ns;
static uint64_t test_playing_ms;
static uint64_t test_transport_generation;
static int test_playing_clock_available = 1;
static int test_seek_accepted = 1;
static unsigned test_seek_calls;
static unsigned test_begin_seek_calls;
static unsigned test_end_seek_calls;
static int test_audio_barrier_available = 1;
static int test_seek_callback_synchronous;
static unsigned test_audio_begin_calls;
static unsigned test_audio_end_calls;
static int test_audio_end_accepted;
static unsigned test_audio_sync_activation_calls;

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

int wmp_esplus_adapter_get_playing_time(wmp_esplus_adapter_t *adapter,
                                        uint64_t *playing_time_ms)
{
    (void)adapter;
    if (!playing_time_ms || !test_playing_clock_available) return 0;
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

void AudEsplus_ActivateSessionAudioSync(void)
{
    ++test_audio_sync_activation_calls;
    esplus_session_mark_active();
}

void VidEsplus_BeginSeek(void) { ++test_begin_seek_calls; }
void VidEsplus_EndSeek(int accepted)
{
    ++test_end_seek_calls;
    if (accepted) ++test_transport_generation;
}
void LiRequestIdrFrame(void) {}

static void reset_test_state(void)
{
    memset(&esplus_cfg, 0, sizeof(esplus_cfg));
    memset(&esplus_stats, 0, sizeof(esplus_stats));
    nudge_obs_transport_init(&s_nudge_obs_transport, NULL);
    s_nudge_obs_transport_initialized = 1;
    nudge_seek_event_init(&s_nudge_seek_event);
    s_nudge_seek_event_initialized = 1;
    esplus_performance_stats_enabled = 0;
    esplus_cfg.latency_mode = ESPLUS_LAT_NUDGE;
    esplus_cfg.target_depth_ms = 100;
    esplus_cfg.nudge_max_ms_per_s = 20;
    esplus_cfg.catchup_ms = 0;
    s_auto_nudge = 0;
    s_base_n = 0;
    s_base_min = 0;
    s_lead0 = 0;
    s_corr_us = 0;
    s_tick_prev_ms = 0;
    s_nudge_sat_since_ms = 0;
    s_nudge_sat_last_ms = 0;
    s_nudge_sat_total_ms = 0;
    s_nudge_sat_events = 0;
    s_nudge_sat_consecutive_samples = 0;
    s_nudge_sat_max_consecutive_samples = 0;
    s_diag_nudge_log_ms = 0;
    s_diag_nudge_calc_log_ms = 0;
    s_catchup_state = CATCHUP_IDLE;
    s_catchup_completion_handled = 0;
    s_startup_sync_state = STARTUP_SYNC_CLOSED;
    s_session_active = 1; /* Ordinary NUDGE/catch-up tests exercise the active-session path. */
    s_startup_expected_gen = 0;
    s_startup_idr_ready = 0;
    s_startup_clock_sample_valid = 0;
    s_startup_clock_sample_ms = 0;
    s_startup_seek_started = 0;
    s_startup_seek_required = 0;
    s_startup_seek_done = 0;
    s_startup_seek_call_in_flight = 0;
    s_startup_seek_callback_fired = 0;
    s_startup_audio_barrier_active = 0;
    s_video_start_completed_ms = 0;
    s_startup_sync_deadline_ms = 0;
    s_startup_seek_deadline_ms = 0;
    s_startup_seek_attempts = 0;
    s_startup_retry_requested = 0;
    s_native_seek_owner = NATIVE_SEEK_OWNER_NONE;
    s_native_seek_in_flight = 0;
    s_native_seek_seq = 0;
    s_seek_seq = 0;
    s_active_seek_seq = 0;
    s_seek_call_in_flight = 0;
    s_seek_callback_fired = 0;
    s_audio_enabled = 1;
    s_catchup_started_ms = 0;
    s_catchup_hits = 0;
    s_last_video_pts_ms = 0;
    s_last_video_t = 0;
    s_last_audio_pts_valid = 0;
    s_pl = NULL;
    s_started = 0;
    s_prepare_called = 0;
    s_video_tries = 1;
    s_idr_n = 0;
    s_tick_seq = 0;
    test_clock_ns = 1000000000ull;
    test_playing_ms = 0;
    test_transport_generation = 1;
    test_playing_clock_available = 1;
    test_seek_accepted = 1;
    test_seek_callback_synchronous = 0;
    test_audio_barrier_available = 1;
    test_audio_begin_calls = 0;
    test_audio_end_calls = 0;
    test_audio_end_accepted = -1;
    test_audio_sync_activation_calls = 0;
    test_seek_calls = 0;
    test_begin_seek_calls = 0;
    test_end_seek_calls = 0;
}

static void test_reference_four_samples(void)
{
    reset_test_state();
    esplus_cfg.target_depth_ms = 20;
    s_tick_prev_ms = 100;
    nudge(50, 101);
    assert(s_base_n == 1 && s_base_min == 50 && s_lead0 == 0);
    assert(s_corr_us == 0);
    nudge(40, 102);
    assert(s_base_n == 2 && s_base_min == 40 && s_lead0 == 0);
    assert(s_corr_us == 0);
    nudge(30, 103);
    assert(s_base_n == 3 && s_base_min == 30 && s_lead0 == 0);
    assert(s_corr_us == 0);
    nudge(60, 2100);
    assert(s_base_n == 4 && s_lead0 == 30);
    /* The fourth sample immediately runs correction: +40 ms, capped at 10 ms. */
    assert(s_corr_us == 10000);

    reset_test_state();
    nudge(50, 101);
    nudge(40, 102);
    nudge(30, 103);
    nudge(60, 104);
    assert(s_lead0 == 30);
    assert(s_corr_us == 0); /* No previous sampler tick: fourth sample returns. */
}

static void test_hysteresis_and_asymmetric_backoff(void)
{
    reset_test_state();
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 1000;
    s_tick_prev_ms = 1000;
    s_corr_us = 50000;
    nudge(110, 1100); /* +10 ms: inclusive deadband edge. */
    assert(s_corr_us == 50000);
    nudge(90, 1200);  /* -10 ms: inclusive deadband edge. */
    assert(s_corr_us == 50000);
    nudge(109, 1300);
    nudge(91, 1400);
    assert(s_corr_us == 50000);

    nudge(111, 1500); /* +11 ms: increase limited by elapsed-time step. */
    assert(s_corr_us == 60000);
    nudge(89, 1600);  /* -11 ms: backoff is four times faster. */
    assert(s_corr_us == 49000);
}

static void test_dynamic_and_global_limits(void)
{
    reset_test_state();
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 100;
    s_tick_prev_ms = 1000;
    s_corr_us = 50000;
    nudge(200, 2000);
    assert(s_corr_us == 0); /* Dynamic cap is zero when baseline <= target. */

    reset_test_state();
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 3000;
    esplus_cfg.target_depth_ms = 100;
    s_tick_prev_ms = 1000;
    s_corr_us = 999000;
    nudge(3000, 1100);
    assert(s_corr_us == 1000000); /* Global positive limit. */

    s_corr_us = -999000;
    nudge(0, 1200);
    assert(s_corr_us == -1000000); /* Global negative limit. */
}

static void test_sampler_saturation_exit_and_reset_counters(void)
{
    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 200;
    s_tick_prev_ms = 1000;
    s_corr_us = 100000;
    s_last_video_pts_ms = 200;
    s_last_video_t = 1000;
    test_playing_ms = 100;
    esplus_cfg.target_depth_ms = 100;
    esplus_cfg.catchup_ms = 0;

    esplus_sample_tick(1000);
    assert(s_nudge_sat_consecutive_samples == 1);
    assert(s_nudge_sat_events == 1);
    esplus_sample_tick(1150);
    assert(s_nudge_sat_consecutive_samples == 2);
    assert(s_nudge_sat_total_ms == 150);

    /* Bring lead to target and remove correction; saturation must end now. */
    s_last_video_pts_ms = 200;
    s_corr_us = 0;
    esplus_sample_tick(1300);
    assert(s_nudge_sat_consecutive_samples == 0);
    assert(s_nudge_sat_since_ms == 0 && s_nudge_sat_last_ms == 0);
    assert(s_nudge_sat_total_ms == 300);
    assert(s_nudge_sat_max_consecutive_samples == 2);

    s_corr_us = 123456;
    s_base_n = NUDGE_BASE_TICKS;
    s_base_min = 77;
    s_lead0 = 200;
    s_nudge_sat_since_ms = 1400;
    s_nudge_sat_last_ms = 1500;
    s_nudge_sat_consecutive_samples = 3;
    s_nudge_sat_total_ms = 900;
    s_nudge_sat_events = 4;
    s_nudge_sat_max_consecutive_samples = 8;
    test_clock_ns = 1600000000ull;
    nudge_reset();
    assert(s_corr_us == 0 && s_base_n == 0 && s_base_min == 0 && s_lead0 == 0);
    assert(s_nudge_sat_since_ms == 0 && s_nudge_sat_last_ms == 0);
    assert(s_nudge_sat_consecutive_samples == 0);
    assert(s_nudge_sat_total_ms == 1000);
    assert(s_nudge_sat_events == 4);
    assert(s_nudge_sat_max_consecutive_samples == 8);
}

static void test_sampler_publishes_coherent_nudge_record(void)
{
    NudgeObsTransportSnapshot snapshot;
    uint32_t write_before;
    uint32_t epoch_before;

    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 44u;
    s_last_video_pts_ms = 1000u;
    s_last_video_t = 9980u;
    s_base_n = NUDGE_BASE_TICKS;
    s_base_min = 100;
    s_lead0 = 120;
    s_tick_prev_ms = 9900u;
    test_playing_ms = 900u;
    test_clock_ns = 10000000000ull;

    esplus_set_performance_stats_enabled(1);
    epoch_before = nudge_obs_transport_epoch(&s_nudge_obs_transport);
    assert(epoch_before != 0u);
    esplus_sample_tick(10000u);
    assert(esplus_get_nudge_diagnostic(&snapshot) == 0);
    assert(s_nudge_obs_transport.observer.have_prev);
    assert(snapshot.epoch == epoch_before);
    assert(s_nudge_obs_transport.observer.prev.player_gen == 44u);
    assert(s_nudge_obs_transport.observer.prev.lead_ms == 120);
    assert(s_nudge_obs_transport.observer.prev.target_ms == 100);
    assert(s_nudge_obs_transport.observer.prev.correction_us == 2000);
    assert((s_nudge_obs_transport.observer.prev.flags &
            (NUDGE_OBS_F_VALID | NUDGE_OBS_F_NUDGE_ACTIVE |
             NUDGE_OBS_F_BASELINE_READY)) ==
           (NUDGE_OBS_F_VALID | NUDGE_OBS_F_NUDGE_ACTIVE |
            NUDGE_OBS_F_BASELINE_READY));

    /* A failed playback-clock read is published as an invalid sample, not silence. */
    test_playing_clock_available = 0;
    test_clock_ns = 10150000000ull;
    s_last_video_t = 10130u;
    esplus_sample_tick(10150u);
    assert(esplus_get_nudge_diagnostic(&snapshot) == 0);
    assert((s_nudge_obs_transport.observer.prev.flags & NUDGE_OBS_F_VALID) == 0u);
    assert((s_nudge_obs_transport.observer.prev.flags & NUDGE_OBS_F_NUDGE_ACTIVE) != 0u);

    esplus_set_performance_stats_enabled(0);
    write_before = __atomic_load_n(
        &s_nudge_obs_transport.queue.write_pos, __ATOMIC_ACQUIRE);
    test_playing_clock_available = 1;
    test_clock_ns = 10300000000ull;
    s_last_video_t = 10280u;
    esplus_sample_tick(10300u);
    assert(__atomic_load_n(
        &s_nudge_obs_transport.queue.write_pos, __ATOMIC_ACQUIRE) == write_before);
    assert(esplus_get_nudge_diagnostic(&snapshot) == 0);
    assert(snapshot.diagnostic.state == NUDGE_DIAG_UNAVAILABLE);

    esplus_set_performance_stats_enabled(1);
    assert(nudge_obs_transport_epoch(&s_nudge_obs_transport) != epoch_before);
    esplus_set_performance_stats_enabled(0);
}

static void test_catchup_synchronous_callback_and_rejection(void)
{
    NudgeSeekSnapshot seek_snapshot;
    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 11;
    s_last_video_pts_ms = 1000;
    test_playing_ms = 100;
    esplus_cfg.catchup_ms = 150;
    test_seek_callback_synchronous = 1;

    esplus_sample_tick(1000);
    esplus_sample_tick(1150);
    assert(test_seek_calls == 1);
    assert(s_catchup_state == CATCHUP_COMPLETED);
    assert(s_active_seek_seq == 0 && s_seek_call_in_flight == 0);
    assert(test_audio_end_calls == 1 && test_audio_end_accepted == 1);
    nudge_seek_event_snapshot(&s_nudge_seek_event, &seek_snapshot);
    assert(seek_snapshot.accepted_seek_seq == 1u);
    assert(!seek_snapshot.seek_in_flight);

    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 12;
    s_last_video_pts_ms = 1000;
    test_playing_ms = 100;
    esplus_cfg.catchup_ms = 150;
    test_seek_callback_synchronous = 1;
    test_seek_accepted = 0;

    esplus_sample_tick(1000);
    esplus_sample_tick(1150);
    assert(test_seek_calls == 1);
    assert(s_catchup_state == CATCHUP_FAILED);
    assert(s_active_seek_seq == 0 && s_seek_call_in_flight == 0);
    assert(s_catchup_completion_handled == 0);
    assert(test_audio_end_calls == 1 && test_audio_end_accepted == 0);
    nudge_seek_event_snapshot(&s_nudge_seek_event, &seek_snapshot);
    assert(seek_snapshot.accepted_seek_seq == 0u);
    assert(!seek_snapshot.seek_in_flight);
}

static void test_catchup_audio_barrier_failure_aborts_seek(void)
{
    NudgeSeekSnapshot seek_snapshot;
    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 13;
    s_last_video_pts_ms = 1000;
    test_playing_ms = 100;
    esplus_cfg.catchup_ms = 150;
    test_audio_barrier_available = 0;

    esplus_sample_tick(1000);
    esplus_sample_tick(1150);
    assert(test_audio_begin_calls == 1);
    assert(test_audio_end_calls == 0);
    assert(test_seek_calls == 0);
    assert(test_begin_seek_calls == 0 && test_end_seek_calls == 0);
    assert(s_catchup_state == CATCHUP_FAILED);
    nudge_seek_event_snapshot(&s_nudge_seek_event, &seek_snapshot);
    assert(seek_snapshot.accepted_seek_seq == 0u);
    assert(!seek_snapshot.seek_in_flight);
}

static void test_video_pts_correction_snapshot_and_saturation(void)
{
    int64_t correction_us = 123;

    reset_test_state();
    s_corr_us = 50000;
    s_session_active = 0;
    esplus_video_pts_correction_snapshot(&correction_us);
    assert(correction_us == 0);

    s_session_active = 1;
    esplus_video_pts_correction_snapshot(&correction_us);
    assert(correction_us == 50000);
    assert(esplus_video_pts_apply_correction(100000000ull, correction_us) == 50000000ull);
    assert(esplus_video_pts_apply_correction(10000000ull, 50000) == 0);
    assert(esplus_video_pts_apply_correction(100000000ull, -50000) == 150000000ull);
    assert(esplus_video_pts_apply_correction(1ull, INT64_MIN) == UINT64_MAX);
    assert(esplus_video_pts_apply_correction(UINT64_MAX - 10ull, -1) == UINT64_MAX);

    esplus_cfg.latency_mode = ESPLUS_LAT_OFF;
    esplus_video_pts_correction_snapshot(&correction_us);
    assert(correction_us == 0);
}

static void test_startup_policies_stay_gated_until_ui_activation(void)
{
    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_session_active = 0;
    s_startup_sync_state = STARTUP_SYNCED;
    s_startup_seek_started = 1;
    s_last_video_pts_ms = 1000;
    s_last_video_t = 1000;
    esplus_stats.submitted = 1;
    esplus_cfg.catchup_ms = 150;
    s_base_n = NUDGE_BASE_TICKS;
    s_base_min = 180;
    s_lead0 = 180;
    s_corr_us = 40000;
    s_frame_pacing_enabled = 1;
    test_playing_ms = 100;
    test_clock_ns = 1000000000ull;

    assert(!esplus_frame_pacing_enabled());
    esplus_sample_tick(1100);

    assert(s_corr_us == 40000 && s_base_n == NUDGE_BASE_TICKS);
    assert(s_catchup_state == CATCHUP_IDLE && s_catchup_hits == 0);
    assert(s_tick_prev_ms == 0); /* Startup samples must not seed the live NUDGE clock. */
    assert(test_seek_calls == 0);
}

static void test_startup_seek_is_separate_and_waits_for_callback_idr_and_clock(void)
{
    reset_test_state();
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 18;
    s_startup_sync_state = STARTUP_SYNC_IN_PROGRESS;
    s_audio_enabled = 1;
    s_last_video_pts_ms = 5000;
    s_last_video_t = 1000;
    esplus_stats.submitted = 1;
    test_playing_ms = 1000;
    test_transport_generation = 42;
    s_video_start_completed_ms = 750; /* Satisfy the 250 ms diagnostic settle gate. */

    esplus_sample_tick(1000);
    assert(test_seek_calls == 1);
    assert(test_audio_begin_calls == 1 && test_audio_end_calls == 1);
    assert(test_audio_end_accepted == 1);
    assert(test_begin_seek_calls == 1 && test_end_seek_calls == 1);
    assert(s_startup_seek_started == 1 && s_startup_seek_required == 1);
    assert(s_startup_seek_done == 0 && s_native_seek_in_flight == 1);
    assert(s_startup_expected_gen == 43);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(s_seek_seq == 0 && s_active_seek_seq == 0);

    EsplusDiag_RecordFirstGenIdr(42, 4900, 1000);
    assert(s_startup_idr_ready == 0);
    EsplusDiag_RecordFirstGenIdr(43, 5000, 1001);
    assert(s_startup_idr_ready == 1);
    assert(!esplus_video_ready()); /* The native seek callback is still outstanding. */

    on_seek_done((void *)(uintptr_t)18);
    assert(s_startup_seek_done == 1 && s_native_seek_in_flight == 0);
    assert(s_catchup_state == CATCHUP_IDLE);
    test_playing_ms = 4550;
    assert(!esplus_video_ready()); /* First sample establishes the native clock baseline. */
    test_playing_ms = 5450; /* Exactly +450 ms is inside the inclusive SYNCED band. */
    assert(esplus_video_ready());
    assert(s_startup_sync_state == STARTUP_SYNCED);
    assert(esplus_video_sync_status() == 1);
    assert(test_audio_end_calls == 1 && test_audio_end_accepted == 1);
    assert(s_catchup_state == CATCHUP_IDLE && s_seek_seq == 0);
    assert(esplus_session_active()); /* Readiness activates policies before UI visibility. */
    assert(esplus_session_activate() == 0);
    assert(test_audio_sync_activation_calls == 1);
    assert(esplus_session_activate() == 0); /* Duplicate UI acknowledgements are idempotent. */
    assert(test_audio_sync_activation_calls == 1);
}

static void test_startup_retry_waits_for_callback_and_uses_same_threshold(void)
{
    reset_test_state();
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 22;
    s_startup_sync_state = STARTUP_SYNC_IN_PROGRESS;
    s_audio_enabled = 1;
    s_last_video_pts_ms = 5000;
    s_video_start_completed_ms = 750;
    esplus_stats.submitted = 1;
    test_playing_ms = 1000;
    test_transport_generation = 42;

    esplus_sample_tick(1000);
    assert(test_seek_calls == 1);
    assert(s_startup_sync_deadline_ms == 12750);
    assert(s_startup_seek_deadline_ms == 4000);
    assert(s_native_seek_in_flight == 1);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_STARTUP);

    /* A pending native seek cannot be retried, even when the host polls readiness. */
    EsplusDiag_RecordFirstGenIdr(43, 5000, 1001);
    assert(!esplus_video_ready());
    esplus_sample_tick(1100);
    assert(test_seek_calls == 1);

    on_seek_done((void *)(uintptr_t)22);
    assert(s_startup_seek_done == 1);
    test_playing_ms = 5000;
    assert(!esplus_video_ready()); /* Establish the playback-clock baseline. */
    test_playing_ms = 5451; /* Residual -451 ms is outside the inclusive +/-450 ms band. */
    assert(!esplus_video_ready()); /* Requests, but does not execute, the retry. */
    assert(s_startup_retry_requested == 1);

    esplus_sample_tick(1250);
    assert(test_seek_calls == 2);
    assert(s_native_seek_in_flight == 1);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_STARTUP);
    assert(s_startup_seek_attempts == 2);
    assert(s_startup_expected_gen == 44);
}

static void test_startup_seek_synchronous_callback_is_correlated(void)
{
    reset_test_state();
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 20;
    s_startup_sync_state = STARTUP_SYNC_IN_PROGRESS;
    s_last_video_pts_ms = 5000;
    s_audio_enabled = 1;
    test_playing_ms = 1000;
    test_seek_callback_synchronous = 1;
    s_video_start_completed_ms = 750;

    esplus_sample_tick(1000);
    assert(test_seek_calls == 1);
    assert(s_startup_seek_callback_fired == 1);
    assert(s_startup_seek_done == 1);
    assert(s_native_seek_in_flight == 0);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(s_seek_seq == 0 && s_active_seek_seq == 0);
    assert(test_audio_begin_calls == 1 && test_audio_end_calls == 1);
    assert(test_audio_end_accepted == 1);
}

static void test_startup_seek_rejection_degrades_without_consuming_catchup(void)
{
    reset_test_state();
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 19;
    s_startup_sync_state = STARTUP_SYNC_IN_PROGRESS;
    s_last_video_pts_ms = 5000;
    s_audio_enabled = 1;
    test_playing_ms = 1000;
    test_seek_accepted = 0;
    s_video_start_completed_ms = 750;

    esplus_sample_tick(1000);
    assert(test_seek_calls == 1);
    assert(s_startup_sync_state == STARTUP_SYNC_DEGRADED);
    assert(s_native_seek_in_flight == 0);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_NONE);
    assert(test_audio_begin_calls == 1);
    assert(test_audio_end_calls == 1 && test_audio_end_accepted == 0);
    assert(s_catchup_state == CATCHUP_IDLE && s_seek_seq == 0);
}

static void test_startup_sync_reports_degraded_residual_without_fallback(void)
{
    reset_test_state();
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_startup_sync_state = STARTUP_SYNC_IN_PROGRESS;
    s_startup_seek_started = 1;
    s_startup_seek_required = 0;
    s_startup_seek_done = 1;
    s_startup_expected_gen = 44;
    s_startup_idr_ready = 1;
    esplus_stats.submitted = 1;
    s_last_video_pts_ms = 6000;
    test_playing_ms = 1000;
    test_clock_ns = 9000000000ull;

    assert(!esplus_video_ready()); /* First sample only. */
    test_playing_ms = 1001;
    assert(esplus_video_ready());
    assert(s_startup_sync_state == STARTUP_SYNC_DEGRADED);
    assert(esplus_video_sync_status() == 3);
    assert(esplus_session_active());
}

static void test_startup_seek_timeout_degrades_and_late_callback_only_releases_gate(void)
{
    reset_test_state();
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 21;
    s_startup_sync_state = STARTUP_SYNC_IN_PROGRESS;
    s_startup_seek_started = 1;
    s_startup_seek_required = 1;
    s_startup_seek_done = 0;
    s_startup_expected_gen = 45;
    s_startup_idr_ready = 1;
    s_native_seek_owner = NATIVE_SEEK_OWNER_STARTUP;
    s_native_seek_in_flight = 1;
    s_native_seek_seq = 1;
    s_startup_sync_deadline_ms = 20000;
    s_startup_seek_deadline_ms = 4000;
    esplus_stats.submitted = 1;
    s_last_video_pts_ms = 6000;
    test_playing_ms = 1000;
    test_clock_ns = 5000000000ull;

    assert(esplus_video_ready());
    assert(s_startup_sync_state == STARTUP_SYNC_DEGRADED);
    assert(s_native_seek_in_flight == 1);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_STARTUP);
    assert(esplus_session_active());

    /* Ordinary policies are active, but neither NUDGE nor catch-up may cross
     * the still-pending STARTUP native seek. */
    esplus_cfg.catchup_ms = 150;
    s_last_video_t = 5000;
    esplus_sample_tick(5000);
    assert(s_native_seek_in_flight == 1);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(test_seek_calls == 0);
    assert(s_corr_us == 0);

    on_seek_done((void *)(uintptr_t)21);
    assert(s_native_seek_in_flight == 0);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_NONE);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(s_startup_sync_state == STARTUP_SYNC_DEGRADED);
}

static void test_startup_global_budget_degrades_and_preserves_pending_seek(void)
{
    reset_test_state();
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 23;
    s_startup_sync_state = STARTUP_SYNC_IN_PROGRESS;
    s_startup_seek_started = 1;
    s_startup_seek_required = 1;
    s_startup_seek_done = 0;
    s_startup_expected_gen = 46;
    s_startup_idr_ready = 1;
    s_native_seek_owner = NATIVE_SEEK_OWNER_STARTUP;
    s_native_seek_in_flight = 1;
    s_native_seek_seq = 1;
    s_startup_sync_deadline_ms = 4000;
    s_startup_seek_deadline_ms = 6000;
    esplus_stats.submitted = 1;
    s_last_video_pts_ms = 6000;
    test_playing_ms = 1000;
    test_clock_ns = 5000000000ull;

    assert(esplus_video_ready());
    assert(s_startup_sync_state == STARTUP_SYNC_DEGRADED);
    assert(s_native_seek_in_flight == 1);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_STARTUP);
    assert(esplus_session_active());

    on_seek_done((void *)(uintptr_t)23);
    assert(s_native_seek_in_flight == 0);
    assert(s_native_seek_owner == NATIVE_SEEK_OWNER_NONE);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(s_startup_sync_state == STARTUP_SYNC_DEGRADED);
}

static void test_disabling_nudge_skips_startup_sync_and_catchup(void)
{
    reset_test_state();
    esplus_cfg.latency_mode = ESPLUS_LAT_OFF;
    esplus_cfg.catchup_ms = 0;
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_startup_sync_state = STARTUP_SYNCED;
    s_last_video_pts_ms = 5000;
    s_last_video_t = 5000;
    test_playing_ms = 1000;

    /* With NUDGE disabled, startup is immediately ready without a seek. */
    assert(esplus_video_ready());
    assert(s_startup_sync_state == STARTUP_SYNCED);
    assert(esplus_video_sync_status() == 1);
    assert(s_startup_seek_started == 0);
    assert(s_startup_seek_required == 0);
    assert(s_native_seek_in_flight == 0);
    assert(test_seek_calls == 0);
    assert(esplus_session_active());

    /* The ordinary sampler must not initiate catch-up or apply PTS correction. */
    esplus_sample_tick(6000);
    assert(esplus_cfg.catchup_ms == 0);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(test_seek_calls == 0);
    assert(esplus_correction_us() == 0);
}

static void test_startup_does_not_release_on_elapsed_time_alone(void)
{
    reset_test_state();
    s_session_active = 0;
    s_pl = (void *)1;
    s_started = 1;
    s_startup_sync_state = STARTUP_SYNC_IN_PROGRESS;
    s_startup_sync_deadline_ms = 4000;
    test_clock_ns = 30000000000ull;

    /* An expired sync budget cannot make an empty video stream ready. */
    assert(!esplus_video_ready());
    assert(s_startup_sync_state == STARTUP_SYNC_IN_PROGRESS);
    assert(esplus_video_sync_status() == 0);
}

static void test_catchup_resets_only_in_sampler_after_seek_done(void)
{
    NudgeSeekSnapshot seek_snapshot;
    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 7;
    s_base_n = NUDGE_BASE_TICKS;
    s_base_min = 180;
    s_lead0 = 180;
    s_corr_us = 40000;
    s_tick_prev_ms = 900;
    s_last_video_pts_ms = 1000;
    s_last_video_t = 0; /* Stale video sample: catch-up proceeds without NUDGE updates. */
    test_playing_ms = 100;
    esplus_cfg.target_depth_ms = 100;
    esplus_cfg.catchup_ms = 150;

    esplus_sample_tick(1000);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(s_corr_us == 40000);
    esplus_sample_tick(1150);
    assert(s_catchup_state == CATCHUP_PENDING);
    assert(test_seek_calls == 1 && test_begin_seek_calls == 1 && test_end_seek_calls == 1);
    assert(test_audio_begin_calls == 1 && test_audio_end_calls == 1);
    assert(test_audio_end_accepted == 1);
    assert(s_corr_us != 0 && s_base_n == NUDGE_BASE_TICKS);
    nudge_seek_event_snapshot(&s_nudge_seek_event, &seek_snapshot);
    assert(seek_snapshot.accepted_seek_seq == 1u);
    assert(seek_snapshot.seek_in_flight);

    on_seek_done((void *)(uintptr_t)7);
    assert(s_catchup_state == CATCHUP_COMPLETED);
    assert(s_catchup_completion_handled == 0);
    assert(s_corr_us != 0 && s_base_n == NUDGE_BASE_TICKS);
    nudge_seek_event_snapshot(&s_nudge_seek_event, &seek_snapshot);
    assert(seek_snapshot.accepted_seek_seq == 1u);
    assert(!seek_snapshot.seek_in_flight);

    esplus_sample_tick(1300);
    assert(s_catchup_completion_handled == 1);
    assert(s_corr_us == 0 && s_base_n == 0 && s_lead0 == 0);
    /* The completion branch clears the previous tick; this same sampler then records now_ms. */
    assert(s_tick_prev_ms == 1300);
    esplus_sample_tick(1450);
    assert(s_catchup_completion_handled == 1);
    assert(test_seek_calls == 1);
}

int main(void)
{
    test_reference_four_samples();
    test_hysteresis_and_asymmetric_backoff();
    test_dynamic_and_global_limits();
    test_sampler_saturation_exit_and_reset_counters();
    test_sampler_publishes_coherent_nudge_record();
    test_catchup_synchronous_callback_and_rejection();
    test_catchup_audio_barrier_failure_aborts_seek();
    test_catchup_resets_only_in_sampler_after_seek_done();
    test_video_pts_correction_snapshot_and_saturation();
    test_startup_policies_stay_gated_until_ui_activation();
    test_startup_seek_is_separate_and_waits_for_callback_idr_and_clock();
    test_startup_retry_waits_for_callback_and_uses_same_threshold();
    test_startup_seek_synchronous_callback_is_correlated();
    test_startup_seek_rejection_degrades_without_consuming_catchup();
    test_startup_sync_reports_degraded_residual_without_fallback();
    test_startup_seek_timeout_degrades_and_late_callback_only_releases_gate();
    test_startup_global_budget_degrades_and_preserves_pending_seek();
    test_disabling_nudge_skips_startup_sync_and_catchup();
    test_startup_does_not_release_on_elapsed_time_alone();
    puts("NUDGE tests passed");
    return 0;
}
