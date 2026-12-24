'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const start = source.indexOf('function isTvOpusDecodingBroken() {');
const end = source.indexOf('function readStreamingSettingsSnapshot() {', start);
assert.ok(start >= 0 && end > start, 'the Tizen 10 Opus route policy must remain present');

async function migrate(platformVer, mode, stored) {
  const writes = {};
  const context = { platformVer, parseFloat, Promise, console,
    storeData: function(key, value) { writes[key] = value; return Promise.resolve(value); } };
  vm.createContext(context);
  vm.runInContext(source.slice(start, end), context);
  const result = context.migrateTvOpusDecodingMode(mode, stored);
  await new Promise(function(resolve) { setImmediate(resolve); });
  return { result, writes, fallback: context.getDefaultEmssOpusMode() };
}

(async function() {
  let r = await migrate('10.0', 'EMSS_OPUS_HARDWARE', {});
  assert.strictEqual(r.result, 'EMSS_OPUS_SOFTWARE');
  assert.deepStrictEqual(r.writes, { audioPlaybackMode: 'EMSS_OPUS_SOFTWARE', tvOpusModeReviewed: true });
  assert.strictEqual(r.fallback, 'EMSS_OPUS_SOFTWARE');

  r = await migrate('10.0', 'EMSS_OPUS_HARDWARE', { tvOpusModeReviewed: true });
  assert.strictEqual(r.result, 'EMSS_OPUS_HARDWARE', 'a deliberate later choice is preserved');
  assert.deepStrictEqual(r.writes, {});

  r = await migrate('10.0', 'EMSS_DOLBY_HARDWARE', {});
  assert.strictEqual(r.result, 'EMSS_DOLBY_HARDWARE', 'other routes are untouched');
  assert.deepStrictEqual(r.writes, { tvOpusModeReviewed: true });

  for (const version of ['6.0', '9.0', null]) {
    r = await migrate(version, 'EMSS_OPUS_HARDWARE', {});
    assert.strictEqual(r.result, 'EMSS_OPUS_HARDWARE');
    assert.deepStrictEqual(r.writes, {});
    assert.strictEqual(r.fallback, 'EMSS_OPUS_HARDWARE');
  }
  console.log('PASS: Opus is decoded by Moonlight by default on Tizen 10 only');
})().catch(function(error) { console.error(error); process.exit(1); });
