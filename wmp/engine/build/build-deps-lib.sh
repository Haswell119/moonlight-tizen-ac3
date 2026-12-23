#!/usr/bin/env bash
# Build the native engine dependencies twice, with no cross-platform object,
# header or static-library reuse. The legacy build remains at OUT and the
# Tizen 10 build is isolated at OUT-tizen10.
set -euo pipefail

MLT=${MLT:?set MLT}
DEPS=${DEPS:?set DEPS}
BPD=${BPD:?set BPD}
OUT=${OUT:-./deps-build}
HERE=$(cd "$(dirname "$0")" && pwd)
CRYPTO_CACHE_ROOT="${WMP_CRYPTO_CACHE_ROOT:-$BPD}"
mkdir -p "$CRYPTO_CACHE_ROOT"

echo "========== Fetch pinned OpenSSL and cURL source revisions =========="
if [[ ! -s "$BPD/openssl111/Configure" || ! -x "$BPD/curl759/buildconf" ]]; then
  OUT="$BPD" bash "$HERE/fetch-backport-deps.sh"
fi

echo "========== Build legacy Tizen dependencies =========="
WMP_BUILD_TARGET=legacy \
WMP_MAX_GLIBC_VERSION=2.24 \
WMP_CRYPTO_PREFIX="$CRYPTO_CACHE_ROOT/arm-static" \
MLT="$MLT" DEPS="$DEPS" BPD="$BPD" OUT="$OUT" \
bash "$HERE/build-deps-lib-target.sh"

echo "========== Prepare isolated Tizen 10 dependency inputs =========="
T10_ENV="${WMP_TIZEN10_ENV:-/home/tizen/.wmp-tizen10-env}"
test -s "$T10_ENV" || { echo "Missing Tizen 10 toolchain environment: $T10_ENV" >&2; exit 1; }
# The same immutable source revisions are rebuilt sequentially for Tizen 10 below.
source "$T10_ENV"
T10_CC="${WMP_TIZEN10_CC:?Tizen 10 compiler missing from environment}"
T10_SYSROOT="${WMP_TIZEN10_SYSROOT:?Tizen 10 sysroot missing from environment}"
T10_BIN="$(dirname "$T10_CC")"
T10_PREFIX="$(basename "$T10_CC")"
T10_PREFIX="${T10_PREFIX%gcc}"
for tool in g++ ar nm objdump ranlib; do
  test -x "$T10_BIN/${T10_PREFIX}$tool" || {
    echo "Missing Tizen 10 tool: $T10_BIN/${T10_PREFIX}$tool" >&2
    exit 1
  }
done
test -s "$T10_SYSROOT/usr/include/stdio.h"

echo "========== Build Tizen 10 dependencies with GCC 14.2 =========="
WMP_BUILD_TARGET=tizen10 \
WMP_MAX_GLIBC_VERSION=2.40 \
WMP_ARM_TOOLCHAIN_DIR="$T10_BIN" \
WMP_ARM_CC="$T10_CC" \
WMP_ARM_CXX="$T10_BIN/${T10_PREFIX}g++" \
WMP_ARM_AR="$T10_BIN/${T10_PREFIX}ar" \
WMP_ARM_NM="$T10_BIN/${T10_PREFIX}nm" \
WMP_ARM_RANLIB="$T10_BIN/${T10_PREFIX}ranlib" \
WMP_ARM_OBJDUMP="$T10_BIN/${T10_PREFIX}objdump" \
WMP_ARM_CROSS_PREFIX="$T10_BIN/$T10_PREFIX" \
WMP_ARM_SYSROOT="$T10_SYSROOT" \
WMP_ARM_HOST="$("$T10_CC" -dumpmachine)" \
WMP_CRYPTO_PREFIX="$CRYPTO_CACHE_ROOT/arm-static-tizen10" \
MLT="$MLT" DEPS="$DEPS" BPD="$BPD" OUT="${OUT}-tizen10" \
bash "$HERE/build-deps-lib-target.sh"

echo "Legacy dependency objects: $OUT"
echo "Tizen 10 dependency objects: ${OUT}-tizen10"
echo "Legacy crypto prefix: $CRYPTO_CACHE_ROOT/arm-static"
echo "Tizen 10 crypto prefix: $CRYPTO_CACHE_ROOT/arm-static-tizen10"
