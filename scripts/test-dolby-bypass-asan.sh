#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREFIX="${FFMPEG_TEST_PREFIX:-$ROOT/.cache/surround-upmix-ffmpeg}"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

# The test-only macro must not leak into production build scripts/workflows.
if grep -R -n --include='*.sh' --include='*.yml' --include='*.yaml' \
    'MOONLIGHT_UPMIX_TESTING' "$ROOT/scripts" "$ROOT/.github/workflows" |
    grep -v 'scripts/test-dolby-bypass-asan.sh'; then
    echo "MOONLIGHT_UPMIX_TESTING leaked into a non-test build script/workflow." >&2
    exit 1
fi

pkg-config --exists opus libavfilter libavcodec libavutil libswresample || {
    echo "FFmpeg 9.0.2 host build is required; run scripts/test-surround-upmix.sh first." >&2
    exit 1
}

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/dolby-bypass-asan.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT
TEST_BINARY="$WORK_DIR/dolby_pcm_bypass_equivalence_test"

c++ -std=c++17 -O1 -g -Wall -Wextra -DMOONLIGHT_UPMIX_TESTING -DEXPECT_NO_STEADY_COPY \
    -fsanitize=address,leak -fno-omit-frame-pointer \
    -I"$ROOT/moonlight-common-c/src" \
    -I"$ROOT/wmp/engine/mlclient" \
    -I"$PREFIX/include" \
    "$ROOT/tests/dolby_pcm_bypass_equivalence_test.cpp" \
    -o "$TEST_BINARY" \
    $(PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
      pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --cflags --libs opus) \
    -lm -pthread -fsanitize=address,leak

ASAN_OPTIONS="detect_leaks=1:halt_on_error=1" \
LSAN_OPTIONS="exitcode=23:report_objects=1" \
"$TEST_BINARY"

# Exercise the real C ar_decodePlay() callback path against the native C ABI.
# The WMP harness is compiled as C; the production transcoder is compiled as C++.
cc -std=c99 -O1 -g -Wall -Wextra -Wno-unused-function -pthread \
    -DMOONLIGHT_REAL_TRANSCODER -DMOONLIGHT_UPMIX_TESTING \
    -I"$ROOT/moonlight-common-c/src" \
    -I"$ROOT/wmp/engine/mlclient" \
    -I"$ROOT/wmp/service/src" \
    -I"$ROOT/opus/include" \
    -I"$PREFIX/include" \
    -fsanitize=address,leak -fno-omit-frame-pointer \
    -c "$ROOT/wmp/tests/wmp_audio_passthrough_test.c" \
    -o "$WORK_DIR/wmp-ar-decodeplay-harness.o"

c++ -std=c++17 -O1 -g -Wall -Wextra -DMOONLIGHT_UPMIX_TESTING \
    -I"$ROOT/moonlight-common-c/src" \
    -I"$ROOT/wmp/engine/mlclient" \
    -I"$PREFIX/include" \
    -fsanitize=address,leak -fno-omit-frame-pointer \
    -c "$ROOT/wmp/engine/mlclient/opus_eac3_transcoder.cpp" \
    -o "$WORK_DIR/opus-eac3-transcoder.o"

c++ "$WORK_DIR/wmp-ar-decodeplay-harness.o" "$WORK_DIR/opus-eac3-transcoder.o" \
    -o "$WORK_DIR/wmp-ar-decodeplay-harness" \
    $(PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
      pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --cflags --libs opus) \
    -lm -pthread -fsanitize=address,leak

ASAN_OPTIONS="detect_leaks=1:halt_on_error=1" \
LSAN_OPTIONS="exitcode=23:report_objects=1" \
"$WORK_DIR/wmp-ar-decodeplay-harness"
