#!/bin/sh
# Rebuild res/libtzcapturec.so for the TV's 32-bit ARM EABI5 soft-float userland.
set -eu
cd "$(dirname "$0")"
clang --target=armv7a-linux-gnueabi -mfloat-abi=soft -mthumb -O2 -fPIC -shared -nostdlib \
  -fuse-ld=lld -Wl,--hash-style=both -Wl,-soname,libtzcapturec.so -Wl,--build-id=none \
  -o ../res/libtzcapturec.so tzcapturec_stub.c
llvm-objcopy --remove-section=.comment ../res/libtzcapturec.so
readelf -h ../res/libtzcapturec.so | grep -q 'soft-float ABI'
(cd ../res && sha256sum -c ../native/libtzcapturec.so.sha256)
echo "ok: ../res/libtzcapturec.so"
