#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TMP_ROOT="$(mktemp -d)"
trap 'rm -rf "$TMP_ROOT"' EXIT

copy_payload_sources() {
  local destination="$1"
  mkdir -p "$destination/platform" "$destination/static/js" "$destination/service"
  cp "$ROOT/wasm/platform/index.js" "$destination/platform/index.js"
  cp "$ROOT/wasm/platform/messages.js" "$destination/platform/messages.js"
  cp "$ROOT/wasm/platform/wmp_transport.js" "$destination/platform/wmp_transport.js"
  cp "$ROOT/wasm/static/js/utils.js" "$destination/static/js/utils.js"
  cp "$ROOT/res/service/service.js" "$destination/service/service.js"
}

assert_absent() {
  local file="$1"
  local marker="$2"
  if grep -Fq "$marker" "$file"; then
    echo "Debug-only marker remains in release output: $marker ($file)" >&2
    exit 1
  fi
}

assert_present() {
  local file="$1"
  local marker="$2"
  if ! grep -Fq "$marker" "$file"; then
    echo "Expected marker is missing: $marker ($file)" >&2
    exit 1
  fi
}

release_root="$TMP_ROOT/release"
copy_payload_sources "$release_root"
bash "$ROOT/tools/minify-web-js.sh" "$release_root" release

assert_absent "$release_root/platform/index.js" '[stream-transition-pacing]'
assert_absent "$release_root/platform/index.js" '[stream-transition-frame-gap]'
assert_absent "$release_root/platform/index.js" '[stream-transition-longtask]'
assert_absent "$release_root/platform/index.js" 'recordStreamTransitionLongTask'
assert_absent "$release_root/platform/messages.js" '[stream/recovery]'
assert_absent "$release_root/platform/messages.js" 'Stream termination diagnostics'
assert_absent "$release_root/platform/messages.js" 'Moonlight is requesting native stream startup'
assert_absent "$release_root/platform/messages.js" 'Local UI audio shutdown barrier passed'
assert_absent "$release_root/platform/wmp_transport.js" 'passive startup log polling'
assert_absent "$release_root/platform/wmp_transport.js" 'final incremental native diagnostic drain'
assert_absent "$release_root/platform/wmp_transport.js" 'function debugLog'
assert_absent "$release_root/platform/wmp_transport.js" 'startup diagnostic log poll failed'
assert_absent "$release_root/static/js/utils.js" 'Host response parsed:'
assert_absent "$release_root/service/service.js" 'preview-service.log'
assert_absent "$release_root/service/service.js" 'Primary log path unavailable'

# Debug builds bypass Terser. Simulate the build-time injection and verify that
# diagnostic instrumentation is still present in the preserved source files.
debug_root="$TMP_ROOT/debug"
copy_payload_sources "$debug_root"
sed -i 's/var DEBUG_MODE = false;/var DEBUG_MODE = true;/' "$debug_root/platform/index.js"
sed -i 's/var DEBUG_MODE = false;/var DEBUG_MODE = true;/' "$debug_root/service/service.js"
bash "$ROOT/tools/minify-web-js.sh" "$debug_root" debug

assert_present "$debug_root/platform/index.js" '[stream-transition-pacing]'
assert_present "$debug_root/platform/messages.js" '[stream/recovery]'
assert_present "$debug_root/platform/wmp_transport.js" 'passive startup log polling'
assert_present "$debug_root/static/js/utils.js" 'Host response parsed:'
assert_present "$debug_root/service/service.js" 'preview-service.log'

# Functional behavior and native protocol fields must survive release stripping.
assert_present "$release_root/platform/wmp_transport.js" 'runExperimentalFlushTest'
assert_present "$release_root/platform/wmp_transport.js" 'debugMode'
assert_present "$release_root/platform/messages.js" 'Starting native video playback service...'
assert_present "$release_root/service/service.js" 'Service started.'

echo "JavaScript release/debug instrumentation minification checks passed."
