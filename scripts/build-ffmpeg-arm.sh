#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEPS="${WMP_DEPS:-/opt/wmp-tizen-deps}"
TOOL_BIN="$DEPS/toolchain/data/tools/arm-linux-gnueabi-gcc-6.2/bin"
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
RANLIB="$TOOL_BIN/arm-linux-gnueabi-ranlib"

for tool in "$CC" "$CXX" "$AR" "$NM" "$RANLIB"; do
  test -x "$tool" || { echo "Missing ARM toolchain executable: $tool" >&2; exit 1; }
done
test -s "$DEPS/sysroot/usr/include/stdio.h"
test -s "$SOURCE_DIR/configure" || {
  echo "Vendored FFmpeg source is missing: $SOURCE_DIR/configure" >&2
  exit 1
}

if [[ -s "$PREFIX/.ffmpeg-version" &&
      "$(cat "$PREFIX/.ffmpeg-version")" == "9.0.2-wmp-ac3-eac3-surround-upmix-libopus" &&
      -s "$PREFIX/lib/libavcodec.a" &&
      -s "$PREFIX/lib/libavutil.a" &&
      -s "$PREFIX/lib/libswresample.a" &&
      -s "$PREFIX/lib/libavfilter.a" &&
      -s "$PREFIX/include/libavcodec/avcodec.h" &&
      -s "$PREFIX/include/libavfilter/avfilter.h" ]]; then
  echo "FFmpeg 9.0.2 ARM32 is already installed at $PREFIX."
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
rm -rf "$OPUS_PREFIX"
mkdir -p "$OPUS_PREFIX"
cd "$ROOT/opus"
CC="$CC" AR="$AR" RANLIB="$RANLIB" ./configure \
  --host=arm-linux-gnueabi \
  --prefix="$OPUS_PREFIX" \
  --disable-shared \
  --enable-static \
  --disable-doc \
  --disable-extra-programs \
  CFLAGS="$OPUS_ARCH -O2 -fPIC --sysroot=$DEPS/sysroot" \
  LDFLAGS="--sysroot=$DEPS/sysroot"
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

if ! ./configure \
  --prefix="$PREFIX" \
  --target-os=linux \
  --arch=arm \
  --cpu=cortex-a53 \
  --cross-prefix="$TOOL_BIN/arm-linux-gnueabi-" \
  --cc="$CC" \
  --cxx="$CXX" \
  --ar="$AR" \
  --nm="$NM" \
  --ranlib="$RANLIB" \
  --sysroot="$DEPS/sysroot" \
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
  --extra-ldflags="$ARCH -L$OPUS_PREFIX/lib"; then
  echo "FFmpeg configure failed; collecting the libopus pkg-config diagnostic." >&2
  echo "PKG_CONFIG_PATH=$PKG_CONFIG_PATH" >&2
  echo "pkg-config --exists --print-errors opus:" >&2
  pkg-config --exists --print-errors opus || true
  echo "pkg-config --modversion opus:" >&2
  pkg-config --modversion opus || true
  echo "pkg-config --cflags opus:" >&2
  pkg-config --cflags opus || true
  echo "pkg-config --libs opus:" >&2
  pkg-config --libs opus || true
  for log in ffbuild/config.log config.log; do
    if [[ -s "$log" ]]; then
      echo "===== $log: libopus probe context =====" >&2
      grep -n -A100 -B15 'test_pkg_config libopus' "$log" >&2 || true
      echo "===== $log: libopus-related diagnostics =====" >&2
      grep -n -i -A8 -B8 'opus' "$log" >&2 | tail -n 240 || true
    fi
  done
  exit 1
fi

# Verify that FFmpeg selected the external libopus decoder and excluded its native decoder.
grep -q '^#define CONFIG_LIBOPUS_DECODER 1' config.h || {
  echo "FFmpeg did not enable the external libopus decoder." >&2
  exit 1
}
if grep -q '^#define CONFIG_OPUS_DECODER 1' config.h; then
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
printf '%s\n' "9.0.2-wmp-ac3-eac3-surround-upmix-libopus" > "$PREFIX/.ffmpeg-version"
echo "Built native ARM32 FFmpeg 9.0.2 with libopus/AC-3/E-AC-3 codecs and the libavfilter surround upmixer."
