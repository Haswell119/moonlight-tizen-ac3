#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EMSDK_ROOT="${EMSDK:-/opt/emscripten-release-bundle/emsdk}"
FFMPEG_VERSION="9.0.2-surround-upmix-v3-libopus"
SOURCE_DIR="$ROOT/ffmpeg"
WORK_DIR="${FFMPEG_WORK_DIR:-$ROOT/ffmpeg-build}"
BUILD_SOURCE_DIR="$WORK_DIR/source"
PREFIX="${FFMPEG_ROOT:-$ROOT/ffmpeg-install}"

test -x "$EMSDK_ROOT/emsdk_env.sh" || test -f "$EMSDK_ROOT/emsdk_env.sh"
source "$EMSDK_ROOT/emsdk_env.sh" >/dev/null

if [[ -s "$PREFIX/.ffmpeg-version" &&
      "$(cat "$PREFIX/.ffmpeg-version")" == "$FFMPEG_VERSION" &&
      -s "$PREFIX/lib/libavcodec.a" &&
      -s "$PREFIX/lib/libavutil.a" &&
      -s "$PREFIX/lib/libswresample.a" &&
      -s "$PREFIX/lib/libavfilter.a" &&
      -s "$PREFIX/include/libavcodec/avcodec.h" &&
      -s "$PREFIX/include/libavfilter/avfilter.h" ]]; then
  echo "FFmpeg $FFMPEG_VERSION is already installed at $PREFIX."
  exit 0
fi

# Never mix libraries or headers from different FFmpeg major versions.
rm -rf "$PREFIX"

test -s "$SOURCE_DIR/configure" || {
  echo "Vendored FFmpeg source is missing: $SOURCE_DIR/configure" >&2
  exit 1
}

rm -rf "$BUILD_SOURCE_DIR"
mkdir -p "$BUILD_SOURCE_DIR" "$PREFIX"

# Compile a clean working copy so the pinned upstream submodule remains pristine.
tar -C "$SOURCE_DIR" \
  --exclude='./.git' --exclude='./build' --exclude='./install' \
  --exclude='./build/*' --exclude='./install/*' \
  -cf - . | tar -C "$BUILD_SOURCE_DIR" -xf -

cd "$BUILD_SOURCE_DIR"

# Build the vendored libopus as an external static dependency for FFmpeg.
OPUS_PREFIX="$WORK_DIR/libopus-install"
OPUS_SOURCE_DIR="$WORK_DIR/opus-source"
rm -rf "$OPUS_PREFIX" "$OPUS_SOURCE_DIR"
mkdir -p "$OPUS_PREFIX" "$OPUS_SOURCE_DIR"
# Use a private copy so Autoconf outputs never leak into the shared source tree.
git -C "$ROOT" archive --format=tar HEAD opus |
  tar -C "$OPUS_SOURCE_DIR" --strip-components=1 -xf -
test -s "$OPUS_SOURCE_DIR/configure"
cd "$OPUS_SOURCE_DIR"
emconfigure ./configure \
  --host=wasm32-unknown-emscripten \
  --prefix="$OPUS_PREFIX" \
  --disable-shared \
  --enable-static \
  --disable-doc \
  --disable-extra-programs \
  --disable-intrinsics \
  CFLAGS="-O3 -flto"
emmake make -j2
emmake make install
export PKG_CONFIG_PATH="$OPUS_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
test -s "$OPUS_PREFIX/lib/libopus.a"
test -s "$OPUS_PREFIX/include/opus/opus_multistream.h"

cd "$BUILD_SOURCE_DIR"

# Temporary diagnostics: verify that FFmpeg's exact pkg-config lookup can see
# the freshly installed WebAssembly libopus before running FFmpeg configure.
echo "=== libopus pkg-config diagnostics ==="
echo "PKG_CONFIG_PATH=${PKG_CONFIG_PATH-<unset>}"
echo "PKG_CONFIG_LIBDIR=${PKG_CONFIG_LIBDIR-<unset>}"
echo "PKG_CONFIG_SYSROOT_DIR=${PKG_CONFIG_SYSROOT_DIR-<unset>}"
echo "pkg-config executable: $(command -v pkg-config || true)"
echo "opus.pc: $OPUS_PREFIX/lib/pkgconfig/opus.pc"
ls -l "$OPUS_PREFIX/lib/pkgconfig/opus.pc"
echo "--- pkg-config search path ---"
pkg-config --variable pc_path pkg-config || true
echo "--- pkg-config opus version ---"
pkg-config --modversion opus || true
echo "--- pkg-config opus cflags ---"
pkg-config --cflags opus || true
echo "--- pkg-config opus libs ---"
pkg-config --libs opus || true
echo "--- FFmpeg's required libopus symbol/header check ---"
pkg-config --exists --print-errors opus
echo "pkg-config opus check exit code: $?"
echo "=== end libopus pkg-config diagnostics ==="

emconfigure ./configure \
  --prefix="$PREFIX" \
  --target-os=none \
  --arch=wasm32 \
  --enable-cross-compile \
  --cc=emcc \
  --cxx=em++ \
  --ar=emar \
  --ranlib=emranlib \
  --nm=emnm \
  --disable-everything \
  --enable-decoder=libopus,ac3,eac3 \
  --disable-decoder=opus \
  --enable-libopus \
  --enable-encoder=ac3,eac3 \
  --enable-avfilter \
  --enable-filter=abuffer,abuffersink,aresample,surround \
  --disable-programs \
  --disable-doc \
  --disable-network \
  --disable-autodetect \
  --disable-avdevice \
  --disable-avformat \
  --disable-swscale \
  --disable-muxers \
  --disable-demuxers \
  --disable-protocols \
  --disable-bsfs \
  --disable-devices \
  --disable-x86asm \
  --disable-asm \
  --disable-inline-asm \
  --disable-debug \
  --disable-stripping \
  --enable-static \
  --disable-shared \
  --enable-small \
  --extra-cflags="-O3 -flto -I$OPUS_PREFIX/include/opus" \
  --extra-ldflags="-O3 -flto -L$OPUS_PREFIX/lib"

# Verify that FFmpeg selected the external libopus decoder and excluded its native decoder.
grep -q '^#define CONFIG_LIBOPUS_DECODER 1' config.h || {
  echo "FFmpeg did not enable the external libopus decoder." >&2
  exit 1
}
if grep -q '^#define CONFIG_OPUS_DECODER 1' config.h; then
  echo "FFmpeg unexpectedly enabled its internal Opus decoder." >&2
  exit 1
fi

emmake make -j2
emmake make install-libs install-headers

test -s "$PREFIX/lib/libavcodec.a"
test -s "$PREFIX/lib/libavutil.a"
test -s "$PREFIX/lib/libswresample.a"
test -s "$PREFIX/lib/libavfilter.a"
test -s "$PREFIX/include/libavcodec/avcodec.h"
test -s "$PREFIX/include/libavfilter/avfilter.h"
printf '%s\n' "$FFMPEG_VERSION" > "$PREFIX/.ffmpeg-version"
echo "Built minimal FFmpeg $FFMPEG_VERSION: libopus/AC-3/E-AC-3 codecs and the libavfilter surround upmixer."
