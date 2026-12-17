#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../wmp/engine/mlclient/frame_pacer_runtime.h"

#define NS_PER_MS 1000000ull
#define NS_PER_S 1000000000ull

static void test_first_frame_never_waits(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    assert(wmp_frame_pacer_plan(&state, 1, 0, 16666667ull,
                                NS_PER_S, &plan) == 0);
    assert(plan.next.origin_set);
    assert(plan.next.pts_origin_ns == 0);
    assert(plan.next.mono_origin_ns == NS_PER_S);
}

static void test_early_frames_wait_only_until_deadline(void)
{
    static const uint64_t durations[] = {
        8333333ull, 16666667ull, 33333333ull, 41666667ull
    };
    size_t i;
    for (i = 0; i < sizeof(durations) / sizeof(durations[0]); ++i) {
        wmp_frame_pacer_state_t state = {0};
        wmp_frame_pacer_plan_t plan;
        uint64_t duration = durations[i];
        uint64_t now = 10 * NS_PER_S;
        assert(wmp_frame_pacer_plan(&state, 1, 0, duration, now, &plan) == 0);
        state = plan.next;
        assert(wmp_frame_pacer_plan(&state, 1, duration, duration,
                                     now + duration / 4, &plan) == 1);
        assert(plan.wait);
        assert(plan.deadline_ns > now + duration / 4);
        assert(plan.deadline_ns - (now + duration / 4) <= duration);
    }
}

static void test_on_time_and_late_frames_are_immediate(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    const uint64_t duration = 16666667ull;
    const uint64_t origin = 20 * NS_PER_S;
    assert(wmp_frame_pacer_plan(&state, 1, 0, duration, origin, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, duration, duration,
        origin + duration - WMP_FRAME_PACING_MARGIN_NS, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, duration * 2, duration,
        origin + duration * 2 + 2 * NS_PER_MS, &plan) == 0);
}

static void test_cadence_rounding_jitter_is_not_discontinuity(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    const uint64_t duration = 16666667ull;
    const uint64_t origin = 25 * NS_PER_S;
    const uint64_t slightly_long_frame = duration + duration / 10ull;

    assert(wmp_frame_pacer_plan(&state, 1, 0, duration, origin, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, slightly_long_frame, duration,
        origin + duration / 4ull, &plan) == 1);
    assert(plan.deadline_ns - (origin + duration / 4ull) <= duration);
}

static void test_discontinuities_never_create_long_waits(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    const uint64_t duration = 16666667ull;
    const uint64_t origin = 30 * NS_PER_S;
    const uint64_t discontinuity_now = origin + 2 * NS_PER_MS;
    assert(wmp_frame_pacer_plan(&state, 1, 0, duration, origin, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, duration * 8, duration,
                                discontinuity_now, &plan) == 0);
    assert(plan.next.pts_origin_ns == duration * 8);
    assert(plan.next.mono_origin_ns == discontinuity_now);
}

static void test_stale_epoch_is_bounded_to_one_frame(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    const uint64_t duration = 16666667ull;
    const uint64_t origin = 40 * NS_PER_S;
    const uint64_t now = origin + duration;

    /* Simulate a burst already drained through frame 7 while the consumer's
     * original pacing epoch is still at frame 0. Frame 8 is only one nominal
     * interval after frame 7, but its old absolute deadline is far ahead. */
    state.pts_origin_ns = 0;
    state.mono_origin_ns = origin;
    state.last_pts_ns = duration * 7;
    state.max_pts_ns = duration * 7;
    state.origin_set = 1;
    state.last_pts_valid = 1;
    state.max_pts_valid = 1;

    assert(wmp_frame_pacer_plan(&state, 1, duration * 8, duration,
                                now, &plan) == 0);
    assert(!plan.wait);
    assert(plan.next.pts_origin_ns == duration * 8);
    assert(plan.next.mono_origin_ns == now);
}

static void test_burst_does_not_accumulate_pacing_latency(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    const uint64_t duration = 16666667ull;
    const uint64_t origin = 45 * NS_PER_S;
    const uint64_t burst_now = origin + NS_PER_MS;
    unsigned frame;

    assert(wmp_frame_pacer_plan(&state, 1, 0, duration, origin, &plan) == 0);
    state = plan.next;

    /* Eight frames arrive as one burst. Every frame with a successor in the
     * queue must bypass waiting, and the final frame must not inherit the
     * burst's stale absolute deadline. */
    for (frame = 1; frame <= 8; ++frame) {
        uint32_t queue_depth = 9u - frame;
        int result = wmp_frame_pacer_plan(&state, 1, duration * frame,
                                          duration, burst_now, &plan);
        assert(!wmp_frame_pacer_should_wait(result, queue_depth));
        state = plan.next;
    }

    /* Once the burst has drained, ordinary single-frame pacing resumes with
     * no accumulated multi-frame delay. */
    assert(wmp_frame_pacer_plan(&state, 1, duration * 9, duration,
                                burst_now + NS_PER_MS, &plan) == 1);
    assert(plan.deadline_ns - (burst_now + NS_PER_MS) <= duration);
}

static void test_bursts_bypass_wait_and_drain(void)
{
    assert(wmp_frame_pacer_should_wait(1, 1));
    assert(!wmp_frame_pacer_should_wait(1, 2));
    assert(!wmp_frame_pacer_should_wait(1, 8));
    assert(!wmp_frame_pacer_should_wait(0, 1));
    assert(!wmp_frame_pacer_should_wait(-1, 1));
}

static void test_disabled_pacing_does_not_change_state(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    assert(wmp_frame_pacer_plan(&state, 0, 123, 16666667ull,
                                NS_PER_S, &plan) == 0);
    assert(!plan.next.origin_set);
    assert(!plan.wait);
}

static void test_duplicate_and_small_regression_are_immediate(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    const uint64_t duration = 16666667ull;
    const uint64_t origin = 55 * NS_PER_S;
    assert(wmp_frame_pacer_plan(&state, 1, 0, duration, origin, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, duration, duration,
                                origin + duration, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, duration - 1000, duration,
                                origin + duration + NS_PER_MS, &plan) == 0);
}

static void test_large_regression_reanchors(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    const uint64_t now = 60 * NS_PER_S;
    state.pts_origin_ns = 0;
    state.mono_origin_ns = now - NS_PER_S;
    state.last_pts_ns = 100 * NS_PER_MS;
    state.max_pts_ns = 100 * NS_PER_MS;
    state.origin_set = 1;
    state.last_pts_valid = 1;
    state.max_pts_valid = 1;
    assert(wmp_frame_pacer_plan(&state, 1, 0, 16666667ull, now, &plan) == 0);
    assert(plan.next.pts_origin_ns == 0);
    assert(plan.next.mono_origin_ns == now);
}

static void test_deadline_arithmetic_overflow_fails_open(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    state.pts_origin_ns = 0;
    state.mono_origin_ns = UINT64_MAX - 100ull;
    state.last_pts_ns = 0;
    state.max_pts_ns = 0;
    state.origin_set = 1;
    state.last_pts_valid = 1;
    state.max_pts_valid = 1;
    assert(wmp_frame_pacer_plan(&state, 1, 1000, 1000,
                                UINT64_MAX - 50ull, &plan) == -1);
}

static void test_wait_intervals_remain_bounded(void)
{
    const uint64_t now = 70 * NS_PER_S;
    assert(wmp_frame_pacer_bounded_wait_ns(now + 50 * NS_PER_MS, now) ==
           WMP_FRAME_PACING_MAX_WAIT_NS);
    assert(wmp_frame_pacer_bounded_wait_ns(now, now) == 0);
    assert(wmp_frame_pacer_bounded_wait_ns(now - 1, now) == 0);
}

static void test_regressions_and_unknown_duration_fail_open(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    const uint64_t duration = 16666667ull;
    const uint64_t origin = 50 * NS_PER_S;
    assert(wmp_frame_pacer_plan(&state, 1, 0, duration, origin, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, duration / 2, 0,
                                origin + NS_PER_MS, &plan) == 0);
    assert(plan.next.mono_origin_ns == origin + NS_PER_MS);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, duration / 2, duration,
                                origin + 2 * NS_PER_MS, &plan) == 0);
}

static uint64_t test_random_state = 0x4d595df4d0f33173ull;

static uint32_t test_random_u32(void)
{
    test_random_state ^= test_random_state << 13;
    test_random_state ^= test_random_state >> 7;
    test_random_state ^= test_random_state << 17;
    return (uint32_t)(test_random_state >> 16);
}

static void test_randomized_stream_never_waits_more_than_one_frame(void)
{
    static const uint64_t durations[] = {
        6944444ull, 8333333ull, 16666667ull, 33333333ull, 41666667ull
    };
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    uint64_t pts = 0;
    uint64_t now = 80 * NS_PER_S;
    unsigned i;

    for (i = 0; i < 50000; ++i) {
        uint64_t duration = durations[test_random_u32() %
            (sizeof(durations) / sizeof(durations[0]))];
        uint32_t jitter = test_random_u32() % 9u;
        uint32_t queue_depth = 1u + test_random_u32() % 8u;
        int result;

        /* Mostly regular cadence with occasional one-to-eight-frame gaps. */
        pts += duration + (duration / 100ull) * jitter;
        if ((i % 97u) == 0)
            pts += duration * (1u + test_random_u32() % 8u);
        now += test_random_u32() % (uint32_t)(duration * 2ull);

        result = wmp_frame_pacer_plan(&state, 1, pts, duration, now, &plan);
        assert(result >= 0);
        if (result > 0) {
            assert(plan.wait);
            assert(plan.deadline_ns > now);
            assert(plan.deadline_ns - now <= duration);
        }

        /* Model the real consumer: bypass if a backlog exists, otherwise
         * complete the wait at the calculated deadline. */
        if (wmp_frame_pacer_should_wait(result, queue_depth))
            now = plan.deadline_ns;
        state = plan.next;
    }
}

int main(void)
{
    test_first_frame_never_waits();
    test_early_frames_wait_only_until_deadline();
    test_on_time_and_late_frames_are_immediate();
    test_cadence_rounding_jitter_is_not_discontinuity();
    test_discontinuities_never_create_long_waits();
    test_stale_epoch_is_bounded_to_one_frame();
    test_burst_does_not_accumulate_pacing_latency();
    test_bursts_bypass_wait_and_drain();
    test_disabled_pacing_does_not_change_state();
    test_duplicate_and_small_regression_are_immediate();
    test_large_regression_reanchors();
    test_deadline_arithmetic_overflow_fails_open();
    test_wait_intervals_remain_bounded();
    test_regressions_and_unknown_duration_fail_open();
    test_randomized_stream_never_waits_more_than_one_frame();
    puts("frame_pacer_runtime_test: all tests passed");
    return 0;
}
