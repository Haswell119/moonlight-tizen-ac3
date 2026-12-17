'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const localeDirectory = path.join(__dirname, '../wasm/static/locales');
const localeFiles = fs.readdirSync(localeDirectory)
  .filter(function(file) { return /^[a-z]{2}-[A-Z]{2}\.json$/.test(file); })
  .sort();

assert.ok(localeFiles.length > 0, 'locale directory must contain language JSON files');

const requiredKeys = [
  'Surround upmix failed',
  'Surround upmix unavailable'
];

localeFiles.forEach(function(file) {
  const locale = JSON.parse(fs.readFileSync(path.join(localeDirectory, file), 'utf8'));
  requiredKeys.forEach(function(key) {
    assert.ok(Object.prototype.hasOwnProperty.call(locale, key),
      file + ' is missing required translation: ' + key);
    assert.strictEqual(typeof locale[key], 'string',
      file + ' has a non-string translation for: ' + key);
    assert.ok(locale[key].length > 0,
      file + ' has an empty translation for: ' + key);
  });
});

console.log('PASS: terminal surround upmix translations present in ' +
  localeFiles.length + ' locale files (' + localeFiles.join(', ') + ')');
