#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"
COMMON=(
  -std=c11 -Wall -Wextra -Werror -pthread
  -D_POSIX_C_SOURCE=200809L
  -DWMP_ESPLUS_TRANSPORT_TEST
  -DWMP_ESPLUS_PACING_HARNESS
  -ffunction-sections -fdata-sections
  -I"$ROOT/moonlight-common-c/src"
  -I"$ROOT/wmp/engine/mlclient"
  -I"$ROOT/wmp/service/src"
  -I"$ROOT/opus/include"
)
SOURCES=(
  "$ROOT/wmp/tests/wmp_video_transport_test.c"
  "$ROOT/wmp/tests/wmp_video_transport_mocks.c"
  "$ROOT/wmp/tests/wmp_frame_pacer_test_support.c"
  "$ROOT/wmp/engine/mlclient/esplus_player.c"
  "$ROOT/wmp/engine/mlclient/nudge_obs.c"
  "$ROOT/wmp/engine/mlclient/nudge_obs_queue.c"
  "$ROOT/wmp/engine/mlclient/nudge_obs_transport.c"
  "$ROOT/wmp/engine/mlclient/nudge_seek_event.c"
)

build_and_run() {
  local name="$1"
  shift
  echo "::group::Build native video transport test with real ESPlus frame pacer ($name)"
  "$CC" "${COMMON[@]}" "$@" "${SOURCES[@]}" \
    -Wl,--gc-sections -Wl,--no-undefined -Wl,--wrap=clock_gettime -ldl -lm -o "$TMP/wmp-video-transport-test"
  echo "::endgroup::"
  timeout 20s "$TMP/wmp-video-transport-test" seek-accepted
  timeout 20s "$TMP/wmp-video-transport-test" seek-rejected
  timeout 20s "$TMP/wmp-video-transport-test" stop
  timeout 20s "$TMP/wmp-video-transport-test" stale-idr
  timeout 20s "$TMP/wmp-video-transport-test" preroll-gate
  timeout 20s "$TMP/wmp-video-transport-test" preroll-timeout
  timeout 20s "$TMP/wmp-video-transport-test" audio-registration-timeout
  timeout 20s "$TMP/wmp-video-transport-test" prepare-timeout
  timeout 20s "$TMP/wmp-video-transport-test" prepare-callbacks-complete
  timeout 20s "$TMP/wmp-video-transport-test" prepare-missing-video-ready
  timeout 20s "$TMP/wmp-video-transport-test" prepare-missing-done
  timeout 20s "$TMP/wmp-video-transport-test" watchdog-stale-player
  timeout 20s "$TMP/wmp-video-transport-test" watchdog-stale-transport
  timeout 20s "$TMP/wmp-video-transport-test" watchdog-close-submit
  timeout 20s "$TMP/wmp-video-transport-test" watchdog-prepare-inflight
  timeout 20s "$TMP/wmp-video-transport-test" transport-pacing-lifecycle
  timeout 20s "$TMP/wmp-video-transport-test" transport-pacing-sync-gate
  timeout 20s "$TMP/wmp-video-transport-test" transport-pacing-clock-fallback
  timeout 20s "$TMP/wmp-video-transport-test" burst-pool-recovery
}

build_and_run normal
build_and_run address-sanitizer -fsanitize=address -fno-omit-frame-pointer
build_and_run undefined-behavior-sanitizer -fsanitize=undefined -fno-omit-frame-pointer
build_and_run thread-sanitizer -fsanitize=thread -fno-omit-frame-pointer
