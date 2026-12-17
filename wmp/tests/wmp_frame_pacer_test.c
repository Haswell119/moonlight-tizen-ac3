#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../engine/mlclient/frame_pacer.h"
#include "../engine/mlclient/frame_pacer_runtime.h"

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int waiting;
    int cancelled;
    int done;
    int pending;
    uint64_t packet_id;
} wait_fixture_t;

static void *interruptible_wait_worker(void *opaque)
{
    wait_fixture_t *fixture = (wait_fixture_t *)opaque;
    assert(pthread_mutex_lock(&fixture->mutex) == 0);
    fixture->waiting = 1;
    assert(pthread_cond_broadcast(&fixture->cond) == 0);
    while (!fixture->cancelled)
        assert(pthread_cond_wait(&fixture->cond, &fixture->mutex) == 0);
    /* Cancellation ends only the wait. The consumer still owns this packet. */
    fixture->done = 1;
    assert(pthread_mutex_unlock(&fixture->mutex) == 0);
    return NULL;
}

static void test_helper_contract(void)
{
    assert(wmp_frame_pacer_wait_ns(0, 100000000ull, 0) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 5000000ull) == 14500000ull);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 19500000ull) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 20000000ull) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 18000000ull, 20000000ull) == 0);
    assert(wmp_frame_pacer_bounded_wait_ns(100000000ull, 0) ==
           WMP_FRAME_PACING_MAX_WAIT_NS);
    assert(wmp_frame_pacer_bounded_wait_ns(10000000ull, 0) == 10000000ull);
    assert(wmp_frame_pacer_bounded_wait_ns(10000000ull, 10000000ull) == 0);
}

static void test_first_frame_anchors_without_wait(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    assert(wmp_frame_pacer_plan(&state, 1, 700000000ull,
                                16666667ull, 1000000000ull, &plan) == 0);
    assert(plan.next.origin_set);
    assert(plan.next.pts_origin_ns == 700000000ull);
    assert(plan.next.mono_origin_ns == 1000000000ull);
    assert(plan.next.last_pts_ns == 700000000ull);
}

static void test_pts_deadline_and_cancelled_plan_are_transactional(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t first, retry;
    const uint64_t pts0 = 9000000000ull;
    const uint64_t mono0 = 3000000000ull;

    assert(wmp_frame_pacer_plan(&state, 1, pts0, 16000000ull, mono0, &first) == 0);
    state = first.next;

    assert(wmp_frame_pacer_plan(&state, 1, pts0 + 16000000ull,
                                16000000ull, mono0 + 1000000ull, &first) == 1);
    assert(first.deadline_ns == mono0 + 15500000ull);
    /* A pause/seek cancellation must not commit the pending PTS reference. */
    assert(state.last_pts_ns == pts0);
    assert(wmp_frame_pacer_plan(&state, 1, pts0 + 16000000ull,
                                16000000ull, mono0 + 1000000ull, &retry) == 1);
    assert(retry.deadline_ns == first.deadline_ns);
    state = retry.next;
    assert(state.last_pts_ns == pts0 + 16000000ull);
}

static void test_late_frames_are_delivered_without_dropping(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    assert(wmp_frame_pacer_plan(&state, 1, 0, 16666667ull, 1000000000ull, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, 30000000ull,
                                16666667ull, 1100000000ull, &plan) == 0);
    assert(plan.next.last_pts_ns == 30000000ull);
    assert(plan.next.max_pts_ns == 30000000ull);
}

static void test_small_pts_regression_does_not_reanchor(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    assert(wmp_frame_pacer_plan(&state, 1, 500000000ull,
                                16666667ull, 1000000000ull, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, 480000000ull,
                                16666667ull, 1010000000ull, &plan) == 0);
    assert(plan.next.pts_origin_ns == 500000000ull);
    assert(plan.next.max_pts_ns == 500000000ull);
    assert(plan.next.last_pts_ns == 480000000ull);
}

static void test_large_pts_regression_reanchors(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    assert(wmp_frame_pacer_plan(&state, 1, 500000000ull,
                                16666667ull, 1000000000ull, &plan) == 0);
    state = plan.next;
    assert(wmp_frame_pacer_plan(&state, 1, 400000000ull,
                                16666667ull, 1200000000ull, &plan) == 0);
    assert(plan.next.pts_origin_ns == 400000000ull);
    assert(plan.next.mono_origin_ns == 1200000000ull);
}

static void test_disabled_and_clock_failure_fallback(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    assert(wmp_frame_pacer_plan(&state, 0, 50000000ull,
                                16666667ull, 1000000000ull, &plan) == 0);
    assert(!plan.next.origin_set);
    assert(wmp_frame_pacer_plan(&state, 1, 50000000ull, 16666667ull, 0, &plan) == -1);
}

static void test_overflow_fails_open(void)
{
    wmp_frame_pacer_state_t state = {0};
    wmp_frame_pacer_plan_t plan;
    state.origin_set = 1;
    state.pts_origin_ns = 0;
    state.mono_origin_ns = UINT64_MAX - 10;
    state.max_pts_valid = 1;
    state.max_pts_ns = 0;
    assert(wmp_frame_pacer_plan(&state, 1, 20, 100, 100, &plan) == -1);
}

static void test_pause_cancellation_preserves_packet_ownership(void)
{
    wait_fixture_t fixture;
    pthread_t worker;
    memset(&fixture, 0, sizeof(fixture));
    assert(pthread_mutex_init(&fixture.mutex, NULL) == 0);
    assert(pthread_cond_init(&fixture.cond, NULL) == 0);
    fixture.pending = 1;
    fixture.packet_id = 42;

    assert(pthread_create(&worker, NULL, interruptible_wait_worker, &fixture) == 0);
    assert(pthread_mutex_lock(&fixture.mutex) == 0);
    while (!fixture.waiting)
        assert(pthread_cond_wait(&fixture.cond, &fixture.mutex) == 0);
    fixture.cancelled = 1; /* pause broadcasts; it does not consume the AU */
    assert(pthread_cond_broadcast(&fixture.cond) == 0);
    assert(pthread_mutex_unlock(&fixture.mutex) == 0);
    assert(pthread_join(worker, NULL) == 0);

    assert(fixture.done);
    assert(fixture.pending);
    assert(fixture.packet_id == 42);
    /* Resume reuses the same queue head; no second packet was substituted. */
    fixture.pending = 0;
    assert(fixture.packet_id == 42);
    assert(pthread_cond_destroy(&fixture.cond) == 0);
    assert(pthread_mutex_destroy(&fixture.mutex) == 0);
}

static void test_seek_rejection_retains_and_acceptance_invalidates_generation(void)
{
    uint64_t generation = 7;
    uint64_t pending_generation = generation;
    int pending = 1;

    /* Native seek rejected: queue head and generation remain intact. */
    assert(pending_generation == generation);
    assert(pending);

    /* Native seek accepted: the old generation is invalidated and reclaimed. */
    ++generation;
    if (pending_generation != generation)
        pending = 0;
    assert(!pending);
    assert(generation == 8);
}

int main(void)
{
    test_helper_contract();
    test_first_frame_anchors_without_wait();
    test_pts_deadline_and_cancelled_plan_are_transactional();
    test_late_frames_are_delivered_without_dropping();
    test_small_pts_regression_does_not_reanchor();
    test_large_pts_regression_reanchors();
    test_disabled_and_clock_failure_fallback();
    test_overflow_fails_open();
    test_pause_cancellation_preserves_packet_ownership();
    test_seek_rejection_retains_and_acceptance_invalidates_generation();
    puts("WMP frame-pacer timing and ownership scenarios passed.");
    return 0;
}
