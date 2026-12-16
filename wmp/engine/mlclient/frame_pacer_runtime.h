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
 * plan.next only after the wait completes. A cancelled wait can therefore retry
 * the same queue entry without silently advancing the PTS baseline.
 *
 * Return: 1 when a wait is required, 0 for immediate delivery, -1 on invalid
 * input or arithmetic overflow. Late frames are always delivered immediately.
 */
static inline int wmp_frame_pacer_plan(
    const wmp_frame_pacer_state_t *state, int enabled,
    uint64_t pts_ns, uint64_t now_ns, wmp_frame_pacer_plan_t *plan)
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

    plan->deadline_ns = deadline_ns;
    plan->wait = 1;
    return 1;
}

static inline uint64_t wmp_frame_pacer_bounded_wait_ns(
    uint64_t deadline_ns, uint64_t now_ns)
{
    uint64_t wait_ns;
    if (deadline_ns <= now_ns)
        return 0;
    wait_ns = wmp_frame_pacer_wait_ns(1, deadline_ns, now_ns);
    return wait_ns > WMP_FRAME_PACING_MAX_WAIT_NS
        ? WMP_FRAME_PACING_MAX_WAIT_NS : wait_ns;
}

#endif
