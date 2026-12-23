#!/bin/sh
# Build libmlengine.so (the position-independent WMP streaming engine).
# ESPlus is resolved at runtime from the TV firmware by wmp_esplus_abi.c;
# it is deliberately not a link-time or packaged dependency.
#
# Env: MLT, DEPS (no spaces), BPD, DEPSBUILD.  (Paths must be space-free: the
# compiler flags are unquoted. Use a space-free symlink to the repo for MLT.)
set -e
MLT=${MLT:?}; DEPS=${DEPS:?}; BPD=${BPD:?}; DEPSBUILD=${DEPSBUILD:?}
HERE=$(cd "$(dirname "$0")" && pwd)
TOOL_BIN=${WMP_ARM_TOOLCHAIN_DIR:-$DEPS/toolchain/data/tools/arm-linux-gnueabi-gcc-6.2/bin}
SYSROOT=${WMP_ARM_SYSROOT:-$DEPS/sysroot}
GCC=${WMP_ARM_CC:-$TOOL_BIN/arm-linux-gnueabi-gcc}
OBJD=${WMP_ARM_OBJDUMP:-$TOOL_BIN/arm-linux-gnueabi-objdump}
NM=${WMP_ARM_NM:-$TOOL_BIN/arm-linux-gnueabi-nm}
AR=${WMP_ARM_AR:-$TOOL_BIN/arm-linux-gnueabi-ar}
GXX=${WMP_ARM_CXX:-$TOOL_BIN/arm-linux-gnueabi-g++}
ENGINE_BASENAME=${WMP_ENGINE_BASENAME:-libmlengine.so}
ENGINE_SONAME=${WMP_ENGINE_SONAME:-$ENGINE_BASENAME}
MAX_GLIBC_VERSION=${WMP_MAX_GLIBC_VERSION:-2.24}
FFMPEG_PREFIX=${FFMPEG_ARM_PREFIX:-$MLT/ffmpeg-arm-install}
C=$MLT/moonlight-common-c
# Match the cache root used by build-deps-lib.sh. Keep BPD as the
# default for direct/manual builds that do not configure a persistent cache.
CRYPTO_CACHE_ROOT="${WMP_CRYPTO_CACHE_ROOT:-$BPD}"
case "$ENGINE_BASENAME" in
  *tizen10*)
    EXPECTED_DEPS_TARGET=tizen10
    DEPSBUILD="${DEPSBUILD}-tizen10"
    CRYPTO_PREFIX="${WMP_CRYPTO_PREFIX:-$CRYPTO_CACHE_ROOT/arm-static-tizen10}"
    ;;
  *)
    EXPECTED_DEPS_TARGET=legacy
    CRYPTO_PREFIX="${WMP_CRYPTO_PREFIX:-$CRYPTO_CACHE_ROOT/arm-static}"
    ;;
esac

# Refuse to link a target engine against dependency objects or archives built
# by another compiler/sysroot. This check is intentionally performed before
# compiling or linking any engine object.
test -s "$DEPSBUILD/.wmp-deps-manifest" || {
  echo "Missing isolated dependency manifest: $DEPSBUILD/.wmp-deps-manifest" >&2
  exit 1
}
TOOL_BIN="${WMP_ARM_TOOLCHAIN_DIR:-$DEPS/toolchain/data/tools/arm-linux-gnueabi-gcc-6.2/bin}"
REAL_GCC="${WMP_ARM_REAL_CC:-$TOOL_BIN/$(basename "$GCC")}"
test -x "$REAL_GCC" || REAL_GCC="$(readlink -f "$GCC")"
COMPILER_SHA256="$(sha256sum "$REAL_GCC" | awk '{print $1}')"
SYSROOT_REAL="$(readlink -f "$SYSROOT")"
LIBC_PATH="$SYSROOT/usr/lib/libc.so.6"
[[ -e "$LIBC_PATH" ]] || LIBC_PATH="$SYSROOT/lib/libc.so.6"
test -e "$LIBC_PATH"
LIBC_SHA256="$(sha256sum "$LIBC_PATH" | awk '{print $1}')"
grep -Fxq "target=$EXPECTED_DEPS_TARGET" "$DEPSBUILD/.wmp-deps-manifest"
grep -Fxq "compiler_sha256=$COMPILER_SHA256" "$DEPSBUILD/.wmp-deps-manifest"
grep -Fxq "machine=$("$GCC" -dumpmachine)" "$DEPSBUILD/.wmp-deps-manifest"
grep -Fxq "sysroot=$SYSROOT_REAL" "$DEPSBUILD/.wmp-deps-manifest"
grep -Fxq "sysroot_libc_sha256=$LIBC_SHA256" "$DEPSBUILD/.wmp-deps-manifest"
grep -Fxq "crypto_prefix=$(readlink -f "$CRYPTO_PREFIX")" "$DEPSBUILD/.wmp-deps-manifest"
grep -Fxq "libcrypto_sha256=$(sha256sum "$CRYPTO_PREFIX/lib/libcrypto.a" | awk '{print $1}')" "$DEPSBUILD/.wmp-deps-manifest"
grep -Fxq "libssl_sha256=$(sha256sum "$CRYPTO_PREFIX/lib/libssl.a" | awk '{print $1}')" "$DEPSBUILD/.wmp-deps-manifest"
grep -Fxq "libcurl_sha256=$(sha256sum "$CRYPTO_PREFIX/lib/libcurl.a" | awk '{print $1}')" "$DEPSBUILD/.wmp-deps-manifest"
echo "Isolated dependency manifest verified: $EXPECTED_DEPS_TARGET"
BUILD_VARIANT=${BUILD_VARIANT:-release}
WMP_MLT_TRACE=${WMP_MLT_TRACE:-false}
case "$BUILD_VARIANT" in
  release) OPT="-O2"; LOPT="-O2"; DBGLIB="-ldl" ;;
  debug)   OPT="-O0 -g"; LOPT="-O0 -g"; DBGLIB="-ldl" ;;
  *) echo "BUILD_VARIANT must be debug or release, got: $BUILD_VARIANT" >&2; exit 1 ;;
esac
if [[ "$WMP_MLT_TRACE" != "true" && "$WMP_MLT_TRACE" != "false" ]]; then
  echo "WMP_MLT_TRACE must be true or false." >&2
  exit 1
fi
if [[ "$BUILD_VARIANT" == "debug" || "$WMP_MLT_TRACE" == "true" ]]; then
  OPT="$OPT -DMLT_TRACE"
  echo "native WMP/ESPlusPlayer trace logging: enabled"
else
  echo "native WMP/ESPlusPlayer trace logging: disabled"
fi
echo "engine variant: $BUILD_VARIANT"
OUT=${OUT:-./engine-build}
case "$OUT" in ""|"/"|".") echo "Unsafe engine output directory: $OUT" >&2; exit 1 ;; esac
rm -rf "$OUT"
mkdir -p "$OUT"
ARCH="-mcpu=cortex-a53 -mfpu=neon-vfpv4 -mfloat-abi=softfp"
FLAGS="--sysroot=$SYSROOT $ARCH $OPT -std=gnu11 -Wall -Wextra -fPIC -DWMP_NUDGE_OBSERVER_ENABLE"
INC="-I$MLT/common -I$C/src -I$OUT -I$HERE -I$MLT/wmp/service/src -I$MLT/libgamestream -I$MLT/opus/include -I$MLT/opus/src -I$MLT/opus/silk -I$MLT/opus/celt -I$MLT/opus/silk/fixed -I$CRYPTO_PREFIX/include"
FFMPEG_INC="-I$FFMPEG_PREFIX/include"
test -s "$FFMPEG_PREFIX/lib/libavcodec.a"
test -s "$FFMPEG_PREFIX/lib/libavutil.a"
test -s "$FFMPEG_PREFIX/lib/libswresample.a"
test -s "$FFMPEG_PREFIX/lib/libavfilter.a"

# The same project-owned network-test algorithm is compiled into both backends.
"$GCC" $FLAGS $INC -c "$MLT/common/network_test.c" -o "$OUT/network_test.o"
"$AR" rcs "$OUT/libnetworktest.a" "$OUT/network_test.o"

for src in client_credentials engine_api engine_ui engine_pad video_esplus audio_opus engine_pulseaudio esplus_player nudge_obs nudge_obs_queue nudge_obs_transport mldiag ctlcrypto; do
  "$GCC" $FLAGS $INC -c "$HERE/$src.c" -o "$OUT/$src.o"
done

"$GXX" --sysroot=$SYSROOT $ARCH $OPT -std=gnu++14 -Wall -Wextra -fPIC -fexceptions -fno-rtti $INC $FFMPEG_INC \
  -c "$HERE/dolby_pcm_decoder.cpp" -o "$OUT/dolby_pcm_decoder.o"

# Compile the native FFmpeg OPUS -> E-AC-3 transcoder.
"$GXX" --sysroot=$SYSROOT $ARCH $OPT -std=gnu++14 -Wall -Wextra -fPIC -fexceptions -fno-rtti $INC $FFMPEG_INC \
  -c "$HERE/opus_eac3_transcoder.cpp" -o "$OUT/opus_eac3_transcoder.o"

# Build the vendored libopus sources for the native ARM engine. Reuse the
# authoritative source list from the top-level CMake target.
mkdir -p "$OUT/opus"
OPUS_FLAGS="$FLAGS -DFIXED_POINT -DOPUS_BUILD -DHAVE_LRINT -DHAVE_LRINTF -DUSE_ALLOCA"
OPUS_OBJECTS=""
for src in $(sed -n '/add_library(opus STATIC/,/^)/p' "$MLT/CMakeLists.txt" | \
             sed -n 's/^[[:space:]]*\(opus\/.*\.c\)$/\1/p'); do
  obj="$OUT/opus/${src#opus/}.o"
  mkdir -p "$(dirname "$obj")"
  "$GCC" $OPUS_FLAGS $INC -c "$MLT/$src" -o "$obj"
  OPUS_OBJECTS="$OPUS_OBJECTS $obj"
done
if [ -z "$OPUS_OBJECTS" ]; then
  echo "ERROR: no vendored libopus sources found in CMakeLists.txt." >&2
  exit 1
fi

"$AR" rcs "$OUT/libopus.a" $OPUS_OBJECTS

# Project-owned, typed ESPlus ABI discovery and ADD/SET adapter layer.
"$GCC" $FLAGS $INC -c "$MLT/wmp/service/src/wmp_esplus_abi.c" -o "$OUT/wmp_esplus_abi.o"
"$GCC" $FLAGS $INC -c "$MLT/wmp/service/src/wmp_esplus_adapter.c" -o "$OUT/wmp_esplus_adapter.o"

# ESPlus and the Ecore windowing stack are provided by the TV firmware
# and resolved with dlopen()/dlsym(); do not add their large firmware-specific
# EFL/Wayland/TBM dependency trees to the build-time sysroot.
"$GCC" --sysroot=$SYSROOT $ARCH $LOPT -shared -Wl,-soname,$ENGINE_SONAME \
  -Wl,--hash-style=both -Wl,--wrap=PltEncryptMessage \
  -o "$OUT/$ENGINE_BASENAME" \
  "$OUT"/client_credentials.o "$OUT"/engine_api.o "$OUT"/engine_ui.o "$OUT"/libnetworktest.a "$OUT"/engine_pad.o "$OUT"/video_esplus.o "$OUT"/audio_opus.o \
  "$OUT"/engine_pulseaudio.o "$OUT"/esplus_player.o "$OUT"/nudge_obs.o "$OUT"/nudge_obs_queue.o "$OUT"/nudge_obs_transport.o "$OUT"/mldiag.o "$OUT"/ctlcrypto.o \
  "$OUT"/wmp_esplus_abi.o "$OUT"/wmp_esplus_adapter.o \
  "$OUT"/dolby_pcm_decoder.o \
  "$OUT"/opus_eac3_transcoder.o \
  "$DEPSBUILD"/obj/*.o "$DEPSBUILD"/gs/*.o \
  -Wl,--allow-shlib-undefined -Wl,--unresolved-symbols=ignore-in-shared-libs \
  -Wl,--exclude-libs,ALL -L"$CRYPTO_PREFIX/lib" \
  -L"$FFMPEG_PREFIX/lib" -lavfilter -lavcodec -lswresample -lavutil \
  "$OUT"/libopus.a \
  -lcurl -lssl -lcrypto -ldl -lpthread -lm -lstdc++ $DBGLIB

# The managed WMP ServiceApplication loads this shared engine image through
# ManualLoader. No native C ServiceApp executable is built or packaged.
echo "built: $(file "$OUT/$ENGINE_BASENAME" | cut -d, -f1-3)"

miss=""
for s in ml_engine_running ml_engine_wait ml_engine_stop \
         ml_engine_make_cert ml_engine_http_init ml_engine_open_url ml_engine_network_test_run ml_engine_network_test_prepare ml_engine_network_test_cancel ml_engine_open_url_with_timeouts ml_engine_pair \
         ml_engine_http_request_context_create ml_engine_http_request_context_cancel \
         ml_engine_http_request_context_reset ml_engine_http_request_context_free ml_engine_open_url_with_context \
         ml_engine_cancel_request ml_engine_reset_cancel_request ml_engine_start_session ml_engine_send_key ml_engine_free \
         ml_engine_set_log_cb ml_engine_get_stats ml_engine_start_session_v2 ml_engine_last_error \
         ml_engine_start_session_config \
         ml_engine_video_ready ml_engine_video_start_completed ml_engine_video_sync_status ml_engine_low_latency_mode_active ml_engine_game_mode_active \
         ml_engine_get_surround_upmix_status ml_engine_get_surround_upmix_failure_code \
          ml_engine_get_surround_upmix_failure_diagnostic \
         ml_engine_set_surround_upmix_enabled \
         ml_engine_set_surround_upmix_callback \
         ml_engine_gamepad_arrival ml_engine_gamepad_state \
         wmp_esplus_probe wmp_esplus_probe_result_name wmp_esplus_family_name wmp_esplus_close; do
  "$NM" -D --defined-only "$OUT/$ENGINE_BASENAME" | awk -v symbol="$s" '$NF == symbol { found=1 } END { exit !found }' || miss="$miss $s"
done
[ -z "$miss" ] && echo "ABI exported: ml_engine_* OK" || { echo "MISSING ABI:$miss"; exit 1; }

# The engine must not acquire a DT_NEEDED edge to the proprietary ESPlus
# library: it is provided by the TV firmware and loaded only by dlopen().
if "$OBJD" -p "$OUT/$ENGINE_BASENAME" | grep -q 'NEEDED.*libesplusplayer'; then
  echo "ERROR: $ENGINE_BASENAME must not link libesplusplayer at build time." >&2
  exit 1
fi
echo "ESPlus runtime loading: no DT_NEEDED dependency on libesplusplayer.so"

max_required=$("$OBJD" -T "$OUT/$ENGINE_BASENAME" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -Vu | tail -1 || true)
max_allowed="GLIBC_$MAX_GLIBC_VERSION"
if [[ -n "$max_required" && "$(printf '%s\n' "$max_required" "$max_allowed" | sort -V | tail -1)" != "$max_allowed" ]]; then
  echo "TOO-NEW glibc requirement: $max_required (maximum allowed: $max_allowed)" >&2
  exit 1
fi
echo "glibc symbol ceiling verified: $max_allowed"

# ManualLoader deliberately supports only this ARM32 dynamic-relocation set.
# Reject a compiler/linker output that the managed loader cannot map safely.
unsupported_relocations=$(readelf -rW "$OUT/$ENGINE_BASENAME" |
  grep -oE 'R_ARM_[A-Z0-9_]+' | sort -u |
  grep -Ev "^(R_ARM_RELATIVE|R_ARM_GLOB_DAT|R_ARM_JUMP_SLOT|R_ARM_ABS32)$" || true)
if [[ -n "$unsupported_relocations" ]]; then
  echo "Unsupported ARM relocations for ManualLoader in $ENGINE_BASENAME: $unsupported_relocations" >&2
  exit 1
fi
if readelf -lW "$OUT/$ENGINE_BASENAME" | grep -Eq '[[:space:]]TLS[[:space:]]'; then
  echo "TLS segments are unsupported by ManualLoader: $ENGINE_BASENAME" >&2
  exit 1
fi
if readelf -d "$OUT/$ENGINE_BASENAME" | grep -q TEXTREL; then
  echo "DT_TEXTREL is unsupported by ManualLoader: $ENGINE_BASENAME" >&2
  exit 1
fi
if ! readelf -d "$OUT/$ENGINE_BASENAME" | grep -q '(HASH)'; then
  echo "DT_HASH is required by ManualLoader: $ENGINE_BASENAME" >&2
  exit 1
fi
if readelf -d "$OUT/$ENGINE_BASENAME" | grep -Eq 'RELR|RELRSZ|RELRENT'; then
  echo "DT_RELR packed relocations are unsupported by ManualLoader: $ENGINE_BASENAME" >&2
  exit 1
fi
if ! readelf -d "$OUT/$ENGINE_BASENAME" | awk -v expected="$ENGINE_SONAME" '
  index($0, "(SONAME)") {
    soname = $0
    sub(/^.*Library soname: \[/, "", soname)
    sub(/\].*$/, "", soname)
    if (soname == expected) found = 1
  }
  END { exit !found }
'; then
  echo "Unexpected or missing DT_SONAME in $ENGINE_BASENAME (expected $ENGINE_SONAME)." >&2
  exit 1
fi
echo "ManualLoader ELF constraints verified for $ENGINE_BASENAME."
