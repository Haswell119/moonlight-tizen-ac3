#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"
SOURCE="$ROOT/wmp/tests/wmp_frame_pacer_test.c"
COMMON=(
  -std=c99
  -Wall -Wextra -Werror
  -I"$ROOT/wmp/engine/mlclient"
)

build_and_run() {
  local name="$1"
  shift
  echo "::group::Build frame-pacer helper tests ($name)"
  "$CC" "${COMMON[@]}" "$@" "$SOURCE" -o "$TMP/frame-pacer-helper-test"
  echo "::endgroup::"
  "$TMP/frame-pacer-helper-test"
}

# The helper is a pure calculation; thread-sanitizer and the old virtual-clock
# player harness are inapplicable because ESPlus no longer exposes that API.
build_and_run normal
build_and_run address-sanitizer -fsanitize=address -fno-omit-frame-pointer
build_and_run undefined-behavior-sanitizer -fsanitize=undefined -fno-omit-frame-pointer
