'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');

function extract(startMarker, endMarker) {
  const start = source.indexOf(startMarker);
  const end = source.indexOf(endMarker, start);
  assert.ok(start >= 0 && end > start, 'Expected source section: ' + startMarker);
  return source.slice(start, end);
}

const helpers = extract(
  'function syncDisabledSwitchAppearance(input) {',
  'var disabledSwitchAppearanceObserver = null;'
) + extract(
  'function setAudioSwitchEnabled(labelSelector, inputSelector, enabled) {',
  'function setAudioSliderEnabled(selector, enabled) {'
) + extract(
  'function updatePerformanceStatsPositionAvailability(enabled) {',
  'function saveHostUsageStats() {'
);

function createClassList(initial) {
  const values = new Set(initial || []);
  return {
    contains(name) { return values.has(name); },
    toggle(name, force) {
      if (force === undefined) force = !values.has(name);
      if (force) values.add(name);
      else values.delete(name);
      return force;
    }
  };
}

function createEnvironment() {
  const calls = [];
  const subOptions = {
    classList: createClassList(),
    attributes: {},
    setAttribute(name, value) { this.attributes[name] = value; }
  };
  const positionButton = {disabled: false, setAttribute(name, value) { this[name] = value; }};
  const opacityButton = {disabled: false, setAttribute(name, value) { this[name] = value; }};
  const opacitySlider = {disabled: false, setAttribute(name, value) { this[name] = value; }};
  const switchWrapper = {classList: createClassList(['mdl-switch'])};
  const hostInput = {
    disabled: true,
    attributes: {},
    classList: createClassList(['mdl-switch__input']),
    parentElement: switchWrapper,
    setAttribute(name, value) { this.attributes[name] = value; }
  };
  const hostLabel = {
    MaterialSwitch: {
      enable() {
        calls.push('enable');
        hostInput.disabled = false;
      },
      disable() {
        calls.push('disable');
        hostInput.disabled = true;
      }
    }
  };

  const elements = {
    selectPerformanceStatsPosition: positionButton,
    selectPerformanceStatsOpacity: opacityButton,
    performanceStatsOpacitySlider: opacitySlider,
    hostUsageStatsSwitch: hostInput
  };

  const context = {
    document: {
      querySelector(selector) {
        assert.strictEqual(selector, '#performanceStatsMenu + .setting-sub-options');
        return subOptions;
      },
      getElementById(id) { return elements[id] || null; }
    },
    $: function(selector) {
      const element = selector === '#hostUsageStatsBtn' ? hostLabel :
        selector === '#hostUsageStatsSwitch' ? hostInput : null;
      return element ? [element] : [];
    }
  };

  vm.createContext(context);
  vm.runInContext(helpers, context, {filename: 'wasm/platform/index.js'});

  return {
    calls,
    context,
    subOptions,
    positionButton,
    opacityButton,
    opacitySlider,
    hostInput,
    switchWrapper
  };
}

const env = createEnvironment();

env.context.updatePerformanceStatsPositionAvailability(true);
assert.deepStrictEqual(env.calls, ['enable'],
  'enabling the parent overlay must call MaterialSwitch.enable() for host metrics');
assert.strictEqual(env.positionButton.disabled, false);
assert.strictEqual(env.opacityButton.disabled, false);
assert.strictEqual(env.opacitySlider.disabled, false);
assert.strictEqual(env.hostInput.disabled, false);
assert.strictEqual(env.hostInput.attributes['aria-disabled'], 'false');
assert.strictEqual(env.switchWrapper.classList.contains('ui-disabled'), false);
assert.strictEqual(env.subOptions.classList.contains('is-disabled'), false);
assert.strictEqual(env.subOptions.attributes['aria-disabled'], 'false');

env.context.updatePerformanceStatsPositionAvailability(false);
assert.deepStrictEqual(env.calls, ['enable', 'disable'],
  'disabling the parent overlay must call MaterialSwitch.disable() for host metrics');
assert.strictEqual(env.positionButton.disabled, true);
assert.strictEqual(env.opacityButton.disabled, true);
assert.strictEqual(env.opacitySlider.disabled, true);
assert.strictEqual(env.hostInput.disabled, true);
assert.strictEqual(env.hostInput.attributes['aria-disabled'], 'true');
assert.strictEqual(env.switchWrapper.classList.contains('ui-disabled'), true);
assert.strictEqual(env.subOptions.classList.contains('is-disabled'), true);
assert.strictEqual(env.subOptions.attributes['aria-disabled'], 'true');

console.log('PASS: host metrics MDL switch follows the performance overlay parent synchronously.');
