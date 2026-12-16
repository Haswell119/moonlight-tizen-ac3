#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../engine/mlclient/frame_pacer.h"

/*
 * frame_pacer.h retains a small, standalone deadline calculation helper.
 * The former ESPlus player pacing API (generation state, condition-variable
 * waits and cancellation) is no longer part of esplus_player and must not be
 * referenced by this harness.
 */
static void test_frame_pacer_helper_contract(void)
{
    assert(wmp_frame_pacer_wait_ns(0, 100000000ull, 0) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 5000000ull) == 14500000ull);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 19500000ull) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 20000000ull) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 18000000ull, 20000000ull) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 1000000ull, 0) == 500000ull);
}

int main(void)
{
    test_frame_pacer_helper_contract();
    puts("WMP frame-pacer helper scenarios passed.");
    return 0;
}
