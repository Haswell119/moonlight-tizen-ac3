#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-cc}"
"$CC" -std=c99 -Wall -Wextra -Werror -pedantic \
  "$ROOT/common/network_test.c" \
  "$ROOT/tests/network_test_harness.c" \
  -lm -o "$TMP_DIR/network_test_harness"

"$TMP_DIR/network_test_harness"
