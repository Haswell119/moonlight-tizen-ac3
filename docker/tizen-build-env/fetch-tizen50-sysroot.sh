#!/usr/bin/env bash
# Build a minimal Tizen 5.0 ARMv7l sysroot for the legacy WMP engine.
# The GCC 6.2 cross-toolchain is already supplied by the v5 base image.
set -euo pipefail

OUT="$(realpath -m "${1:-/opt/wmp-tizen50-deps}")"
# Tizen 5.0 uses the versioned TIZEN snapshot tree and explicit Base/Unified names.
# The lowercase /snapshots/tizen/5.0-{base,unified} aliases return 404.
SNAP="https://download.tizen.org/snapshots/TIZEN/Tizen-5.0"
BASE="$SNAP/Tizen-5.0-Base/latest/repos/standard/packages/armv7l"
UNIFIED="$SNAP/Tizen-5.0-Unified/latest/repos/standard/packages/armv7l"
mkdir -p "$OUT"/{rpm,sysroot}
declare -A LISTING

pick() {
  local dir="$1" name="$2"
  if [[ -z "${LISTING[$dir]:-}" ]]; then
    LISTING[$dir]="$(curl -fLsS --retry 3 --retry-all-errors "$dir/" |
      grep -oE 'href="[^"]+"' | cut -d'"' -f2 | sed 's/%2B/+/g')"
    if [[ -z "${LISTING[$dir]}" ]]; then
      echo "Unable to read Tizen package index: $dir/" >&2
      return 1
    fi
  fi
  awk -v prefix="$name-" 'index($0, prefix) == 1 && $0 ~ /-[0-9]/ && $0 ~ /[.]armv7l[.]rpm$/' <<<"${LISTING[$dir]}" |
    sort -V | tail -1 || true
}

fetch_extract() {
  local dir="$1" name="$2" file
  file="$(pick "$dir" "$name")"
  if [[ -z "$file" ]]; then
    echo "Required Tizen 5.0 ARM package not found: $name ($dir)" >&2
    return 1
  fi
  local rpm="$OUT/rpm/$file"
  if [[ ! -s "$rpm" ]]; then
    curl -fsS --retry 3 "$dir/$file" -o "$rpm"
  fi
  bsdtar -xf "$rpm" -C "$OUT/sysroot"
  echo "   $file"
}

echo "== Tizen 5.0 Base runtime and development packages"
for package in glibc glibc-devel libgcc libstdc++ libstdc++-devel linux-glibc-devel; do
  fetch_extract "$BASE" "$package"
done

echo "== Tizen 5.0 Unified framework packages"
for package in glib2 glib2-devel gstreamer gstreamer-devel \
               capi-media-audio-io capi-media-audio-io-devel \
               capi-media-player capi-media-player-devel \
               capi-media-tool capi-media-tool-devel \
               message-port message-port-devel; do
  fetch_extract "$UNIFIED" "$package"
done

# RPM extraction does not execute the post-install script that creates asm.
if [[ ! -e "$OUT/sysroot/usr/include/asm" && -e "$OUT/sysroot/usr/include/asm-arm" ]]; then
  ln -s asm-arm "$OUT/sysroot/usr/include/asm"
fi

for required in \
  usr/include/stdio.h \
  usr/include/glib-2.0/glib.h \
  usr/include/gstreamer-1.0/gst/gst.h; do
  if [[ ! -e "$OUT/sysroot/$required" ]]; then
    echo "Missing required Tizen 5.0 sysroot header: $required" >&2
    exit 1
  fi
done

media_header="$(find "$OUT/sysroot/usr/include" -type f -name media_packet.h -print -quit)"
audio_header="$(find "$OUT/sysroot/usr/include" -type f -iname '*audio*io*.h' -print -quit)"
[[ -n "$media_header" ]] || { echo "Missing media_packet.h in Tizen 5.0 sysroot" >&2; exit 1; }
[[ -n "$audio_header" ]] || { echo "Missing CAPI media audio I/O headers in Tizen 5.0 sysroot" >&2; exit 1; }

echo
echo "Tizen 5.0 sysroot: $OUT/sysroot"
du -sh "$OUT/sysroot"
