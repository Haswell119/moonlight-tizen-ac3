#ifndef WMP_FRAME_PACER_RUNTIME_H
#define WMP_FRAME_PACER_RUNTIME_H

#include <stdint.h>
#include "frame_pacer.h"

typedef struct {
    uint64_t pts_origin_ns;
    uint64_t mono_origin_ns;
    uint64_t last_pts_ns;
    uint64_t max_pts_ns;
    int origin_set;
    int last_pts_valid;
    int max_pts_valid;
} wmp_frame_pacer_state_t;

typedef struct {
    wmp_frame_pacer_state_t next;
    uint64_t deadline_ns;
    int wait;
} wmp_frame_pacer_plan_t;

/*
 * Build a pacing plan without mutating the committed state. The caller commits
 * plan.next only after the wait completes or is deliberately bypassed because
 * the transport has accumulated a backlog.
 *
 * A frame may be held only when its calculated deadline is at most one frame
 * duration in the future. Adjacent PTS jumps beyond normal cadence tolerance
 * are treated as discontinuities and re-anchored at now, never as permission
 * to accumulate hundreds of milliseconds of latency. Late frames are always
 * delivered immediately.
 *
 * Return: 1 when a wait is required, 0 for immediate delivery, -1 on invalid
 * input or arithmetic overflow.
 */
static inline int wmp_frame_pacer_plan(
    const wmp_frame_pacer_state_t *state, int enabled,
    uint64_t pts_ns, uint64_t frame_duration_ns, uint64_t now_ns,
    wmp_frame_pacer_plan_t *plan)
{
    uint64_t relative_pts_ns;
    uint64_t deadline_ns;

    if (!state || !plan || !now_ns)
        return -1;

    plan->next = *state;
    plan->deadline_ns = 0;
    plan->wait = 0;

    if (!enabled)
        return 0;

    if (!plan->next.origin_set) {
        plan->next.pts_origin_ns = pts_ns;
        plan->next.mono_origin_ns = now_ns;
        plan->next.last_pts_ns = pts_ns;
        plan->next.max_pts_ns = pts_ns;
        plan->next.origin_set = 1;
        plan->next.last_pts_valid = 1;
        plan->next.max_pts_valid = 1;
        return 0;
    }

    if (plan->next.last_pts_valid && pts_ns == plan->next.last_pts_ns)
        return 0;

    if (plan->next.max_pts_valid && pts_ns < plan->next.max_pts_ns) {
        if (plan->next.max_pts_ns - pts_ns >=
            WMP_FRAME_PACING_REGRESSION_REANCHOR_NS) {
            plan->next.pts_origin_ns = pts_ns;
            plan->next.mono_origin_ns = now_ns;
            plan->next.max_pts_ns = pts_ns;
            plan->next.max_pts_valid = 1;
        } else {
            plan->next.last_pts_ns = pts_ns;
            plan->next.last_pts_valid = 1;
            return 0;
        }
    }

    if (pts_ns < plan->next.pts_origin_ns) {
        plan->next.last_pts_ns = pts_ns;
        plan->next.last_pts_valid = 1;
        return 0;
    }

    relative_pts_ns = pts_ns - plan->next.pts_origin_ns;

    /* Unknown duration or a multi-frame PTS jump must never create a long
     * blocking wait. Compare adjacent source timestamps, not the absolute
     * distance from the pacing origin. Re-anchor at the discontinuity. */
    if (!frame_duration_ns ||
        (plan->next.last_pts_valid && pts_ns > plan->next.last_pts_ns &&
         pts_ns - plan->next.last_pts_ns > frame_duration_ns &&
         pts_ns - plan->next.last_pts_ns - frame_duration_ns >
             frame_duration_ns / 4ull)) {
        plan->next.pts_origin_ns = pts_ns;
        plan->next.mono_origin_ns = now_ns;
        plan->next.last_pts_ns = pts_ns;
        plan->next.max_pts_ns = pts_ns;
        plan->next.last_pts_valid = 1;
        plan->next.max_pts_valid = 1;
        return 0;
    }

    if (UINT64_MAX - plan->next.mono_origin_ns < relative_pts_ns)
        return -1;

    deadline_ns = plan->next.mono_origin_ns + relative_pts_ns;
    if (deadline_ns > WMP_FRAME_PACING_MARGIN_NS)
        deadline_ns -= WMP_FRAME_PACING_MARGIN_NS;
    else
        deadline_ns = 0;

    plan->next.last_pts_ns = pts_ns;
    plan->next.last_pts_valid = 1;
    if (!plan->next.max_pts_valid || pts_ns > plan->next.max_pts_ns) {
        plan->next.max_pts_ns = pts_ns;
        plan->next.max_pts_valid = 1;
    }

    if (deadline_ns <= now_ns)
        return 0;

    /* Never let a stale pacing epoch hold one AU for more than its own
     * nominal frame interval. Re-anchor instead of adding latency. */
    if (deadline_ns - now_ns > frame_duration_ns) {
        plan->next.pts_origin_ns = pts_ns;
        plan->next.mono_origin_ns = now_ns;
        plan->next.last_pts_ns = pts_ns;
        plan->next.max_pts_ns = pts_ns;
        plan->next.last_pts_valid = 1;
        plan->next.max_pts_valid = 1;
        return 0;
    }

    plan->deadline_ns = deadline_ns;
    plan->wait = 1;
    return 1;
}

/* The current queue head is included in depth. Never wait when another frame
 * is already queued behind it: drain backlog instead of adding pacing latency. */
static inline int wmp_frame_pacer_should_wait(int plan_result, uint32_t queue_depth)
{
    return plan_result > 0 && queue_depth == 1;
}

static inline uint64_t wmp_frame_pacer_bounded_wait_ns(
    uint64_t deadline_ns, uint64_t now_ns)
{
    uint64_t wait_ns;
    if (deadline_ns <= now_ns)
        return 0;
    wait_ns = deadline_ns - now_ns;
    return wait_ns > WMP_FRAME_PACING_MAX_WAIT_NS
        ? WMP_FRAME_PACING_MAX_WAIT_NS : wait_ns;
}

#endif
