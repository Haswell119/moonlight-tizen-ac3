'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const handlerStart = source.indexOf('function resetSurroundUpmixFailureState() {');
const statusStart = source.indexOf('\nfunction getSurroundUpmixStatus() {', handlerStart);
const setterStart = source.indexOf('function setSurroundUpmixEnabled(enabled) {', statusStart);
const stopStart = source.indexOf('\nfunction requestManualStreamStop() {', setterStart);

assert.ok(handlerStart >= 0 && statusStart > handlerStart &&
  setterStart > statusStart && stopStart > setterStart,
  'the upmix failure handler, status reader and setter must remain present');

const upmixFunctions = source.slice(handlerStart, stopStart);
const buttonState = {disabled: false, ariaDisabled: null, label: ''};
const snackbars = [];
const context = {
  surroundUpmixFailed: false,
  surroundUpmixFailureReason: null,
  surroundUpmixFailureDiagnostic: null,
  performanceStatsCollectionRequested: false,
  window: {
    _activeStreamingEngine: 'ESPLUSPLAYER',
    ESPlusPlayerTransport: {
      getSurroundUpmixStatus: function() {
        return Promise.resolve({status: 'ok', payload: {status: 19}});
      }
    }
  },
  t: function(key) { return key; },
  snackbarLog: function(message) { snackbars.push(message); },
  sendKeysMenuOption: function(id, label) { return {id: id, text: label, action: function() {}}; },
  isPerformanceStatsOverlayVisible: function() { return false; },
  togglePerformanceStatsOverlay: function() {},
  console: {error: function() {}},
  $: function(selector) {
    assert.strictEqual(selector, '#streamMenuToggleSurroundUpmix');
    return {
      length: 1,
      prop: function(name, value) { buttonState[name] = value; return this; },
      attr: function(name, value) {
        if (name === 'aria-disabled') buttonState.ariaDisabled = value;
        else buttonState[name] = value;
        return this;
      },
      find: function() {
        return {text: function(value) { buttonState.label = value; }};
      }
    };
  },
  Promise: Promise,
  Number: Number
};

vm.createContext(context);
vm.runInContext(upmixFunctions, context, {filename: 'wasm/platform/index.js'});

function findUpmixOption(status, requestedAudioConfig) {
  var group = context.getStreamMenuOptions(status, requestedAudioConfig).filter(function(item) {
    return item.group === 'upmix';
  })[0];
  return group && group.option;
}

assert.strictEqual(findUpmixOption(3, '51Surround'), undefined,
  'EMSS must never expose the manual surround-upmix control');
context.window._activeStreamingEngine = 'ESPLUSPLAYER';
assert.strictEqual(findUpmixOption(3, 'Stereo'), undefined,
  'WMP must hide the control when only stereo was requested from the host');
assert.strictEqual(findUpmixOption(3, 'Unknown'), undefined,
  'WMP must hide the control when the requested channel layout is unknown');

const availableOption = findUpmixOption(3, '51Surround');
assert.strictEqual(availableOption.disabled, false,
  'a supported and available upmix control starts enabled');

assert.ok(findUpmixOption(3, '71Surround'),
  'WMP must expose the control when 7.1 was requested and upmix is available');

const terminalBitOption = findUpmixOption(19, '51Surround');
assert.strictEqual(terminalBitOption.disabled, true,
  'native status bit 16 makes the control terminal and disabled');
assert.strictEqual(terminalBitOption.text, 'Surround upmix unavailable');

context.handleSurroundUpmixFailure(4);
assert.strictEqual(context.surroundUpmixFailed, true,
  'the event sets terminal state for the current page/session');
assert.strictEqual(context.surroundUpmixFailureReason, 4);
assert.strictEqual(buttonState.disabled, true,
  'an already-open Stream Menu button is disabled immediately');
assert.strictEqual(buttonState.ariaDisabled, 'true');
assert.strictEqual(buttonState.label, 'Surround upmix unavailable');
assert.deepStrictEqual(snackbars, ['Surround upmix failed (4)']);

context.resetSurroundUpmixFailureState();
assert.strictEqual(context.surroundUpmixFailed, false,
  'a new WMP session clears the previous session terminal state');
assert.strictEqual(context.surroundUpmixFailureReason, null);
assert.strictEqual(context.surroundUpmixFailureDiagnostic, null);

context.handleSurroundUpmixFailure(6, 138, -22);
assert.strictEqual(context.surroundUpmixFailureReason, 6);
assert.strictEqual(context.surroundUpmixFailureDiagnostic, '6:138:-22');
assert.strictEqual(snackbars[1], 'Surround upmix failed (6:138:-22)',
  'structured diagnostic must be visible in the snackbar');

context.resetSurroundUpmixFailureState();
context.handleSurroundUpmixFailure(6, 133, -22);
assert.strictEqual(context.surroundUpmixFailureDiagnostic, '6:133:-22');
assert.strictEqual(snackbars[2], 'Surround upmix failed (6:133:-22)',
  'an individual option-set stage is preserved in the snackbar');

context.resetSurroundUpmixFailureState();
context.handleSurroundUpmixFailure(0);
assert.strictEqual(context.surroundUpmixFailureReason, 0,
  'a zero failure reason is retained as a valid numeric reason');
assert.strictEqual(snackbars[3], 'Surround upmix failed',
  'reason zero displays the translated failure message without a numeric suffix');

context.resetSurroundUpmixFailureState();
context.handleSurroundUpmixFailure(7);
assert.strictEqual(snackbars[4], 'Surround upmix failed (7)',
  'a non-zero failure reason remains visible in the translated message');
context.resetSurroundUpmixFailureState();


context.getSurroundUpmixStatus().then(function(status) {
  assert.strictEqual(status & 16, 16,
    'a status response containing bit 16 persists terminal state');
  return context.setSurroundUpmixEnabled(true).then(function() {
    throw new Error('terminal upmix must reject new enable requests');
  }, function(error) {
    assert.ok(/failed for this session/.test(error.message));
  });
}).then(function() {
  console.log('PASS: terminal upmix status, open-menu disablement and request guard');
}).catch(function(error) {
  console.error(error);
  process.exitCode = 1;
});
