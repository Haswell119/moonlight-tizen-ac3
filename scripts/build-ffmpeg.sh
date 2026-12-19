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

# FFmpeg's pkg-config probe links against the static archive using the public
# Libs field, so include libm there just as in the ARM build.
OPUS_PC="$OPUS_PREFIX/lib/pkgconfig/opus.pc"
test -s "$OPUS_PC"
sed -i '/^Libs:/ s/$/ -lm/' "$OPUS_PC"
export PKG_CONFIG_PATH="$OPUS_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
# emconfigure resets pkg-config paths; use its supported override for custom .pc files.
export EM_PKG_CONFIG_PATH="$OPUS_PREFIX/lib/pkgconfig"
test -s "$OPUS_PREFIX/lib/libopus.a"
pkg-config --libs opus | tr ' ' '\n' | grep -qx -- '-lm' || {
  echo "libopus pkg-config flags do not include the required -lm dependency." >&2
  exit 1
}
test -s "$OPUS_PREFIX/include/opus/opus_multistream.h"

cd "$BUILD_SOURCE_DIR"

# Temporary diagnostics: record the exact environment seen by FFmpeg's pkg-config probe.
REAL_PKG_CONFIG="$(command -v pkg-config)"
PKG_CONFIG_WRAPPER="$WORK_DIR/pkg-config-wrapper"
cat > "$PKG_CONFIG_WRAPPER" <<'PKG_CONFIG_WRAPPER_EOF'
#!/usr/bin/env bash
if [[ " $* " == *" opus "* ]]; then
  {
    echo "=== FFmpeg pkg-config wrapper: opus probe ==="
    printf 'args:'; printf ' <%s>' "$@"; echo
    printf 'PKG_CONFIG_PATH=%q\n' "${PKG_CONFIG_PATH-}"
    printf 'PKG_CONFIG_LIBDIR=%q\n' "${PKG_CONFIG_LIBDIR-}"
    printf 'PKG_CONFIG_SYSROOT_DIR=%q\n' "${PKG_CONFIG_SYSROOT_DIR-}"
    printf 'real_pkg_config=%q\n' "$REAL_PKG_CONFIG"
    echo "--- effective pkg-config search path ---"
    "$REAL_PKG_CONFIG" --variable pc_path pkg-config
    echo "--- direct opus probe in wrapper environment ---"
    "$REAL_PKG_CONFIG" --debug --exists opus
    echo "wrapper_probe_exit=$?"
  } >&2
fi
exec "$REAL_PKG_CONFIG" "$@"
PKG_CONFIG_WRAPPER_EOF
chmod +x "$PKG_CONFIG_WRAPPER"
export REAL_PKG_CONFIG
echo "pkg-config wrapper: $PKG_CONFIG_WRAPPER"
echo "pkg-config executable: $REAL_PKG_CONFIG"
printf 'PKG_CONFIG_PATH before FFmpeg configure: %q\n' "${PKG_CONFIG_PATH-}"

emconfigure ./configure \
  --pkg-config="$PKG_CONFIG_WRAPPER" \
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
  --extra-ldflags="-O3 -flto -L$OPUS_PREFIX/lib" || {
    configure_status=$?
    echo "FFmpeg configure failed; extracting the libopus probe from ffbuild/config.log." >&2
    if [[ -s ffbuild/config.log ]]; then
      grep -n -E -A35 -B10 'opus_multistream|test_pkg_config libopus|ERROR: opus' ffbuild/config.log >&2 || true
      echo "--- Last 120 lines of ffbuild/config.log ---" >&2
      tail -n 120 ffbuild/config.log >&2
    else
      echo "ffbuild/config.log is missing or empty." >&2
    fi
    exit "$configure_status"
  }

# FFmpeg 9.x stores per-component decoder flags in config_components.h.
# Verify that the external libopus decoder is enabled and the native one is excluded.
grep -q '^#define CONFIG_LIBOPUS_DECODER 1' config_components.h || {
  echo "FFmpeg did not enable the external libopus decoder." >&2
  exit 1
}
if grep -q '^#define CONFIG_OPUS_DECODER 1' config_components.h; then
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
