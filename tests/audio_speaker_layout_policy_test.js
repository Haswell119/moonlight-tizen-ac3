'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const updateStart = source.indexOf('function updateDolbyAudioAdvancedSettings() {');
const saveStart = source.indexOf('\nfunction saveDolbyChannelLayout() {', updateStart);
const nextStart = source.indexOf('\nfunction refreshAudioPlaybackModeAvailability() {', saveStart);
assert.ok(updateStart >= 0 && saveStart > updateStart && nextStart > saveStart,
  'speaker-layout policy and persistence handlers must remain present');

const policySource = source.slice(updateStart, nextStart);
const stored = [];
const state = {
  visible: false,
  disabled: false,
  classes: {},
  attrs: {},
  selected: null
};

function jquery(selector) {
  if (selector === '#selectDolbyChannelLayout') {
    return {
      prop: function(name, value) {
        if (arguments.length === 1) return state[name];
        state[name] = value;
        return this;
      },
      toggleClass: function(name, enabled) {
        state.classes[name] = enabled;
        return this;
      },
      attr: function(name, value) {
        state.attrs[name] = value;
        return this;
      }
    };
  }
  if (selector === '#dolbyChannelLayoutOption') {
    return {
      toggle: function(visible) {
        state.visible = visible;
        return this;
      },
      is: function() { return state.visible; }
    };
  }
  if (selector === '.dolbyChannelLayoutMenu li[data-value="7_1"]') {
    return {show: function() { return this; }, attr: function() { return this; }};
  }
  if (selector && typeof selector === 'object') {
    return {data: function() { return selector.value; }};
  }
  throw new Error('Unexpected selector in speaker-layout test: ' + selector);
}

const context = {
  configSummarySnapshot: null,
  $: jquery,
  isAudioOutputDisabled: function() { return false; },
  getEffectiveAudioConfiguration: function(preferences) {
    return preferences && preferences.audioConfig || 'Stereo';
  },
  setDolbySelectorValue: function(button, menu, value) {
    assert.strictEqual(button, '#selectDolbyChannelLayout');
    state.selected = value;
  },
  storeData: function(key, value) {
    stored.push([key, value]);
    return Promise.resolve();
  },
  console: {error: function(error) { throw error; }}
};

vm.createContext(context);
vm.runInContext(policySource, context, {filename: 'wasm/platform/index.js'});

function apply(mode, requested, stereoLayout, surroundLayout) {
  state.visible = false;
  state.disabled = false;
  state.classes = {};
  state.attrs = {};
  state.selected = null;
  stored.length = 0;
  context.configSummarySnapshot = {
    audioBackend: 'EMSS',
    audioPlaybackMode: mode,
    preferences: {
      streamingEngine: 'EMSS',
      audioConfig: requested,
      dolbyChannelLayoutStereo: stereoLayout || 'Stereo',
      dolbyChannelLayout51: surroundLayout || 'Surround'
    }
  };
  context.updateDolbyAudioAdvancedSettings();
  return context.configSummarySnapshot;
}

[
  'EMSS_OPUS_HARDWARE',
  'EMSS_OPUS_HARDWARE_FALLBACK',
  'EMSS_OPUS_TV',
  'EMSS_DOLBY_HARDWARE',
  'EMSS_DOLBY_HARDWARE_FALLBACK',
  'EMSS_DOLBY_TV'
].forEach(function(mode) {
  const snapshot = apply(mode, 'Stereo', 'Surround');
  assert.strictEqual(snapshot.preferences.dolbyChannelLayoutStereo, 'Stereo',
    mode + ' must persist Stereo when only two host channels were requested');
  assert.strictEqual(snapshot.dolbyChannelLayout, 'Stereo');
  assert.strictEqual(state.selected, 'Stereo');
  assert.strictEqual(state.disabled, true, mode + ' must disable the speaker-layout selector');
  assert.strictEqual(state.classes['mdl-button--disabled'], true);
  assert.strictEqual(state.attrs['aria-disabled'], 'true');
  assert.deepStrictEqual(stored, [['dolbyChannelLayoutStereo', 'Stereo']]);
});

let snapshot = apply('EMSS_OPUS_SOFTWARE', 'Stereo', 'Surround');
assert.strictEqual(snapshot.preferences.dolbyChannelLayoutStereo, 'Surround',
  'Moonlight software processing must preserve the stereo-layout preference');
assert.strictEqual(state.selected, 'Surround');
assert.strictEqual(state.disabled, false,
  'Moonlight software processing must enable the speaker-layout selector');
assert.strictEqual(state.attrs['aria-disabled'], 'false');

snapshot = apply('EMSS_OPUS_HARDWARE', '51Surround', 'Surround', '7_1');
assert.strictEqual(snapshot.preferences.dolbyChannelLayout51, '7_1',
  'multichannel host requests must retain their selected speaker layout');
assert.strictEqual(state.selected, '7_1');
assert.strictEqual(state.disabled, false,
  'hardware processing must not lock layouts for multichannel host requests');

const saveContext = {
  configSummarySnapshot: {
    audioBackend: 'EMSS',
    audioPlaybackMode: 'EMSS_OPUS_SOFTWARE',
    audioConfig: 'Stereo',
    preferences: {
      streamingEngine: 'EMSS',
      audioConfig: 'Stereo',
      dolbyChannelLayoutStereo: 'Stereo',
      dolbyChannelLayout51: 'Back'
    }
  },
  $: jquery,
  getEffectiveAudioConfiguration: context.getEffectiveAudioConfiguration,
  setDolbySelectorValue: context.setDolbySelectorValue,
  storeData: context.storeData,
  isAudioOutputDisabled: function() { return false; }
};
state.visible = true;
state.disabled = false;
const saveVm = vm.createContext(saveContext);
vm.runInContext(policySource, saveVm, {filename: 'wasm/platform/index.js'});
saveVm.updateDolbyAudioAdvancedSettings = function() {};
vm.runInContext('saveDolbyChannelLayout.call({value: "Surround"});', saveVm);
assert.strictEqual(saveContext.configSummarySnapshot.preferences.dolbyChannelLayoutStereo, 'Surround',
  'stereo host requests must save the stereo-specific speaker layout');
assert.strictEqual(saveContext.configSummarySnapshot.preferences.dolbyChannelLayout51, 'Back',
  'saving a stereo layout must not overwrite the multichannel preference');
assert.ok(stored.some(function(entry) {
  return entry[0] === 'dolbyChannelLayoutStereo' && entry[1] === 'Surround';
}));

console.log('PASS: EMSS stereo speaker-layout lock, software override and per-channel persistence');
