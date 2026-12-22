#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEPS="${WMP_DEPS:-/opt/wmp-tizen-deps}"
TOOL_BIN="${WMP_ARM_TOOLCHAIN_DIR:-$DEPS/toolchain/data/tools/arm-linux-gnueabi-gcc-6.2/bin}"
CROSS_PREFIX="${WMP_ARM_CROSS_PREFIX:-$TOOL_BIN/arm-linux-gnueabi-}"
BUILD_TAG="${FFMPEG_ARM_BUILD_TAG:-tizen50-gcc6.2}"
SYSROOT="${WMP_ARM_SYSROOT:-$DEPS/sysroot}"
SOURCE_DIR="$ROOT/ffmpeg"
WORK_DIR="${FFMPEG_ARM_WORK_DIR:-$ROOT/ffmpeg-arm-build}"
BUILD_SOURCE_DIR="$WORK_DIR/source"
PREFIX="${FFMPEG_ARM_PREFIX:-$ROOT/ffmpeg-arm-install}"
ARCH="-mcpu=cortex-a53 -mfpu=neon-vfpv4 -mfloat-abi=softfp"
OPUS_ARCH="-march=armv7-a -mtune=cortex-a53 -mfpu=neon -mfloat-abi=softfp"
CC="${WMP_ARM_CC:-$TOOL_BIN/arm-linux-gnueabi-gcc}"
CXX="${WMP_ARM_CXX:-$TOOL_BIN/arm-linux-gnueabi-g++}"
AR="${WMP_ARM_AR:-$TOOL_BIN/arm-linux-gnueabi-ar}"
NM="${WMP_ARM_NM:-$TOOL_BIN/arm-linux-gnueabi-nm}"
RANLIB="${WMP_ARM_RANLIB:-$TOOL_BIN/arm-linux-gnueabi-ranlib}"

for tool in "$CC" "$CXX" "$AR" "$NM" "$RANLIB"; do
  test -x "$tool" || { echo "Missing ARM toolchain executable: $tool" >&2; exit 1; }
done
REAL_CC="${WMP_ARM_REAL_CC:-$TOOL_BIN/$(basename "$CC")}"
test -x "$REAL_CC" || REAL_CC="$(readlink -f "$CC")"
COMPILER_SHA256="$(sha256sum "$REAL_CC" | awk '{print $1}')"
COMPILER_VERSION="$("$CC" -dumpfullversion -dumpversion)"
COMPILER_TARGET="$("$CC" -dumpmachine)"
SYSROOT_REAL="$(readlink -f "$SYSROOT")"
LIBC_PATH="$SYSROOT/usr/lib/libc.so.6"
[[ -e "$LIBC_PATH" ]] || LIBC_PATH="$SYSROOT/lib/libc.so.6"
test -e "$LIBC_PATH"
SYSROOT_LIBC_SHA256="$(sha256sum "$LIBC_PATH" | awk '{print $1}')"
OPUS_TREE_SHA="$(git -c safe.directory="$ROOT" -C "$ROOT" rev-parse HEAD:opus)"
EXPECTED_MANIFEST="$(printf '%s\n' \
  "build_tag=$BUILD_TAG" \
  "compiler=$REAL_CC" \
  "compiler_sha256=$COMPILER_SHA256" \
  "compiler_version=$COMPILER_VERSION" \
  "compiler_target=$COMPILER_TARGET" \
  "sysroot=$SYSROOT_REAL" \
  "sysroot_libc_sha256=$SYSROOT_LIBC_SHA256" \
  "opus_tree=$OPUS_TREE_SHA" \
  "arch=$ARCH" \
  "opus_arch=$OPUS_ARCH")"
test -s "$SYSROOT/usr/include/stdio.h"
test -s "$SOURCE_DIR/configure" || {
  echo "Vendored FFmpeg source is missing: $SOURCE_DIR/configure" >&2
  exit 1
}

if [[ -s "$PREFIX/.ffmpeg-version" &&
      "$(cat "$PREFIX/.ffmpeg-version")" == "9.0.2-wmp-ac3-eac3-surround-upmix-libopus:$BUILD_TAG" &&
      -s "$PREFIX/.ffmpeg-build-manifest" &&
      "$(cat "$PREFIX/.ffmpeg-build-manifest")" == "$EXPECTED_MANIFEST" &&
      -s "$PREFIX/lib/libavcodec.a" &&
      -s "$PREFIX/lib/libavutil.a" &&
      -s "$PREFIX/lib/libswresample.a" &&
      -s "$PREFIX/lib/libavfilter.a" &&
      -s "$PREFIX/include/libavcodec/avcodec.h" &&
      -s "$PREFIX/include/libavfilter/avfilter.h" ]]; then
  echo "FFmpeg 9.0.2 ARM32 cache matches the exact compiler, sysroot and source inputs at $PREFIX."
  exit 0
fi

rm -rf "$PREFIX" "$BUILD_SOURCE_DIR"
mkdir -p "$BUILD_SOURCE_DIR" "$PREFIX"
tar -C "$SOURCE_DIR" --exclude='./.git' --exclude='./build' --exclude='./install' \
  --exclude='./build/*' --exclude='./install/*' -cf - . |
  tar -C "$BUILD_SOURCE_DIR" -xf -
cd "$BUILD_SOURCE_DIR"

# Build the vendored libopus as an external static dependency for FFmpeg.
OPUS_PREFIX="$WORK_DIR/libopus-install"
OPUS_SOURCE_DIR="$WORK_DIR/opus-source"
rm -rf "$OPUS_PREFIX" "$OPUS_SOURCE_DIR"
mkdir -p "$OPUS_PREFIX" "$OPUS_SOURCE_DIR"
# Configure a clean, private copy of the tracked Opus sources. The ARM build
# runs as root in CI; keeping Autoconf outputs out of the shared source tree
# prevents them from blocking the later WebAssembly build under the runner UID.
git -c safe.directory="$ROOT" -C "$ROOT" archive --format=tar HEAD opus |
  tar -C "$OPUS_SOURCE_DIR" --strip-components=1 -xf -
test -s "$OPUS_SOURCE_DIR/configure"
cd "$OPUS_SOURCE_DIR"
CC="$CC" AR="$AR" RANLIB="$RANLIB" ./configure \
  --host=arm-linux-gnueabi \
  --prefix="$OPUS_PREFIX" \
  --disable-shared \
  --enable-static \
  --disable-doc \
  --disable-extra-programs \
  CFLAGS="$OPUS_ARCH -O2 -fPIC --sysroot=$SYSROOT" \
  LDFLAGS="--sysroot=$SYSROOT"
make -j2
make install

# FFmpeg's pkg-config probe uses the public Libs field even for this static
# archive. Keep libm there so the probe can resolve libopus math references.
OPUS_PC="$OPUS_PREFIX/lib/pkgconfig/opus.pc"
test -s "$OPUS_PC"
sed -i '/^Libs:/ s/$/ -lm/' "$OPUS_PC"
export PKG_CONFIG_PATH="$OPUS_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
test -s "$OPUS_PREFIX/lib/libopus.a"
test -s "$OPUS_PREFIX/include/opus/opus_multistream.h"
pkg-config --libs opus | tr ' ' '\n' | grep -qx -- '-lm' || {
  echo "libopus pkg-config flags do not include the required -lm dependency." >&2
  exit 1
}

cd "$BUILD_SOURCE_DIR"

./configure \
  --prefix="$PREFIX" \
  --target-os=linux \
  --arch=arm \
  --cpu=cortex-a53 \
  --cross-prefix="$CROSS_PREFIX" \
  --pkg-config=pkg-config \
  --cc="$CC" \
  --cxx="$CXX" \
  --ar="$AR" \
  --nm="$NM" \
  --ranlib="$RANLIB" \
  --sysroot="$SYSROOT" \
  --enable-cross-compile \
  --disable-everything \
  --enable-swresample \
  --enable-decoder=libopus,ac3,eac3 \
  --disable-decoder=opus \
  --enable-libopus \
  --enable-encoder=eac3 \
  --enable-avfilter \
  --enable-filter=abuffer,abuffersink,aresample,pan,surround \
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
  --disable-debug \
  --disable-stripping \
  --enable-static \
  --disable-shared \
  --enable-pic \
  --enable-small \
  --extra-cflags="$ARCH -O2 -fPIC -I$OPUS_PREFIX/include/opus" \
  --extra-cxxflags="$ARCH -O2 -fPIC" \
  --extra-ldflags="$ARCH -L$OPUS_PREFIX/lib"
# Verify that FFmpeg selected the external libopus decoder and excluded its native decoder.
grep -q '^#define CONFIG_LIBOPUS_DECODER 1' config_components.h || {
  echo "FFmpeg did not enable the external libopus decoder." >&2
  exit 1
}
if grep -q '^#define CONFIG_OPUS_DECODER 1' config_components.h; then
  echo "FFmpeg unexpectedly enabled its internal Opus decoder." >&2
  exit 1
fi

make -j2
make install-libs install-headers

test -s "$PREFIX/lib/libavcodec.a"
test -s "$PREFIX/lib/libavutil.a"
test -s "$PREFIX/lib/libswresample.a"
test -s "$PREFIX/lib/libavfilter.a"
test -s "$PREFIX/include/libavcodec/avcodec.h"
test -s "$PREFIX/include/libavfilter/avfilter.h"
printf '%s\n' "9.0.2-wmp-ac3-eac3-surround-upmix-libopus:$BUILD_TAG" > "$PREFIX/.ffmpeg-version"
printf '%s\n' "$EXPECTED_MANIFEST" > "$PREFIX/.ffmpeg-build-manifest"
echo "Built native ARM32 FFmpeg 9.0.2 with libopus/AC-3/E-AC-3 codecs and the libavfilter surround upmixer."
