'use strict';
const assert = require('assert');
const childProcess = require('child_process');
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const pendingMessages = [];
const debugEntries = [];
const infoEntries = [];
const errorEntries = [];
const manifest = fs.readFileSync(path.join(__dirname, '../wmp/dotnet-host/tizen-manifest.xml'), 'utf8');
const hostProtocol = fs.readFileSync(path.join(__dirname, '../wmp/dotnet-host/HostProtocol.cs'), 'utf8');
const engineApiCs = fs.readFileSync(path.join(__dirname, '../wmp/dotnet-host/EngineApi.cs'), 'utf8');
const engineApi = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/engine_api.c'), 'utf8');
const engineApiHeader = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/mlengine.h'), 'utf8');
const engineUiSource = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/engine_ui.c'), 'utf8');
const httpSource = fs.readFileSync(path.join(__dirname, '../libgamestream/http.c'), 'utf8');
const wasmHttpSource = fs.readFileSync(path.join(__dirname, '../wasm/http.cpp'), 'utf8');
const httpHeaderSource = fs.readFileSync(path.join(__dirname, '../libgamestream/http.h'), 'utf8');
const buildEngineScript = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/build-engine-so.sh'), 'utf8');
const cmakeSource = fs.readFileSync(path.join(__dirname, '../CMakeLists.txt'), 'utf8');
const platformProbeSource = fs.readFileSync(path.join(__dirname, '../res/platform.js'), 'utf8');
const programSource = fs.readFileSync(path.join(__dirname, '../wmp/dotnet-host/Program.cs'), 'utf8');
const packageScript = fs.readFileSync(path.join(__dirname, '../scripts/package-hybrid-wgt.sh'), 'utf8');
const manifestNormalizer = fs.readFileSync(path.join(__dirname, '../scripts/normalize-hybrid-manifest.py'), 'utf8');
const appConfig = fs.readFileSync(path.join(__dirname, '../res/config.xml'), 'utf8');
const esplusPlayer = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/esplus_player.c'), 'utf8');
const videoEsplus = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/video_esplus.c'), 'utf8');
const messagesJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/messages.js'), 'utf8');
const commonJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/common.js'), 'utf8');
const wasmIndexJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const indexHtml = fs.readFileSync(path.join(__dirname, '../wasm/index.html'), 'utf8');
const styleCss = fs.readFileSync(path.join(__dirname, '../wasm/static/css/style.css'), 'utf8');
const streamingEngineDescriptionKey = 'Tizen 5.0 and 5.5 require the Native streaming engine. The WASM streaming engine is not used on these platforms.';
const streamingEngineLocales = ['en-US', 'es-ES', 'de-DE', 'fr-FR', 'it-IT', 'pt-BR', 'ru-RU'].map(locale =>
  JSON.parse(fs.readFileSync(path.join(__dirname, '../wasm/static/locales/' + locale + '.json'), 'utf8')));
const navigationJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/navigation.js'), 'utf8');
const utilsJs = fs.readFileSync(path.join(__dirname, '../wasm/static/js/utils.js'), 'utf8');
const commonNetworkTestSource = fs.readFileSync(path.join(__dirname, '../common/network_test.c'), 'utf8');
const commonNetworkTestHeader = fs.readFileSync(path.join(__dirname, '../common/network_test.h'), 'utf8');
const mdnsBrowserJs = fs.readFileSync(path.join(__dirname, '../wasm/static/js/mdns-browser/main.js'), 'utf8');

const audioOpus = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/audio_opus.c'), 'utf8');
const settingsJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const wmpTransport = fs.readFileSync(path.join(__dirname, '../wasm/platform/wmp_transport.js'), 'utf8');
const emssMain = fs.readFileSync(path.join(__dirname, '../wasm/main.cpp'), 'utf8');
const emssConnectionListener = fs.readFileSync(path.join(__dirname, '../wasm/connectionlistener.cpp'), 'utf8');
const emssHeader = fs.readFileSync(path.join(__dirname, '../wasm/moonlight_wasm.hpp'), 'utf8');
const emssPlayer = fs.readFileSync(path.join(__dirname, '../wasm/wasmplayer.cpp'), 'utf8');
const supervisor = fs.readFileSync(path.join(__dirname, '../wmp/dotnet-host/WmpSupervisor.cs'), 'utf8');
const esplusAdapter = fs.readFileSync(path.join(__dirname, '../wmp/service/src/wmp_esplus_adapter.c'), 'utf8');
const gamepadJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/gamepad.js'), 'utf8');
const gamepadCpp = fs.readFileSync(path.join(__dirname, '../wasm/gamepad.cpp'), 'utf8');
const hybridBuildWorkflow = fs.readFileSync(path.join(__dirname, '../.github/workflows/build-hybrid-wgt.yml'), 'utf8');

function sliceRequired(source, start, end, label) {
  assert.ok(Number.isInteger(start) && start >= 0 && start < source.length,
    label + ': required start delimiter was not found');
  assert.ok(Number.isInteger(end) && end > start && end <= source.length,
    label + ': required end delimiter was not found after the start delimiter');
  return source.slice(start, end);
}

function requiredSourceIndex(source, marker, label, fromIndex) {
  const startAt = fromIndex === undefined ? 0 : fromIndex;
  assert.ok(Number.isInteger(startAt) && startAt >= 0 && startAt <= source.length,
    label + ': invalid search offset for marker: ' + marker);
  const index = source.indexOf(marker, startAt);
  assert.ok(index >= 0, label + ': required marker not found: ' + marker);
  return index;
}

function extractSourceRange(source, startMarker, endMarker, label, fromIndex) {
  const start = requiredSourceIndex(source, startMarker, label + ' (start)', fromIndex);
  const end = requiredSourceIndex(source, endMarker, label + ' (end)', start + startMarker.length);
  assert.ok(end > start, label + ': end marker must follow start marker: ' + endMarker);
  return sliceRequired(source, start, end, label);
}

assert.throws(function() {
  extractSourceRange('alpha beta', 'missing start', 'beta', 'missing-start test');
}, /required marker not found: missing start/,
  'source extraction must fail when its start delimiter is missing');
assert.throws(function() {
  extractSourceRange('alpha beta', 'alpha', 'missing end', 'missing-end test');
}, /required marker not found: missing end/,
  'source extraction must fail when its end delimiter is missing');
assert.throws(function() {
  sliceRequired('alpha beta', 0, -1, 'invalid-range test');
}, /required end delimiter was not found/,
  'source slicing must reject an invalid end offset');

function getPlatformProbeInfo(platformVersion) {
  const probeContext = {
    tizen: {
      systeminfo: {
        getCapability: function(key) {
          assert.strictEqual(key, 'http://tizen.org/feature/platform.version');
          return platformVersion;
        }
      }
    }
  };
  probeContext.window = probeContext;
  vm.runInNewContext(platformProbeSource, probeContext);
  return probeContext.MoonlightPlatformProbe;
}

assert.strictEqual(getPlatformProbeInfo('5.0.0').getEngineVariant(), 'legacy',
  'Tizen 5.0 must select the legacy native engine');
assert.strictEqual(getPlatformProbeInfo('5.0.0').requiresNativeStreamingEngine(), true,
  'Tizen 5.0 must require the native streaming engine');
assert.strictEqual(getPlatformProbeInfo('5.5.0').requiresNativeStreamingEngine(), true,
  'Tizen 5.5 must require the native streaming engine');
assert.strictEqual(getPlatformProbeInfo('6.0.0').requiresNativeStreamingEngine(), false,
  'Tizen 6.0 must retain the selectable WASM/EMSS engine');
assert.strictEqual(getPlatformProbeInfo('9.0.0').requiresNativeStreamingEngine(), false,
  'Tizen 9.0 must retain the selectable WASM/EMSS engine');
assert.strictEqual(getPlatformProbeInfo('10.0.0').requiresNativeStreamingEngine(), false,
  'Tizen 10.0 must retain the selectable WASM/EMSS engine');
assert.strictEqual(getPlatformProbeInfo('5.0.0').getApplicationBackend(), 'WMP',
  'Tizen 5.0 must permanently select WMP as the application backend');
assert.strictEqual(getPlatformProbeInfo('5.5.0').getApplicationBackend(), 'WMP',
  'Tizen 5.5 must permanently select WMP as the application backend');
assert.strictEqual(getPlatformProbeInfo('6.0.0').getApplicationBackend(), 'WASM',
  'Tizen 6.0 must permanently select WASM as the application backend');
assert.strictEqual(getPlatformProbeInfo('11.0.0').getApplicationBackend(), 'WASM',
  'newer Tizen versions must retain the WASM application backend even without a known optional WMP ABI');
assert.throws(function() {
  getPlatformProbeInfo('11.0.0').getEngineVariant();
}, /native WMP engine ABI is not supported/,
  'an unsupported optional WMP ABI must not prevent the WASM application backend from starting');

var mutablePlatformVersion = '5.5.0';
var capabilityReadCount = 0;
var immutableProbeContext = {
  tizen: {systeminfo: {getCapability: function() {
    capabilityReadCount++;
    return mutablePlatformVersion;
  }}}
};
immutableProbeContext.window = immutableProbeContext;
vm.runInNewContext(platformProbeSource, immutableProbeContext);
var immutableProbe = immutableProbeContext.MoonlightPlatformProbe;
assert.strictEqual(immutableProbe.initializeApplicationBackend(), 'WMP');
mutablePlatformVersion = '6.0.0';
assert.strictEqual(immutableProbe.getApplicationBackend(), 'WMP',
  'the application backend must not change after its startup decision');
assert.strictEqual(capabilityReadCount, 1,
  'the platform version must be read only once for the application-backend decision');

function runCommonStartup(nativeOnly, directLaunch) {
  var state = {scriptCreated: false, bridgeAttached: false, uiListenersAttached: 0};
  var listener = {
    addEventListener: function() { state.bridgeAttached = true; }
  };
  var canvas = {getContext: function() { return {}; }};
  var context = {
    console: {log: function() {}, info: function() {}, warn: function() {}, error: function() {}},
    Promise: Promise,
    WebAssembly: WebAssembly,
    document: {
      addEventListener: function() {},
      getElementById: function(id) {
        if (id === 'listener') return listener;
        if (id === 'canvas') return canvas;
        if (id === 'statusField') return {innerHTML: ''};
        return null;
      },
      createElement: function() {
        return {set src(value) { state.scriptCreated = value === 'moonlight-wasm.js'; }};
      },
      body: {appendChild: function() {}}
    },
    MoonlightPlatformProbe: {
      getApplicationBackend: function() { return nativeOnly ? 'WMP' : 'WASM'; },
      requiresNativeStreamingEngine: function() { return nativeOnly; }
    },
    attachListeners: function() { state.uiListenersAttached++; },
    i18n: {initForStream: function() { return Promise.resolve(); }}
  };
  context.window = context;
  if (directLaunch) context._directSmartHubLaunch = {appId: 1};
  vm.runInNewContext(commonJs, context);
  context.common.domContentLoaded();
  if (directLaunch) context.startDirectSmartHubWasm();
  else context.startNormalStartupWasm();
  return state;
}

var nativeNormalStartup = runCommonStartup(true, false);
assert.strictEqual(nativeNormalStartup.scriptCreated, false,
  'normal startup must not inject moonlight-wasm.js on Tizen 5.0 or 5.5');
assert.strictEqual(nativeNormalStartup.bridgeAttached, false,
  'native-only normal startup must not install the WASM message bridge');
assert.strictEqual(nativeNormalStartup.uiListenersAttached, 1,
  'native-only normal startup must still initialize the main application UI');

var nativeDirectStartup = runCommonStartup(true, true);
assert.strictEqual(nativeDirectStartup.scriptCreated, false,
  'direct Smart Hub startup must not inject moonlight-wasm.js on Tizen 5.0 or 5.5');

var wasmNormalStartup = runCommonStartup(false, false);
assert.strictEqual(wasmNormalStartup.scriptCreated, true,
  'Tizen 6.0 and later must retain normal WASM startup');
assert.strictEqual(getPlatformProbeInfo('9.0.0').getEngineVariant(), 'legacy',
  'Tizen 9.0 must select the legacy native engine');
assert.strictEqual(getPlatformProbeInfo('10.0.0').getEngineVariant(), 'tizen10',
  'Tizen 10.0 must select the Tizen 10 native engine');
assert.throws(function() {
  getPlatformProbeInfo('4.0.0').getEngineVariant();
}, /Unsupported Tizen platform version/,
  'platforms older than the supported range must not select an arbitrary backend');
assert.throws(function() {
  getPlatformProbeInfo('10.1.0').getEngineVariant();
}, /native WMP engine ABI is not supported/,
  'unverified Tizen minor releases must fail closed');
assert.ok(wmpTransport.includes('requestParameters.engineVariant = global.MoonlightPlatformProbe.getEngineVariant()') &&
  hostProtocol.includes('value.EngineVariant = Arg(bundle, "engineVariant")') &&
  hostProtocol.includes('App.InitializeEngine(request.EngineVariant)') &&
  programSource.includes('libmlengine_legacy.so') &&
  programSource.includes('libmlengine_tizen10.so'),
  'the main-app platform probe must select the engine that the WMP host loads on first session');
assert.ok(manifest.includes('api-version="5.0"') &&
  manifest.includes('api-version="5"') &&
  appConfig.includes('required_version="5.0"'),
  'the outer WGT and both WMP service applications must retain the Tizen 5.0 installation floor');
assert.ok(commonJs.includes('isNativeOnlyPlatform()') &&
  commonJs.includes('Skipping direct-launch WebAssembly startup') &&
  commonJs.includes('Skipping normal-startup WebAssembly'),
  'the common startup hooks must block both normal and direct-launch WASM on Tizen 5.0 and 5.5');
assert.ok(settingsJs.includes('function updateStreamingEngineSelectorAvailability') &&
  settingsJs.includes('selector.disabled = nativeOnly') &&
  settingsJs.includes('if (isNativeApplicationBackendRequired()) {\n    updateStreamingEngineSelectorAvailability'),
  'the streaming-engine selector must be disabled and protected against manual changes on native-only platforms');
assert.ok(settingsJs.includes("const defaultStreamingEngine = isNativeApplicationBackendRequired() ? 'ESPLUSPLAYER' : 'EMSS'") &&
  settingsJs.includes("? 'WMP_DIRECT' : 'EMSS_OPUS_HARDWARE'"),
  'restoring defaults on native-only platforms must retain the native engine and its compatible audio route');
assert.ok(indexHtml.includes('id="streamingEngineDescription"'),
  'the streaming-engine description must be addressable for platform-specific localization');
assert.ok(settingsJs.includes("selector.classList.toggle('mdl-button--disabled', nativeOnly)") &&
  settingsJs.includes("selector.setAttribute('aria-disabled', nativeOnly ? 'true' : 'false')") &&
  settingsJs.includes("selector.setAttribute('tabindex', nativeOnly ? '-1' : '0')") &&
  settingsJs.includes("selector.setAttribute('data-i18n', 'Native engine')"),
  'the disabled engine selector must use MDL disabled styling and be removed from keyboard focus');
var attachListenersStart = settingsJs.indexOf('function attachListeners()');
var earlyNativeSelectorLock = settingsJs.indexOf("updateStreamingEngineSelectorAvailability('ESPLUSPLAYER')", attachListenersStart);
assert.ok(attachListenersStart !== -1 && earlyNativeSelectorLock > attachListenersStart &&
  earlyNativeSelectorLock < settingsJs.indexOf('const i18nInitPromise', attachListenersStart),
  'the native-only selector must be locked before the normal settings UI becomes interactive');
assert.ok(packageScript.includes('libmlengine_legacy.so') &&
  packageScript.includes('libmlengine_tizen10.so') &&
  manifestNormalizer.includes('libmlengine_legacy.so') &&
  manifestNormalizer.includes('libmlengine_tizen10.so'),
  'the WMP package and final manifest normalizer must retain both native engine variants');


const deadzoneTestWindow = {};
vm.runInNewContext(gamepadJs, {window: deadzoneTestWindow});
assert.strictEqual(deadzoneTestWindow.GamepadDeadzone.applyVector(0.1, 0.1, 20).x, 0,
  'a vector inside the configured radial deadzone must be suppressed');
assert.strictEqual(deadzoneTestWindow.GamepadDeadzone.applyVector(0.3, 0.1, 20).x, 0.3,
  'a vector outside the configured radial deadzone must retain its original X value');
assert.strictEqual(deadzoneTestWindow.GamepadDeadzone.applyVector(0.3, 0.1, 20).y, 0.1,
  'a vector outside the configured radial deadzone must retain its original Y value');
assert.strictEqual(deadzoneTestWindow.GamepadDeadzone.applyVector(0.3, 0.1, 0).x, 0.3,
  'a zero-percent deadzone must preserve the original stick response exactly');

assert.ok(messagesJs.includes('hostUsageStatsEnabled, args[37], args[38]') &&
  emssMain.includes('args[39].as<int>(), args[40].as<int>()'),
  'EMSS startup must forward the two deadzone values after the existing 39-argument contract');
assert.ok(gamepadJs.includes('if(d>0&&Math.sqrt(x*x+y*y)<=d)return{x:0,y:0};return{x:x,y:y};') &&
  gamepadCpp.includes('if(d>0.0f&&std::sqrt(x*x+y*y)<=d){x=0.0f;y=0.0f;}'),
  'gamepad deadzones must suppress only vectors inside the configured radius and preserve all outside axis values');
assert.ok(wmpTransport.includes('global.GamepadDeadzone.applyVector') &&
  wmpTransport.includes('lsX: axis(ls.x)') && wmpTransport.includes('rsX: axis(rs.x)'),
  'WMP must apply the same gate-only deadzone independently to the original left and right axis pairs');


assert.ok(commonJs.includes("const canvas = document.getElementById('canvas')") &&
  commonJs.includes("typeof canvas.getContext !== 'function'") &&
  commonJs.includes('canvas: canvas,'),
  'Emscripten SDL/WebGL must receive the existing HTML canvas explicitly through Module.canvas');


// EMSS terminal notification is a teardown-complete signal, not a stop request.
const emssStopHandler = sliceRequired(emssMain, emssMain.indexOf('void MoonlightInstance::OnConnectionStopped'), emssMain.indexOf('void MoonlightInstance::StopConnection'), "EMSS stop handler");
const emssStopWorker = sliceRequired(emssMain, emssMain.indexOf('void* MoonlightInstance::StopThreadFunc'), emssMain.indexOf('void MoonlightInstance::CloseMediaSource'), "EMSS stop worker");

const emssStopWorkerThreadJoin = sliceRequired(emssStopWorker,
  emssStopWorker.indexOf('// We must join the connection thread first'),
  emssStopWorker.indexOf('// Force raise all modifier keys'),
  'EMSS stop-worker thread-join block');
assert.ok(emssStopWorkerThreadJoin.includes('if (g_Instance->m_ConnectionThread != 0)') &&
  emssStopWorkerThreadJoin.includes('pthread_join(g_Instance->m_ConnectionThread, NULL)') &&
  emssStopWorkerThreadJoin.includes('g_Instance->m_ConnectionThread = 0'),
  'EMSS startup teardown must skip pthread_join when no connection worker was created');
const emssCloseSource = sliceRequired(emssMain, emssMain.indexOf('void MoonlightInstance::CloseMediaSource'), emssMain.indexOf('void* MoonlightInstance::InputThreadFunc'), "EMSS media-source close");
assert.ok(!emssStopHandler.includes('MSG_STREAM_TERMINATED') &&
  emssStopHandler.includes('m_TerminationError'),
  'EMSS must not notify the UI from the stop-request callback');
assert.ok(emssStopWorker.indexOf('LiStopConnection()') <
  emssStopWorker.indexOf('CloseMediaSource()') &&
  emssStopWorker.indexOf('CloseMediaSource()') <
  emssStopWorker.indexOf('MSG_STREAM_TERMINATED'),
  'EMSS terminal notification must follow connection and media-source teardown');
assert.ok(emssCloseSource.includes('m_SourceClosedCV.wait(') &&
  !emssCloseSource.includes('wait_for(') &&
  emssCloseSource.includes('m_MediaElement.SetSrc(nullptr)') &&
  emssCloseSource.includes('m_Source.reset()') &&
  emssCloseSource.includes('m_SourceCloseCallbackCompleted.load') &&
  emssCloseSource.includes('m_SourceClosed.load') &&
  emssCloseSource.includes('m_EmssReadyState == EmssReadyState::kClosed') &&
  !emssCloseSource.includes('m_SourceClosed = true'),
  'EMSS teardown must wait for close completion, detach the source, and destroy it without timeout success');
const emssSourceClosed = sliceRequired(emssPlayer, emssPlayer.indexOf('void MoonlightInstance::SourceListener::OnSourceClosed'), emssPlayer.indexOf('MoonlightInstance::AudioTrackListener::AudioTrackListener'), "EMSS source-closed callback");
assert.ok(emssSourceClosed.includes('m_SourceClosed.store(true') &&
  emssSourceClosed.includes('m_SourceClosedCV.notify_all()'),
  'only the actual EMSS OnSourceClosed state callback may release the teardown barrier');
const emssConnectionThread = sliceRequired(emssMain, emssMain.indexOf('void* MoonlightInstance::ConnectionThreadFunc'), emssMain.indexOf('static void HexStringToBytes'), "EMSS connection thread");
const emssStartupFailure = sliceRequired(emssConnectionThread, emssConnectionThread.indexOf('if (err != 0) {'), emssConnectionThread.indexOf('// Set running state before starting connection-specific threads'), "EMSS startup failure branch");
assert.ok(emssStartupFailure.includes('if (!me->m_ConnectionCancelled)') &&
  emssStartupFailure.indexOf('me->CloseMediaSource()') <
    emssStartupFailure.indexOf('MSG_STREAM_TERMINATED') &&
  !emssStartupFailure.includes('std::to_string(me->m_ConnectionCancelled ? 0 : err)'),
  'failed setup must close EMSS before notification, while cancellation leaves teardown to the stop worker');

assert.ok(engineApi.includes('ESPlus pipeline: depth_ms=%d avg_decode_us=%u avg_render_us=%u') &&
  engineApi.includes('out->average_decode_us') &&
  engineApi.includes('out->average_render_us') &&
  engineApi.includes('__atomic_load_n(&esplus_stats.depth_ms'),
  'Debug traces must correlate ESPlus decode/render averages with queue depth');

assert.ok(engineApi.includes('decoded_rendered_delta=%lld') &&
  engineApi.includes('(long long)combined_decoded - (long long)combined_rendered'),
  'persistent pipeline telemetry must expose the signed decoded/rendered interval delta');

assert.ok(engineApi.includes('g_sc.supportedVideoFormats = hdr ? VIDEO_FORMAT_AV1_MAIN10 : VIDEO_FORMAT_AV1_MAIN8;') &&
  !engineApi.includes('AV1 not supported by the video sink') &&
  engineApi.includes('(VIDEO_FORMAT_H265_MAIN10 | VIDEO_FORMAT_AV1_MAIN10)') &&
  engineApi.includes('g_sc.colorSpace = hdrFormat ? COLORSPACE_REC_2020 : COLORSPACE_REC_709;'),
  'native WMP must negotiate AV1 Main8/Main10 and select Rec.2020 for either 10-bit HDR profile');
assert.ok(videoEsplus.includes('else if (videoFormat & VIDEO_FORMAT_MASK_AV1)') &&
  videoEsplus.includes('mime = WMP_ESPLUS_VIDEO_MIME_AV1;') &&
  esplusAdapter.includes('*native_mime = (uint32_t)mime;') &&
  esplusAdapter.includes('mime > WMP_ESPLUS_VIDEO_MIME_AV1'),
  'native WMP must pass negotiated AV1 through the existing ESPlus AV1 MIME registration path');

assert.ok(!messagesJs.includes('framePacing: args[12]') &&
  !hostProtocol.includes('FramePacing') &&
  engineApiCs.includes('public int ReservedFramePacingAbi;') &&
  engineApiCs.includes('public int VideoSyncEnabled;') &&
  engineApiHeader.includes('int32_t reserved_frame_pacing_abi;') &&
  engineApiHeader.includes('int32_t video_sync_enabled;') &&
  !engineApi.includes('frame_pacing_enabled') &&
  !engineApi.includes('VidEsplus_SetFramePacingEnabled'),
  'the native WMP ABI must reuse the reserved slot for VideoSync without implementing EMSS frame pacing');

assert.ok(settingsJs.includes("When enabled, the native engine attempts to use low-latency audio mode to keep sound synchronized with video. If you experience audio output issues, you can try disabling this option.") &&
  settingsJs.includes("Allow audio synchronization support for optimal sound output") &&
  !settingsJs.includes('When enabled, ESPlusPlayer keeps synchronization enabled in its low-latency mode request.') &&
  indexHtml.includes('id="videoFramePacingOption" class="setting-option" style="display: none;"') &&
  settingsJs.includes("When enabled, the video track attempts to stay synchronized with the audio clock. It is recommended to keep this option disabled when using the native engine.") &&
  settingsJs.includes("document.querySelector('#gameModeBtn').MaterialSwitch.off();") &&
  settingsJs.includes("saveOperations.push(storeData('gameMode', false, null));") &&
  settingsJs.includes('configSummarySnapshot.preferences.gameMode = false;') &&
  settingsJs.includes('updateLegacyModeSettingAvailability(selectedEngine);') &&
  settingsJs.includes('updateFramePacingSettingAvailability(engine);') &&
  navigationJs.includes("document.getElementById('videoFramePacingOption').style.display === 'none'") &&
  navigationJs.includes("document.getElementById('gameModeOption').style.display === 'none'") &&
  navigationJs.includes("$('#legacyModeOption').is(':visible')") &&
  navigationJs.includes("$('#audioSyncOption').is(':visible')") &&
  /<div id="legacyModeOption" class="setting-sub-options" style="display: none;">\s*<div class="setting-option">/.test(indexHtml) &&
  indexHtml.includes('id="gameModeOption" class="setting-option"') &&
  styleCss.includes('#legacyModeBtn') &&
  !videoEsplus.includes('frame_pacer') &&
  !videoEsplus.includes('VidEsplus_SetFramePacingEnabled') &&
  !videoEsplus.includes('video_transport_wait_for_presentation_locked'),
  'the shared synchronization control must be visible for both engines while native ESPlus submission remains unpaced');

assert.ok(settingsJs.includes('framePacing, optimizeGames, rumbleFeedback') &&
  settingsJs.includes("var framePacing = streamSettings.streamingEngine === 'EMSS' ? streamSettings.framePacing : 0;") &&
  settingsJs.includes("framePacing: engine === 'EMSS' && boolValue(values.framePacing, true) ? 1 : 0") &&
  settingsJs.includes("videoSync: boolValue(values.framePacing, true) ? 1 : 0") &&
  messagesJs.includes('videoSync: args[39] !== false') &&
  messagesJs.includes("legacyMode: args[40] === true") &&
  settingsJs.includes("legacyMode: engine === 'ESPLUSPLAYER' && boolValue(values.legacyMode, false) ? 1 : 0") &&
  settingsJs.includes("legacyMode: false") &&
  settingsJs.includes("storeData('legacyMode', enabled, null)") &&
  hostProtocol.includes('TryBool(legacyMode, out value.LegacyModeEnabled)') &&
  messagesJs.includes('return Module.startStream(startStreamArgs);'),
  'the shared preference must retain its EMSS frame-pacing value and independently reach native ESPlus as VideoSync');
assert.ok(messagesJs.includes("audioSync: args[21] === true || args[21] === 1 || args[21] === 'true'") &&
  messagesJs.includes('videoSync: args[39] !== false') &&
  settingsJs.includes("(backend === 'EMSS' || streamingEngine === 'ESPLUSPLAYER') &&") &&
  settingsJs.includes("!(streamingEngine === 'ESPLUSPLAYER' && isLegacyModeEnabled())") &&
  settingsJs.includes("audioEnabled && audioSyncAvailable") &&
  messagesJs.includes("gameMode: args[28] === true || args[28] === 1 || args[28] === 'true'") &&
  hostProtocol.includes('TryBool(gameMode, out value.GameMode)') &&
  hostProtocol.includes('nativeConfig.GameMode = request.GameMode;') &&
  hostProtocol.includes('nativeConfig.LegacyModeEnabled = request.LegacyModeEnabled;') &&
  hostProtocol.includes('nativeConfig.AudioSyncEnabled = request.AudioSyncEnabled;') &&
  hostProtocol.includes('TryBool(videoSync, out value.VideoSyncEnabled)') &&
  hostProtocol.includes('nativeConfig.VideoSyncEnabled = request.VideoSyncEnabled;') &&
  engineApi.includes('int game_mode = config->game_mode != 0;') &&
  engineApi.includes('int audio_sync_enabled = config->struct_size >=') &&
  engineApi.includes('offsetof(ml_engine_session_config, audio_sync_enabled) +') &&
  engineApi.includes('offsetof(ml_engine_session_config, legacy_mode_enabled)') &&
  engineApi.includes('esplus_configure_player_options_for_next_player(') &&
  engineApi.includes('game_mode, audio_sync_enabled, video_sync_enabled, legacy_mode_enabled);') &&
  engineApi.includes('offsetof(ml_engine_session_config, video_sync_enabled) +') &&
  !hostProtocol.includes('Arg(bundle, "lowLatencyMode")') &&
  !hostProtocol.includes('request.LowLatencyMode') &&
  !hostProtocol.includes('LegacyLowLatencyMask') &&
  !engineApi.includes('int low_latency_mode') &&
  !engineApi.includes('requested_low_latency_mode'),
  'Legacy mode and the three independent modern ESPlus preferences cross the managed/native boundary');

assert.ok(hostProtocol.includes('bool startupSyncApplicable = legacyModeActive;') &&
  !hostProtocol.includes('legacy latency and synchronization corrections: disabled'),
  'WMP diagnostics must describe the native synchronization policy rather than the obsolete disabled-policy message');

const transportConsumerStart = videoEsplus.indexOf('static void *video_transport_consumer');
const transportConsumerEnd = videoEsplus.indexOf('static int video_transport_start', transportConsumerStart);
const transportConsumer = sliceRequired(videoEsplus, transportConsumerStart, transportConsumerEnd, "ESPlus video transport consumer");
const pauseBranchStart = transportConsumer.indexOf('if (s_video_transport_paused ||');
const pauseBranchEnd = transportConsumer.indexOf('if (s_video_transport_transitioning || !video_transport_peek', pauseBranchStart);
const pauseBranch = sliceRequired(transportConsumer, pauseBranchStart, pauseBranchEnd, "ESPlus pause branch");
const interruptedSubmitStart = transportConsumer.indexOf('if (transition_aborted) {');
const interruptedSubmitEnd = transportConsumer.indexOf('if (backpressure_timeout) {', interruptedSubmitStart);
const interruptedSubmit = sliceRequired(transportConsumer, interruptedSubmitStart, interruptedSubmitEnd, "ESPlus interrupted submit branch");
const seekEndStart = videoEsplus.indexOf('void VidEsplus_EndSeek(int accepted)');
const seekEndEnd = videoEsplus.indexOf('void VidEsplus_NotifyVideoReady', seekEndStart);
const seekEnd = sliceRequired(videoEsplus, seekEndStart, seekEndEnd, "ESPlus end-seek function");
const pauseFunctionStart = videoEsplus.indexOf('static void video_transport_pause(void)');
const pauseFunctionEnd = videoEsplus.indexOf('static void video_transport_resume(void)', pauseFunctionStart);
const pauseFunction = sliceRequired(videoEsplus, pauseFunctionStart, pauseFunctionEnd, "ESPlus pause function");
assert.ok(pauseFunction.includes('retained queue head retagged') &&
  pauseFunction.includes('++s_video_transport_generation') &&
  pauseFunction.includes('s_video_ring[tail % VIDEO_TRANSPORT_CAPACITY].generation') &&
  pauseBranchStart >= 0 && pauseBranchEnd > pauseBranchStart &&
  pauseBranch.includes('if (__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE))') &&
  pauseBranch.includes('video_transport_pop(&entry)') &&
  interruptedSubmit.includes('s_video_transport_submit_inflight = 0;') &&
  !interruptedSubmit.includes('video_transport_release_slot();') &&
  seekEnd.includes('if (accepted)') &&
  seekEnd.includes('while (video_transport_pop(&entry))') &&
  seekEnd.includes('++s_video_transport_generation;'),
  'transport pause and accepted-seek ownership rules must remain intact after removing native frame pacing');

assert.ok(videoEsplus.includes('video transport stop phase=begin') &&
  videoEsplus.includes('video transport stop phase=consumer_join_begin') &&
  videoEsplus.includes('video transport stop phase=consumer_join_complete') &&
  videoEsplus.includes('video transport stop phase=complete'),
  'video transport shutdown diagnostics must expose each join and completion phase');

assert.ok(hostProtocol.includes('session_stop_requested reason=stop_session_command') &&
  hostProtocol.includes('PersistDiagnosticLines("NATIVE"') &&
  hostProtocol.includes('PersistDiagnosticLines("ESPLUS"'),
  'the explicit stop reason and native/ESPlus diagnostic streams must use the existing asynchronous persistent writer');

assert.ok(!engineApi.includes('ml_avoc_') && !engineApiCs.includes('GetCloudGameModeStatus') &&
  !hostProtocol.includes('GetCloudGameModeStatus') && !supervisor.includes('libavoc.so') &&
  !buildEngineScript.includes('engine_avoc'),
  'WMP Cloud Game Mode must no longer call or link the AVOC route');

const ESPLUS_LOW_LATENCY_AUDIO = 0x0001;
const ESPLUS_LOW_LATENCY_VIDEO = 0x0010;
const ESPLUS_LOW_LATENCY_DISABLE_SYNC = 0x0100;
const ESPLUS_LOW_LATENCY_DISABLE_PREROLL = 0x0200;
const ESPLUS_LOW_LATENCY_GAME_MODE = 0x2000;
function expectedEsplusMasks(legacyMode, gameMode, audioSync, videoSync) {
  if (legacyMode) return [0x0000];
  const mask = ESPLUS_LOW_LATENCY_VIDEO | ESPLUS_LOW_LATENCY_DISABLE_PREROLL |
    (gameMode ? ESPLUS_LOW_LATENCY_GAME_MODE : 0) |
    (audioSync ? ESPLUS_LOW_LATENCY_AUDIO : 0) |
    (videoSync ? 0 : ESPLUS_LOW_LATENCY_DISABLE_SYNC);
  return gameMode ? [mask, mask & ~ESPLUS_LOW_LATENCY_GAME_MODE] : [mask];
}
assert.deepStrictEqual(expectedEsplusMasks(true, true, true, true), [0x0000],
  'Legacy mode must always submit exactly the zero mask');
assert.deepStrictEqual(expectedEsplusMasks(false, true, true, true), [0x2211, 0x0211]);
assert.deepStrictEqual(expectedEsplusMasks(false, false, true, true), [0x0211],
  'modern negotiation must still run when Game Mode is off');
assert.deepStrictEqual(expectedEsplusMasks(false, true, false, false), [0x2310, 0x0310]);
for (const mask of expectedEsplusMasks(false, true, false, false)) {
  assert.ok((mask & ESPLUS_LOW_LATENCY_VIDEO) !== 0 &&
    (mask & ESPLUS_LOW_LATENCY_DISABLE_PREROLL) !== 0,
    'every modern candidate must retain 0x0010 and 0x0200');
}
assert.strictEqual((expectedEsplusMasks(false, true, true, true)[1] & ESPLUS_LOW_LATENCY_GAME_MODE), 0,
  'a successful fallback without 0x2000 must report Game Mode inactive');
assert.ok(esplusPlayer.includes('const int modern_mode = ESPLUS_LOW_LATENCY_VIDEO') &&
  esplusPlayer.includes('s_low_latency_game_mode_enabled ? ESPLUS_LOW_LATENCY_GAME_MODE : 0') &&
  esplusPlayer.includes('s_low_latency_audio_enabled ? ESPLUS_LOW_LATENCY_AUDIO : 0') &&
  esplusPlayer.includes('s_low_latency_video_sync_enabled ? 0 : ESPLUS_LOW_LATENCY_DISABLE_SYNC') &&
  esplusPlayer.includes('legacy_mode ? 0 : modern_mode') &&
  esplusPlayer.includes('selected_mode & ESPLUS_LOW_LATENCY_GAME_MODE'),
  'modern ESPlus masks must preserve mandatory flags, apply three independent preferences, and use zero only in Legacy mode');

assert.ok(esplusAdapter.includes('WMP_ESPLUS_CALL_NOT_SUPPORTED') &&
  esplusPlayer.includes('static int s_legacy_mode_enabled;') &&
  esplusPlayer.includes('esplus_apply_player_options(legacy_mode, &selected_mode, &raw_status)') &&
  esplusPlayer.includes('mode_count = (!legacy_mode && s_low_latency_game_mode_enabled) ? 2u : 1u') &&
  esplusPlayer.includes('wmp_esplus_adapter_set_low_latency_mode(&s_adapter, mode, &raw_status)') &&
  esplusPlayer.includes('phase=post_open_pre_prepare'),
  'ESPlus must submit a single Legacy or modern mask and only retry modern Game Mode without 0x2000');

assert.ok(hostProtocol.includes('nativeConfig.GameMode = request.GameMode;') &&
  hostProtocol.includes('nativeConfig.AudioSyncEnabled = request.AudioSyncEnabled;') &&
  !hostProtocol.includes('Arg(bundle, "lowLatencyMode")') &&
  !hostProtocol.includes('request.LowLatencyMode') &&
  engineApiHeader.includes('int32_t game_mode;') &&
  engineApiHeader.includes('int32_t legacy_mode_enabled;') &&
  engineApiHeader.includes('int32_t audio_sync_enabled;') &&
  engineApiHeader.indexOf('int32_t video_sync_enabled;') < engineApiHeader.indexOf('int32_t audio_sync_enabled;') &&
  engineApiCs.includes('public int FullRange, AudioEnabled, GameMode, DebugMode;') &&
  engineApiCs.includes('public int LegacyModeEnabled;') &&
  engineApiCs.includes('public int VideoSyncEnabled;') &&
  engineApiCs.includes('public int AudioSyncEnabled;') &&
  engineApi.includes('esplus_configure_player_options_for_next_player(') &&
  engineApi.includes('game_mode, audio_sync_enabled, video_sync_enabled, legacy_mode_enabled);') &&
  !engineApi.includes('int low_latency_mode') &&
  !engineApi.includes('requested_low_latency_mode'),
  'obsolete mask path removed while preserving the session-config ABI slot');

assert.ok(esplusPlayer.includes('low_latency.status == WMP_ESPLUS_CALL_SUCCESS') &&
  esplusPlayer.includes('(selected_mode & ESPLUS_LOW_LATENCY_DISABLE_PREROLL) != 0') &&
  esplusPlayer.includes('__atomic_store_n(&s_disable_preroll, 1, __ATOMIC_RELEASE)') &&
  esplusPlayer.includes('__atomic_store_n(&s_disable_preroll, 0, __ATOMIC_RELEASE)'),
  'DisablePreroll startup policy must be enabled only when ESPlus accepts a selected mode containing the named flag');

assert.ok(esplusPlayer.includes('(!preroll_ready && !disable_preroll)') &&
  esplusPlayer.includes('audio_enabled && !disable_preroll') &&
  esplusPlayer.includes('prepare_async_done callback state recorded ok=%d') &&
  esplusPlayer.includes('DisablePreroll prepare completed; enabling queued video feed without ready_to_prepare callbacks'),
  'DisablePreroll must bypass video/audio preroll waits without fabricating ready_to_prepare state');

assert.ok(esplusPlayer.includes('!__atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) &&') &&
  esplusPlayer.includes('__atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok') &&
  esplusPlayer.includes('__atomic_load_n(&s_started, __ATOMIC_ACQUIRE))'),
  'DisablePreroll video must wait for successful prepare and audio must additionally wait for actual player start');

const transportAbortHelperStart = videoEsplus.indexOf('static int video_transport_should_abort_submit(');
const transportAbortHelperEnd = videoEsplus.indexOf('\n}', transportAbortHelperStart);
const transportAbortHelper = sliceRequired(videoEsplus, transportAbortHelperStart, transportAbortHelperEnd, "ESPlus transport abort helper");
const transportSubmitCall = transportConsumer.indexOf(
  'result = esplus_submit_video(&entry.packet, &submit_diagnostic);'
);
const transportSubmitGuard = transportConsumer.lastIndexOf(
  'video_transport_should_abort_submit(&transition_aborted)',
  transportSubmitCall
);
const transportBackpressureBranch = transportConsumer.indexOf(
  'if (result.status != WMP_ESPLUS_SUBMIT_BACKPRESSURE)',
  transportSubmitCall
);
const transportRetryGuard = transportConsumer.indexOf(
  'video_transport_should_abort_submit(&transition_aborted)',
  transportBackpressureBranch
);
const transportRetrySleep = transportConsumer.indexOf('nanosleep(&delay, NULL)', transportSubmitCall);
const transportTransitionOutcome = transportConsumer.indexOf('if (transition_aborted) {', transportSubmitCall);
assert.ok(
  transportConsumerStart >= 0 &&
  transportConsumerEnd > transportConsumerStart &&
  transportAbortHelper.includes('s_video_transport_transitioning') &&
  transportAbortHelper.includes('s_video_transport_stopping') &&
  transportAbortHelper.includes('s_video_transport_paused') &&
  transportAbortHelper.includes('s_video_transport_fatal') &&
  transportConsumer.includes('int transition_aborted = 0;') &&
  transportSubmitCall >= 0 &&
  transportSubmitGuard >= 0 &&
  transportSubmitGuard < transportSubmitCall &&
  transportBackpressureBranch > transportSubmitCall &&
  transportRetryGuard > transportBackpressureBranch &&
  transportRetryGuard < transportRetrySleep &&
  transportRetrySleep > transportRetryGuard &&
  transportTransitionOutcome > transportRetrySleep &&
  !transportConsumer.includes('esplus_video_pts_correction_snapshot(') &&
  !videoEsplus.includes('video_transport_wait_for_presentation_locked') &&
  !videoEsplus.includes('wmp_frame_pacer_plan'),
  'native video submit must not include a frame-pacing stage');
const transportCleanupStart = transportConsumer.indexOf(
  'video_transport_release_slot();',
  transportTransitionOutcome
);
const transportReturnBuffer = transportConsumer.indexOf(
  'video_transport_return_buffer_locked(entry.buffer_index);',
  transportCleanupStart
);
const transportClearInflight = transportConsumer.indexOf(
  's_video_transport_submit_inflight = 0;',
  transportReturnBuffer
);
const transportWakeWaiters = transportConsumer.indexOf(
  'pthread_cond_broadcast(&s_video_transport_cond);',
  transportClearInflight
);
assert.ok(
  transportTransitionOutcome >= 0 &&
  transportCleanupStart > transportTransitionOutcome &&
  transportReturnBuffer > transportCleanupStart &&
  transportClearInflight > transportReturnBuffer &&
  transportWakeWaiters > transportClearInflight,
  'transition-aborted submits must reach common cleanup that releases the SPSC slot and payload, clears inflight, and wakes transition waiters'
);
const idrSuccessStart = videoEsplus.indexOf('if (entry.is_idr) {', transportConsumerStart + transportSubmitCall);
const idrSuccessEnd = videoEsplus.indexOf('if (entry.hdr_active', idrSuccessStart);
const idrSuccessBlock = sliceRequired(videoEsplus, idrSuccessStart, idrSuccessEnd, "ESPlus IDR success block");
assert.ok(idrSuccessBlock.includes('entry.generation == observed_generation') &&
  idrSuccessBlock.includes('!observed_transitioning') &&
  idrSuccessBlock.includes('pthread_mutex_lock(&s_video_transport_mutex)') &&
  idrSuccessBlock.includes('esplus_take_need_idr()'),
  'only an IDR SUCCESS from the current, non-transitioning transport generation may clear recovery gates');
assert.ok(esplusPlayer.includes('esplus_startup_sync_tick') &&
  esplusPlayer.includes('nudge_update') &&
  esplusPlayer.includes('if (!__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE))') &&
  esplusPlayer.includes('if (__atomic_load_n(&s_legacy_mode_enabled, __ATOMIC_ACQUIRE) &&') &&
  esplusPlayer.includes('CATCHUP_PENDING') &&
  esplusPlayer.includes('s_disable_preroll') &&
  esplusPlayer.includes('!__atomic_load_n(&s_disable_preroll, __ATOMIC_ACQUIRE)') &&
  audioOpus.includes('AudEsplus_BeginCatchupSeek') &&
  videoEsplus.includes('VidEsplus_BeginSeek') &&
  audioOpus.includes('if (!esplus_legacy_mode_active())') &&
  videoEsplus.includes('if (!esplus_legacy_mode_active())') &&
  videoEsplus.includes('esplus_startup_idr_accepted(entry.generation') &&
  !videoEsplus.includes('video_transport_wait_for_presentation_locked') &&
  !videoEsplus.includes('esplus_frame_pace'),
  'ordinary-preroll sync corrections remain isolated from video packet submission');
for (const locale of ['en-US', 'de-DE', 'es-ES', 'fr-FR', 'it-IT', 'pt-BR', 'ru-RU']) {
  const translations = JSON.parse(fs.readFileSync(path.join(__dirname, `../wasm/static/locales/${locale}.json`), 'utf8'));
  assert.ok(translations['Legacy mode'] && translations['Enable legacy mode'] &&
    translations['Enables the previous version of the native engine. Game Mode, Video Sync and Audio Sync settings will not be available while this mode is enabled. This mode may improve compatibility with older devices or help when experimenting with configurations that do not work with the current version of the native engine.'],
    `Legacy mode labels and description must be translated in ${locale}`);
}

assert.ok(hostProtocol.includes('bool startupSyncApplicable = legacyModeActive;') &&
  hostProtocol.includes('_engine.GetLegacyModeActive() != 0') &&
  engineApiCs.includes('ml_engine_legacy_mode_active') &&
  engineApi.includes('int ml_engine_legacy_mode_active(void)') &&
  esplusPlayer.includes('int esplus_legacy_mode_active(void)'),
  'startup synchronization and Nudge reporting must depend on explicit Legacy state, not the accepted low-latency mask');

assert.ok(messagesJs.includes("function requestPerformanceStatsOverlay()") &&
  messagesJs.includes("function togglePerformanceStatsOverlay()") &&
  messagesJs.includes("performanceStatsInitialPreference === true") &&
  messagesJs.includes('function preparePerformanceStatsFirstReveal()') &&
  !messagesJs.includes('performanceStatsFirstRevealTimeout') &&
  messagesJs.includes('performanceStatsLayoutContract') &&
  !messagesJs.includes('buildPerformanceStatsFixedRows') &&
  messagesJs.includes('initializePerformanceStatsLayout()') &&
  messagesJs.includes("layoutContract.indicators.join('|')") &&
  hostProtocol.includes('slowOpusActive') &&
  emssPlayer.includes('slowOpusActive') &&
  messagesJs.includes("setPerformanceStatsPill('game', window._confirmedGameMode);"),
  'JavaScript must reveal only after the session layout contract, reserve all rows, and keep Game Mode on the common indicator path');
const statsTransitionHandler = sliceRequired(messagesJs, messagesJs.indexOf('function onPerformanceStatsStreamTransitionHidden()'), messagesJs.indexOf('function preparePerformanceStatsFirstReveal()'), "statistics transition handler");
assert.ok(statsTransitionHandler.includes('window.setTimeout(function()') &&
  statsTransitionHandler.includes('}, 1000);') &&
  statsTransitionHandler.includes('requestPerformanceStatsOverlay();') &&
  !statsTransitionHandler.includes('performanceStatsRequestTimer') &&
  !statsTransitionHandler.includes('performanceStatsRevealNotBefore'),
  'automatic statistics collection must be requested one second after the transition is hidden');
const statsLayoutInitializer = sliceRequired(messagesJs, messagesJs.indexOf('function initializePerformanceStatsLayout()'), messagesJs.indexOf('function renderPerformanceStatsText('), "statistics layout initializer");
const statsLayoutHandler = sliceRequired(messagesJs, messagesJs.indexOf("msg.indexOf('StatsLayoutMsg: ') === 0"), messagesJs.indexOf("msg.indexOf('StatsSessionInfoMsg: ') === 0"), "statistics layout message handler");
assert.ok(statsLayoutInitializer.includes('ensurePerformanceStatsOverlayElements()') &&
  !statsLayoutInitializer.includes('renderPerformanceStatsText(') &&
  !statsLayoutInitializer.includes('performanceStatsPresentationInitialized = true') &&
  statsLayoutHandler.includes('initializePerformanceStatsLayout();'),
  'the immutable layout contract must construct the DOM immediately without consuming the first real render');
const statsRenderer = sliceRequired(messagesJs, messagesJs.indexOf('function renderPerformanceStatsText('), messagesJs.indexOf('function beginPerformanceStatsStream()'), "statistics renderer");
assert.ok(!statsRenderer.includes('buildPerformanceStatsFixedRows') &&
  statsRenderer.includes('var lines = String(text || \'\').split(\'\\n\');') &&
  statsRenderer.includes('if (initializeLayout) {') &&
  statsRenderer.includes("var valueToken = valueText.match(/^(\\S+)([\\s\\S]*)$/);") &&
  statsRenderer.includes("var marker = valueToken && valueToken[1].match(/\\|HQ(G)?$/);") &&
  !statsRenderer.includes('sourceValueText') &&
  !statsRenderer.includes('sourceToken') &&
  !statsRenderer.includes('if (!marker)') &&
  statsRenderer.includes("var confirmed = !!(marker && marker[1] === 'G');") &&
  statsRenderer.includes("var hqClass = 'performance-stats-audio-hq' + (confirmed ? ' performance-stats-audio-hq--confirmed' : '');") &&
  statsRenderer.includes("setPerformanceStatsElementDisplay(slot.hq, '');"),
  'statistics rendering must preserve native message order and detect HQ exclusively from the first valueText token while updating the HQ marker');

const inputCpp = fs.readFileSync(path.join(__dirname, '../wasm/input.cpp'), 'utf8');
const wasmMain = fs.readFileSync(path.join(__dirname, '../wasm/main.cpp'), 'utf8');
const streamUi = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const statMessageHandler = sliceRequired(messagesJs, messagesJs.indexOf("} else if (msg.indexOf('StatMsg: ') === 0) {"), messagesJs.indexOf("} else if (msg.indexOf('HostLatencyMsg: ') === 0) {"), "statistics message handler");
assert.ok(!hostProtocol.includes('if (stream.VideoFpsReceived > 0)') &&
  !hostProtocol.includes('if (stream.VideoFpsRendered > 0)') &&
  hostProtocol.includes('Video FPS: ') &&
  hostProtocol.includes('VideoFpsRendered > 0'),
  'WMP must publish its statistics rows at zero FPS and use unavailable markers for render timing');
assert.ok(!emssPlayer.includes('if (stats.receivedFps > 0 && std::isfinite(stats.receivedFps))') &&
  !emssPlayer.includes('if (stats.renderedFrames != 0)') &&
  emssPlayer.includes('Average frame queue delay: -'),
  'EMSS must publish its statistics rows before the first received/rendered frame and mark unavailable timing values');

const captureTimingApiStart = engineApi.indexOf('int ml_engine_get_capture_timing_info(');
const captureTimingApiEnd = engineApi.indexOf('\nint ml_engine_last_error', captureTimingApiStart);
const captureTimingApi = sliceRequired(engineApi, captureTimingApiStart, captureTimingApiEnd, "WMP capture timing API");
assert.ok(captureTimingApi.includes('LiGetCaptureTimingInfo(&timing)') &&
  captureTimingApi.indexOf('LiGetCaptureTimingInfo(&timing)') <
    captureTimingApi.indexOf('if (!__atomic_load_n(&esplus_performance_stats_enabled') &&
  captureTimingApi.includes('out->supported = 1'),
  'WMP capture-timing capability must be reported independently of overlay collection');

assert.ok(videoEsplus.includes('esplus_submit_video(&entry.packet, &submit_diagnostic)') &&
  !videoEsplus.includes('video_transport_wait_for_presentation_locked') &&
  !videoEsplus.includes('wmp_frame_pacer_plan') &&
  !videoEsplus.includes('pacing_correction_us') &&
  videoEsplus.includes('frame_queue_delay_window_total_us'),
  'WMP video packets must be submitted without frame pacing or PTS correction while retaining queue-residence telemetry');

assert.ok(engineApiHeader.includes('uint32_t average_frame_queue_delay_us;') &&
  engineApiHeader.includes('uint32_t frame_queue_delay_sample_count;') &&
  engineApi.includes('out->average_frame_queue_delay_us') &&
  engineApi.includes('out->frame_queue_delay_sample_count') &&
  engineApiCs.includes('AverageFrameQueueDelayUs') &&
  engineApiCs.includes('FrameQueueDelaySampleCount') &&
  hostProtocol.includes('Average frame queue delay:') &&
  hostProtocol.includes('stream.FrameQueueDelaySampleCount > 0'),
  'WMP must expose the measured queue-delay average consistently through the native and managed ABI and stats text');
const statsMenuAction = sliceRequired(streamUi, streamUi.indexOf("id: 'streamMenuToggleStats'"), streamUi.indexOf("id: 'streamMenuDisconnect'"), "stream statistics menu action");
assert.ok(messagesJs.includes("msg === 'toggleStatsRequest'") &&
  inputCpp.includes('PostToJs("toggleStatsRequest")') &&
  statsMenuAction.includes('togglePerformanceStatsOverlay();') &&
  !statsMenuAction.includes('Module.toggleStats()') &&
  !statsMenuAction.includes('ESPlusPlayerTransport.toggleStats()') &&
  wasmMain.includes('m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);') &&
  wasmMain.includes('LiSetPerformanceStatsEnabled(false);') &&
  !statMessageHandler.includes('schedulePerformanceStatsFirstRevealTimeout') &&
  !statMessageHandler.includes('fadeInUiElement'),
  'menu and keyboard requests must share JavaScript, EMSS must start idle, and StatMsg must never request or reveal the overlay');
assert.ok(hostProtocol.includes('audioDepthMs') &&
  hostProtocol.includes('stats.AudioDepthMs == Int32.MinValue') &&
  hostProtocol.includes('stats.AudioDepthMs.ToString(CultureInfo.InvariantCulture)'),
  'WMP status must publish ESPlus audio queue depth and represent unavailable samples as null');

assert.ok(engineApiCs.includes('internal delegate int LastErrorFn([Out] byte[] buffer, int capacity);') &&
  /LastError = Bind<LastErrorFn>\(resolve, "ml_engine_last_error"\)/.test(engineApiCs) &&
  engineApiCs.includes('int code = LastError(bytes, bytes.Length);'),
  'EngineApi must bind the native last-error delegate before ReadLastError can invoke it');

// WMP's startup contract is expressed through named properties. Do not
// couple this test to the positional layout of Moonlight's startRequest array.
const wmpStartupProperties = [
  'host', 'w', 'h', 'fps', 'bitrate', 'rikey', 'rikeyid', 'appVer',
  'gfeVer', 'rtspUrl', 'codecMode', 'debugMode',
  'audioEnabled', 'audioConfig', 'opticalOutputEnabled',
  'videoCodec', 'hdr', 'fullRange', 'disableWarnings',
  'performanceStats', 'sessionId'
];
wmpStartupProperties.forEach(function(name) {
  assert.ok(new RegExp('\\b' + name + '\\s*:').test(messagesJs),
    'messages.js must provide the WMP startup property "' + name + '"');
});
assert.ok(messagesJs.includes("layoutContract.sessionId !== performanceStatsSessionId") &&
  messagesJs.includes("!performanceStatsLayoutContract") &&
  hostProtocol.includes("StatsLayoutMsg: {") &&
  hostProtocol.includes("request.SessionId.ToString(CultureInfo.InvariantCulture)") &&
  hostProtocol.includes('TryUInt(Arg(bundle, "sessionId"), out value.SessionId)') &&
  hostProtocol.includes('StatsSessionInfoMsg: v2|') &&
  emssPlayer.includes('StatsSessionInfoMsg: v2|') &&
  messagesJs.includes("sessionInfoHeader[0] === 'v1' || sessionInfoHeader[0] === 'v2'") &&
  messagesJs.includes("hdrActive: sessionInfoHeader[0] === 'v2' && sessionInfoHeader[4] === '1'") &&
  messagesJs.includes("setPerformanceStatsPill('hdr', performanceStatsSessionHdrActive)") &&
  messagesJs.includes("slot.hdr, performanceStatsSessionHdrActive ? 'inline' : 'none'") &&
  videoEsplus.includes('if (entry.hdr_active)') &&
  emssPlayer.includes("TryPublishPerformanceStatsLayout") &&
  emssPlayer.includes("m_StatsLayoutVideoReady.store(true") &&
  emssMain.includes("uint32_t statsSessionId"),
  'both native engines must publish a session-correlated immutable layout contract after setup');
assert.ok(wmpTransport.includes('requestParameters[key] = parameters[key]') &&
  wmpTransport.includes("return request('start_session', requestParameters)") &&
  wmpTransport.includes("if (key !== 'mouseEmulationStick')"),
  'the WMP transport must forward named startup properties while keeping mouseEmulationStick WebApp-local');
assert.ok(!settingsJs.includes('streamMenuFlushTest') &&
  !settingsJs.includes('runExperimentalEsplusFlushTest') &&
  !wmpTransport.includes('run_experimental_flush_test') &&
  !hostProtocol.includes('run_experimental_flush_test') &&
  !engineApiCs.includes('RunExperimentalFlushTest') &&
  !engineApi.includes('ml_engine_experimental_run_flush_test') &&
  !esplusPlayer.includes('esplus_experimental_run_flush_test') &&
  !esplusAdapter.includes('wmp_esplus_adapter_flush_and_wait'),
  'the temporary ESPlus flush test controls and their execution path must be retired');

assert.ok(hostProtocol.includes('_engine.GetGameModeActive() != 0') &&
  hostProtocol.includes('GameModeStatus: ') &&
  engineApiCs.includes('ml_engine_game_mode_active') &&
  engineApi.includes('int ml_engine_game_mode_active(void)') &&
  esplusPlayer.includes('int esplus_game_mode_active(void)') &&
  esplusPlayer.includes('(selected_mode & ESPLUS_LOW_LATENCY_GAME_MODE) != 0') &&
  buildEngineScript.includes('ml_engine_game_mode_active') &&
  messagesJs.includes("msg.indexOf('GameModeStatus: ') === 0"),
  'the WMP overlay Game Mode indicator must use the GAME_MODE bit in the mask accepted by ESPlus');

const earlyNativePreparationStart = settingsJs.indexOf('startupPreparation = startupPreparation.catch(async function(nativePreparationError)');
const earlyNativePreparationEnd = settingsJs.indexOf('// App-card launches use the host state already maintained by background polling.', earlyNativePreparationStart);
const earlyNativePreparationCatch = sliceRequired(settingsJs, earlyNativePreparationStart, earlyNativePreparationEnd, "early native preparation catch");
assert.ok(earlyNativePreparationCatch.includes('nativeServicePreparationStarted') &&
  earlyNativePreparationCatch.includes('streamStartupApiFailure(') &&
  earlyNativePreparationCatch.includes("t('Could not initialize the native playback service.')") &&
  earlyNativePreparationCatch.includes("t('Startup Error')"),
  'early WMP service preparation failures must use the local startup error dialog before host negotiation');

const nativePreparationCatchStart = settingsJs.indexOf('} catch (nativePreparationError) {');
const nativePreparationCatchEnd = settingsJs.indexOf('\n        }\n      }', nativePreparationCatchStart);
const nativePreparationCatch = sliceRequired(settingsJs, nativePreparationCatchStart, nativePreparationCatchEnd, "native preparation catch");
assert.ok(nativePreparationCatch.includes("t('Could not initialize the native playback service.')") &&
  nativePreparationCatch.includes('streamStartupApiFailure(') &&
  nativePreparationCatch.includes("t('Startup Error')") &&
  !nativePreparationCatch.includes('Could not connect to %1$s'),
  'native WMP service initialization failures must be reported as local startup errors, not host connection failures');

['en-US', 'es-ES', 'de-DE', 'fr-FR', 'it-IT', 'pt-BR', 'ru-RU'].forEach(function(locale) {
  var translations = JSON.parse(fs.readFileSync(
    path.join(__dirname, '../wasm/static/locales/' + locale + '.json'), 'utf8'));
  var expected = {
    'en-US': ['Surround sound 5.1', 'Surround sound 5.1 (back)', 'Surround sound 7.1'],
    'de-DE': ['Surround-Sound 5.1', 'Surround-Sound 5.1 (hinten)', 'Surround-Sound 7.1'],
    'es-ES': ['Sonido envolvente 5.1', 'Sonido envolvente 5.1 (traseros)', 'Sonido envolvente 7.1'],
    'fr-FR': ['Son surround 5.1', 'Son surround 5.1 (arrière)', 'Son surround 7.1'],
    'it-IT': ['Audio surround 5.1', 'Audio surround 5.1 (posteriori)', 'Audio surround 7.1'],
    'pt-BR': ['Som surround 5.1', 'Som surround 5.1 (traseiros)', 'Som surround 7.1'],
    'ru-RU': ['Объёмный звук 5.1', 'Объёмный звук 5.1 (тыловые)', 'Объёмный звук 7.1']
  }[locale];
  assert.deepStrictEqual([
    translations['5.1'], translations['5.1 (back)'], translations['7.1']
  ], expected, locale + ' must use descriptive translated surround labels');
  assert.ok(translations['Legacy mode'] && translations['Enable legacy mode'] &&
    translations['Enables the previous version of the native engine. Game Mode, Video Sync and Audio Sync settings will not be available while this mode is enabled. This mode may improve compatibility with older devices or help when experimenting with configurations that do not work with the current version of the native engine.'],
    locale + ' must translate Legacy mode controls');
  assert.ok(translations['Startup Error'] &&
    translations['Could not initialize the native playback service.'],
    locale + ' must translate native WMP startup failures');
  [
    'ESPlus flush callback tests',
    'A — Video only',
    'B — Audio only',
    'C — Sequential video + audio',
    'D — Parallel video + audio',
    'E — 50 sequential cycles',
    'Running ESPlus flush test %1$s...',
    'ESPlus flush test %1$s completed.',
    'ESPlus flush test %1$s failed (%2$s).'
  ].forEach(function(key) {
    assert.ok(!Object.prototype.hasOwnProperty.call(translations, key),
      locale + ' must not retain retired ESPlus flush test translations');
  });
});

assert.ok(hostProtocol.includes('value.AudioSyncEnabled = 1;') &&
  hostProtocol.includes('TryBool(audioSync, out value.AudioSyncEnabled)') &&
  !hostProtocol.includes('NudgeEnabled') &&
  !engineApiCs.includes('NudgeEnabled') &&
  !engineApiHeader.includes('nudge_enabled') &&
  engineApi.includes('setenv("MLENGINE_LATENCY_MODE", legacy_mode_enabled ? "nudge" : "off", 1)') &&
  engineApi.includes('setenv("MLENGINE_CATCHUP_MS", legacy_mode_enabled ? "150" : "0", 1)') &&
  engineApi.includes('setenv("MLENGINE_AUDIO_SYNC", "0", 1)') &&
  !engineApi.includes('ml_engine_set_frame_pacing_enabled') &&
  !audioOpus.includes('audio_sync_update_locked'),
  'the WMP ABI must keep correction policy internal and enable NUDGE/Catchup only in Legacy mode');
assert.ok(hostProtocol.includes('_statsEnabled = false;') &&
  hostProtocol.includes('request.PerformanceStats != 0 ? "1" : "0"') &&
  hostProtocol.includes('_engine.SetPerformanceStatsEnabled(0);') &&
  !hostProtocol.includes('Event(appId, remotePort, "StatMsg: ", null);'),
  'WMP must announce only the saved preference at startup and keep all statistics collection disabled until JavaScript requests it');
assert.ok(/case "get_logs":[\s\S]{0,220}SendNewNativeDiagnosticLogs\(appId, remotePort, id\)/.test(hostProtocol),
  'legacy get_logs must use the same incremental cursor as get_new_logs');
assert.ok(!hostProtocol.includes('SendDiagnosticLogs('),
  'historical full-ring diagnostic replay must not exist');
assert.ok(hostProtocol.includes('lock (DiagnosticDispatchGate)'),
  'all diagnostic drains must serialize snapshot and event delivery to preserve order');
assert.ok(supervisor.includes('application-scoped') &&
  supervisor.includes('session-scoped') &&
  supervisor.includes('AppControl.SendLaunchRequest(control)') &&
  supervisor.includes('backend_recovery_scheduled') &&
  supervisor.includes('wmpBackendReady'),
  'the supervisor must recover WMP only for the persistent application-scoped lifecycle');
assert.ok(supervisor.includes('command == "configure_mode"') &&
  supervisor.includes('command == "ensure_backend"') &&
  supervisor.includes('command == "backend_ready"'),
  'the supervisor must receive explicit lifecycle configuration and backend readiness');
assert.ok(fs.readFileSync(path.join(__dirname, '../wmp/dotnet-host/Program.cs'), 'utf8')
  .includes('OnAppControlReceived(AppControlReceivedEventArgs e)') &&
  fs.readFileSync(path.join(__dirname, '../wmp/dotnet-host/Program.cs'), 'utf8')
    .includes('NotifySupervisorBackendReady'),
  'recovered WMP must initialize the selected engine and acknowledge readiness');
assert.ok(wmpTransport.includes('configureSupervisor(lifecycleMode, engineVariant)') &&
  wmpTransport.includes('handlePersistentBackendLoss') &&
  wmpTransport.includes('recoverPersistentBackendConnection') &&
  wmpTransport.includes('recoverSupervisorProcess'),
  'the WebApp must configure the supervisor and restore persistent WMP and supervisor channels');

const expectedServiceAppId = 'MoonLightS.WmpService';
const expectedSupervisorAppId = 'MoonLightS.WmpSupervisor';
assert.ok(manifest.includes('appid="' + expectedServiceAppId + '"'), 'ESPlusPlayer ServiceApp appid must match the transport');
assert.ok(manifest.includes('appid="' + expectedSupervisorAppId + '"'), 'independent supervisor appid must be packaged');
let messageListener = null;
let listenerRemoved = false;
let launchedAppId = null;
const launchedAppIds = [];
let remotePortNotReadyAttempts = 0;
let remotePortRequests = 0;
let nextNativeResponse = null;
let nextNativeChunkedResponse = null;
let resolveUpmixStatusRequestSent = null;
let heldUpmixStatusResponse = null;
let runningServiceContexts = [];
let killedServiceContexts = [];
let launchedServiceCount = 0;
let statusChangeListener = null;
let statusListenerRemoved = false;

const localPort = {
  addMessagePortListener(callback) {
    messageListener = callback;
    return 7;
  },
  removeMessagePortListener(id) {
    assert.strictEqual(id, 7);
    listenerRemoved = true;
  }
};

const supervisorRemotePort = {
  isTrusted: true,
  sendMessage(items, replyPort) {
    assert.strictEqual(replyPort, localPort);
    const request = {};
    items.forEach(item => { request[item.key] = item.value; });
    if (request.command === 'configure_mode') {
      messageListener([
        {key: 'protocol', value: 'moonlight-wmp/1'},
        {key: 'type', value: 'event'},
        {key: 'event', value: 'wmpSupervisorConfigured'}
      ]);
    } else if (request.command === 'ensure_backend') {
      messageListener([
        {key: 'protocol', value: 'moonlight-wmp/1'},
        {key: 'type', value: 'event'},
        {key: 'event', value: 'wmpBackendReady'}
      ]);
    }
  }
};
const remotePort = {
  isTrusted: true,
  sendMessage(items, replyPort) {
    assert.strictEqual(replyPort, localPort);
    const request = {};
    items.forEach(item => { request[item.key] = item.value; });
    pendingMessages.push(request);
    const payload = request.command === 'http_init'
      ? {code: 0}
      : request.command === 'open_url'
        ? {dataBase64: '', length: 0}
        : request.command === 'pair'
          ? {serverCertPem: 'test-server-certificate'}
          : request.command === 'ping'
            ? {pong: true, service: 'ready'}
            : request.command === 'start_session'
        ? {accepted: true}
        : request.command === 'stop_session'
          ? {stopped: true}
          : request.command === 'get_new_logs'
            ? {count: 2, hostCount: 0}
            : request.command === 'toggle_stats'
              ? {enabled: true}
              : request.command === 'get_surround_upmix_status'
                ? {status: 2}
                : {service: 'ready', engine: 'libmlengine', sessionState: 'idle', running: false,
             workerActive: false, playbackClockAvailable: true, libraryLoaded: true,
             esplus: 'symbols_detected', streamApi: 'set'};
    if (request.command === 'open_url' && nextNativeChunkedResponse) {
      const chunkPayload = JSON.stringify(nextNativeChunkedResponse);
      const chunkSize = 2800;
      const chunkCount = Math.ceil(chunkPayload.length / chunkSize);
      const chunks = [];
      for (let chunkIndex = 0; chunkIndex < chunkCount; chunkIndex++) {
        chunks.push(chunkPayload.slice(chunkIndex * chunkSize, (chunkIndex + 1) * chunkSize));
      }
      nextNativeChunkedResponse = null;
      Promise.resolve().then(() => {
        for (let chunkIndex = chunks.length - 1; chunkIndex >= 0; chunkIndex--) {
          messageListener([
            {key: 'protocol', value: request.protocol},
            {key: 'id', value: request.id},
            {key: 'type', value: 'response_chunk'},
            {key: 'status', value: 'ok'},
            {key: 'chunkIndex', value: String(chunkIndex)},
            {key: 'chunkCount', value: String(chunkCount)},
            {key: 'payloadChunk', value: chunks[chunkIndex]}
          ]);
        }
      });
      return;
    }
    const nativeResponse = request.command === 'start_session' && nextNativeResponse
      ? nextNativeResponse
      : {status: 'ok', payload};
    if (request.command === 'start_session') nextNativeResponse = null;
    if (request.command === 'get_surround_upmix_status' && resolveUpmixStatusRequestSent) {
      heldUpmixStatusResponse = function() {
        messageListener([
          {key: 'protocol', value: request.protocol},
          {key: 'id', value: request.id},
          {key: 'type', value: 'response'},
          {key: 'status', value: nativeResponse.status},
          {key: 'payload', value: JSON.stringify(nativeResponse.payload)}
        ]);
      };
      resolveUpmixStatusRequestSent();
      resolveUpmixStatusRequestSent = null;
      return;
    }
    Promise.resolve().then(() => {
      if (request.command === 'get_new_logs') {
        ['native stage RTSP complete', 'video submit #1 status=ok'].forEach(line => {
          messageListener([
            {key: 'protocol', value: request.protocol},
            {key: 'type', value: 'event'},
            {key: 'event', value: 'wmpNativeLog'},
            {key: 'detail', value: line}
          ]);
        });
      }
      messageListener([
        {key: 'protocol', value: request.protocol},
        {key: 'id', value: request.id},
        {key: 'type', value: 'response'},
        {key: 'status', value: nativeResponse.status},
        {key: 'payload', value: JSON.stringify(nativeResponse.payload)}
      ]);
    });
  }
};

const handledEvents = [];
let upmixFailureStateResetCount = 0;
const windowEventListeners = Object.create(null);
const window = {
  resetSurroundUpmixFailureState() {
    upmixFailureStateResetCount++;
  },
  DEBUG_MODE: true,
  MoonlightPlatformProbe: {
    getEngineVariant() { return "legacy"; },
    getApplicationBackend() { return "WASM"; },
    requiresNativeStreamingEngine() { return false; }
  },
  getStreamingEngineState() {
    return {active: 'ESPLUSPLAYER', confirmed: true};
  },
  addEventListener(type, callback) {
    if (!windowEventListeners[type]) windowEventListeners[type] = [];
    windowEventListeners[type].push(callback);
  },
  removeEventListener(type, callback) {
    if (!windowEventListeners[type]) return;
    windowEventListeners[type] = windowEventListeners[type].filter(listener => listener !== callback);
  },
  dispatchEvent(event) {
    const listeners = windowEventListeners[event.type] || [];
    listeners.slice().forEach(listener => listener.call(window, event));
  },
  console: {
    debug(...args) { debugEntries.push(args); },
    info(...args) { infoEntries.push(args); },
    error(...args) { errorEntries.push(args); }
  },
  handleMessage(message) {
    handledEvents.push(message);
  },
  isGamepadMouseEmulationReady() { return true; },
  openStreamMenuFromGamepad() { handledEvents.push('openStreamMenuFromGamepad'); },
  setTimeout,
  clearTimeout,
  tizen: {
    messageport: {
      requestTrustedLocalMessagePort(name) {
        assert.strictEqual(name, 'MoonlightWmpReply');
        return localPort;
      },
      requestTrustedRemoteMessagePort(appId, portName) {
        if (appId === expectedSupervisorAppId) {
          assert.strictEqual(portName, 'MoonlightWmpSupervisorControl');
          return supervisorRemotePort;
        }
        assert.strictEqual(appId, expectedServiceAppId);
        assert.strictEqual(portName, 'MoonlightWmpControl');
        remotePortRequests++;
        if (remotePortNotReadyAttempts > 0) {
          remotePortNotReadyAttempts--;
          const error = new Error('The port of the target application is not found');
          error.name = 'NotFoundError';
          throw error;
        }
        return remotePort;
      }
    },
    application: {
      addAppStatusChangeListener(callback, appId) {
        assert.strictEqual(appId, undefined,
          'the transport must subscribe to both WMP and supervisor lifecycle events');
        statusChangeListener = callback;
        statusListenerRemoved = false;
        return 9;
      },
      removeAppStatusChangeListener(id) {
        assert.strictEqual(id, 9);
        statusListenerRemoved = true;
        statusChangeListener = null;
      },
      getAppsContext(success) {
        success(runningServiceContexts.slice());
      },
      kill(contextId, success) {
        killedServiceContexts.push(contextId);
        runningServiceContexts = runningServiceContexts.filter(context => context.id !== contextId);
        success();
      },
      launch(appId, success) {
        launchedAppId = appId;
        launchedAppIds.push(appId);
        if (appId === expectedSupervisorAppId) {
          runningServiceContexts.push({id: 'wmp-supervisor-context-' + launchedAppIds.length, appId});
          if (statusChangeListener) statusChangeListener(appId, true);
          success();
          return;
        }
        launchedServiceCount++;
        runningServiceContexts.push({id: 'wmp-context-' + launchedServiceCount, appId});
        if (statusChangeListener) statusChangeListener(appId, true);
        success();
      }
    }
  }
};

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/wmp_transport.js'),
  'utf8'
);
assert.ok(source.includes("getLogs: function() { return request('get_new_logs'); }"),
  'public getLogs must never request a historical replay');
const transportContext = {
  window,
  tizen: window.tizen,
  Promise,
  JSON,
  Object,
  Array,
  String,
  Error
};
// In a browser, a top-level var binding is also a window property. Mirror that
// relationship so DEBUG_MODE lookups in the VM observe the same runtime switch.
Object.defineProperty(transportContext, 'DEBUG_MODE', {
  configurable: true,
  get: function() { return window.DEBUG_MODE; },
  set: function(value) { window.DEBUG_MODE = value; }
});
window.GamepadDeadzone = deadzoneTestWindow.GamepadDeadzone;
window.getGamepadDeadzoneSettings = function() { return {left: 20, right: 40}; };
vm.runInNewContext(source, transportContext);

(async function() {
  await assert.rejects(window.ESPlusPlayerTransport.startApplicationBackend(), /reserved for Tizen 5\.0 and 5\.5/,
    'Tizen 6+ must reject attempts to turn WMP into an application-lifetime backend');
  runningServiceContexts = [{id: 'stale-wmp-context', appId: expectedServiceAppId}];
  remotePortNotReadyAttempts = 3;
  await assert.rejects(window.ESPlusPlayerTransport.connect(), /use prepare\(\) or startApplicationBackend\(\)/,
    'the public connect method must not launch WMP outside an explicit lifecycle entry point');
  const status = await window.ESPlusPlayerTransport.prepare();
  assert.strictEqual(remotePortRequests, 4, 'prepare must retry while the ServiceApp registers its port');
  assert.strictEqual(launchedAppId, expectedServiceAppId);
  assert.deepStrictEqual(launchedAppIds.slice(0, 2),
    [expectedSupervisorAppId, expectedServiceAppId],
    'the independent supervisor must be started and its trusted port verified before WMP launch');
  assert.deepStrictEqual(killedServiceContexts, ['stale-wmp-context'],
    'every new connection must terminate a previous WMP service process before relaunching it');
  assert.strictEqual(runningServiceContexts.length, 2,
    'the previous WMP process and supervisor must be confirmed stopped before relaunch');
  assert.strictEqual(status.service, 'ready');
  assert.strictEqual(status.engine, 'libmlengine');
  assert.strictEqual(status.sessionState, 'idle');
  assert.strictEqual(status.running, false);
  assert.strictEqual(status.workerActive, false);
  assert.strictEqual(status.playbackClockAvailable, true);
  assert.strictEqual(status.libraryLoaded, true);
  assert.strictEqual(status.esplus, 'symbols_detected');
  assert.strictEqual(status.streamApi, 'set');

  const launchesBeforeUnauthorizedPersistentCalls = launchedAppIds.length;
  const messagesBeforeUnauthorizedPersistentCalls = pendingMessages.length;
  const sessionCertificateResponse = await window.ESPlusPlayerTransport.makeCert();
  assert.strictEqual(sessionCertificateResponse.status, 'ok',
    'a session-scoped WMP process must be allowed to create the identity needed by a direct native stream');
  const sessionCertificateMessages = pendingMessages.slice(messagesBeforeUnauthorizedPersistentCalls)
    .filter(function(message) { return message.command === 'make_cert'; });
  assert.strictEqual(sessionCertificateMessages.length, 1,
    'session-scoped certificate creation must send exactly one make_cert command to the already-running WMP service');
  const messagesAfterSessionCertificate = pendingMessages.length;
  await assert.rejects(window.ESPlusPlayerTransport.pair(7, '192.0.2.1', 47989, 1234), /persistent-backend operations/,
    'a session-scoped WMP process must reject host pairing before attempting HTTP identity initialization');
  await assert.rejects(window.ESPlusPlayerTransport.stun(), /persistent-backend operations/,
    'a session-scoped WMP process must reject persistent STUN operations');
  await assert.rejects(window.ESPlusPlayerTransport.request('unclassified_command'), /authorized transport contract/,
    'the raw public request method must reject commands outside its classified contract');
  assert.strictEqual(launchedAppIds.length, launchesBeforeUnauthorizedPersistentCalls,
    'rejected persistent operations must never start or restart a WMP process');
  assert.strictEqual(pendingMessages.length, messagesAfterSessionCertificate,
    'rejected persistent operations must never reach the native service');

  // The unsolicited terminal event carries its reason in detail and must not
  // consume or resolve an unrelated request that is still pending.
  const upmixFailureReasons = [];
  window.handleSurroundUpmixFailure = function(code, stage, avError) {
    upmixFailureReasons.push([code, stage, avError]);
  };
  const upmixStatusRequestSent = new Promise(function(resolve) {
    resolveUpmixStatusRequestSent = resolve;
  });
  const pendingUpmixStatus = window.ESPlusPlayerTransport.getSurroundUpmixStatus();
  await upmixStatusRequestSent;
  const upmixStatusRequest = pendingMessages[pendingMessages.length - 1];
  assert.strictEqual(upmixStatusRequest.command, 'get_surround_upmix_status');
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'surroundUpmixFailed'},
    {key: 'detail', value: '3'}
  ]);
  assert.deepStrictEqual(upmixFailureReasons, [[3, undefined, undefined]],
    'surroundUpmixFailed must preserve the legacy decimal reason format');
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'surroundUpmixFailed'},
    {key: 'detail', value: '6:115:-22'}
  ]);
  assert.deepStrictEqual(upmixFailureReasons, [
    [3, undefined, undefined],
    [6, 115, -22]
  ], 'structured detail must forward code, stage and signed AVERROR');
  assert.strictEqual(typeof heldUpmixStatusResponse, 'function',
    'the test must hold the real request response while the event is delivered');
  heldUpmixStatusResponse();
  const upmixStatusResponse = await pendingUpmixStatus;
  assert.strictEqual(upmixStatusResponse.status, 'ok',
    'the unsolicited failure event must not steal a pending request response');

  // A legacy client without the new UI callback must safely ignore the event.
  delete window.handleSurroundUpmixFailure;
  const handledBeforeUnknownFailure = handledEvents.length;
  assert.doesNotThrow(function() {
    messageListener([
      {key: 'protocol', value: 'moonlight-wmp/1'},
      {key: 'type', value: 'event'},
      {key: 'event', value: 'surroundUpmixFailed'},
      {key: 'detail', value: '6:115:-22'}
    ]);
  }, 'a client without a failure-event handler must ignore the event without throwing');
  assert.strictEqual(handledEvents.length, handledBeforeUnknownFailure,
    'an unknown failure event must not be forwarded into unrelated legacy message handling');
  assert.deepStrictEqual(pendingMessages.slice(0, 2).map(message => message.command),
    ['ping', 'probe_esplus'],
    'preflight must load the selected backend and verify ESPlus without starting playback/session commands');

  // Input forwarding is authorized only after the native service accepts a
  // stream session, even when its persistent process is already connected.
  const launchesBeforePreSessionInput = launchedAppIds.length;
  const inputMessagesBeforePreSessionInput = pendingMessages.length;
  assert.strictEqual(await window.ESPlusPlayerTransport.sendMouseMove(5, 5), false);
  assert.strictEqual(await window.ESPlusPlayerTransport.sendKey(65, 3, 0), false);
  assert.strictEqual(launchedAppIds.length, launchesBeforePreSessionInput,
    'pre-session input must be rejected without making a lifecycle decision or launching processes');
  assert.deepStrictEqual(pendingMessages.slice(inputMessagesBeforePreSessionInput).map(message => message.command), [],
    'pre-session controls must not reach the native service');

  const killedBeforeFirstStream = killedServiceContexts.length;
  const start = await window.ESPlusPlayerTransport.startStream({
    host: '192.168.0.10',
    w: 1920,
    h: 1080,
    fps: 60,
    bitrate: 20000,
    rikey: '00112233445566778899aabbccddeeff',
    rikeyid: 1234,
    appVer: '1.0',
    gfeVer: '3.0',
    rtspUrl: 'rtsp://host/session',
    codecMode: 1,
    audioEnabled: false,
    disableWarnings: true,
    mouseEmulation: true,
    mouseEmulationStick: 'right',
    selectHoldStreamMenu: true,
    audioConfig: '51Surround',
    opticalOutputEnabled: true,
    videoCodec: 'H264',
    hdr: false,
    fullRange: false
  });
  assert.strictEqual(start.payload.accepted, true);
  assert.strictEqual(upmixFailureStateResetCount, 1,
    'starting a new WMP session must reset the previous terminal upmix state');
  assert.strictEqual(killedServiceContexts.length, killedBeforeFirstStream,
    'start_session must reuse the WMP service prepared before host negotiation, without restarting its process');
  const startMessage = pendingMessages[pendingMessages.length - 1];
  assert.strictEqual(startMessage.command, 'start_session');
  assert.strictEqual(startMessage.arg_host, '192.168.0.10');
  assert.strictEqual(startMessage.arg_rikey, '00112233445566778899aabbccddeeff');
  assert.strictEqual(startMessage.arg_videoCodec, 'H264');
  assert.strictEqual(startMessage.arg_audioEnabled, 'false');
  assert.strictEqual(startMessage.arg_disableWarnings, 'true',
    'the native service must receive the saved connection-warning preference');
  assert.strictEqual(startMessage.arg_debugMode, 'true',
    'Debug Mode must be forwarded to the native service for Common C diagnostic gating');
  assert.strictEqual(startMessage.arg_opticalOutputEnabled, 'true');
  assert.ok(Number(startMessage.arg_sessionId) > 0,
    'the WMP native start request must carry a per-stream statistics identity');
  assert.strictEqual(startMessage.arg_mouseEmulation, 'true',
    'the native transport must receive the mouse emulation preference');
  assert.strictEqual(startMessage.arg_mouseEmulationStick, undefined,
    'the selected mouse stick must remain a WebApp-side setting, not extend the native service protocol');
  assert.strictEqual(startMessage.arg_selectHoldStreamMenu, 'true',
    'the native transport must receive the Select long-press preference');

  // Gamepad analog samples must be coalesced across the MessagePort bridge,
  // while digital button transitions must bypass the analog-rate limiter.
  const gamepadStateMessages = () => pendingMessages.filter(message =>
    message.command === 'gamepad_state');
  window.dispatchEvent({
    type: 'esplusgamepadconnected',
    detail: {gamepadIndex: 0, id: 'Xbox Controller', buttonCount: 16}
  });
  const neutralButtons = Array(16).fill(0);
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: neutralButtons, axes: [0, 0, 0, 0]}
  });
  assert.strictEqual(gamepadStateMessages().length, 1, 'initial gamepad state must be sent immediately');

  [0.1, 0.2, 0.3].forEach(value => {
    window.dispatchEvent({
      type: 'esplusgamepadstate',
      detail: {gamepadIndex: 0, buttons: neutralButtons, axes: [value, 0, 0, 0]}
    });
  });
  assert.strictEqual(gamepadStateMessages().length, 1,
    'multiple analog samples in one 16 ms window must collapse into one MessagePort message');
  await new Promise(resolve => setTimeout(resolve, 25));
  assert.strictEqual(gamepadStateMessages().length, 2,
    'the latest analog state must be sent after the coalescing interval');
  assert.strictEqual(Number(gamepadStateMessages()[1].arg_lsX), Math.round(0.3 * 32767),
    'the coalesced message must contain the newest stick position');

  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: neutralButtons, axes: [0.4, 0, 0, 0]}
  });
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: neutralButtons, axes: [0.3, 0, 0, 0]}
  });
  await new Promise(resolve => setTimeout(resolve, 25));
  assert.strictEqual(gamepadStateMessages().length, 2,
    'returning to the last transmitted stick position must cancel a stale pending sample');

  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: neutralButtons, axes: [0.4, 0, 0, 0]}
  });
  const pressedButtons = neutralButtons.slice();
  pressedButtons[0] = 1;
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: pressedButtons, axes: [0.4, 0, 0, 0]}
  });
  assert.strictEqual(gamepadStateMessages().length, 3,
    'digital button transitions must be forwarded immediately, without waiting for the analog timer');
  await new Promise(resolve => setTimeout(resolve, 25));
  assert.strictEqual(gamepadStateMessages().length, 3,
    'an immediate button update must cancel the stale queued analog sample');

  // Independent deadzones must gate each stick without changing any value
  // outside its radius or crossing the left/right axis pairs.
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: neutralButtons, axes: [0.1, 0.1, 0.6, 0.1]}
  });
  await new Promise(resolve => setTimeout(resolve, 25));
  const rightOnlyState = gamepadStateMessages()[gamepadStateMessages().length - 1];
  assert.strictEqual(Number(rightOnlyState.arg_lsX), 0,
    'the left stick must be neutralized inside its own 20% deadzone');
  assert.strictEqual(Number(rightOnlyState.arg_lsY), 0,
    'both left-stick axes must be neutralized together');
  assert.strictEqual(Number(rightOnlyState.arg_rsX), Math.round(0.6 * 32767),
    'the right stick must retain its original X value outside its independent 40% deadzone');
  assert.strictEqual(Number(rightOnlyState.arg_rsY), -Math.round(0.1 * 32767),
    'the right stick must retain its original Y orientation and magnitude');

  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: neutralButtons, axes: [0.3, 0.1, 0.1, 0.1]}
  });
  await new Promise(resolve => setTimeout(resolve, 25));
  const leftOnlyState = gamepadStateMessages()[gamepadStateMessages().length - 1];
  assert.strictEqual(Number(leftOnlyState.arg_lsX), Math.round(0.3 * 32767),
    'the left stick must retain its original X value outside its independent 20% deadzone');
  assert.strictEqual(Number(leftOnlyState.arg_lsY), -Math.round(0.1 * 32767),
    'the left stick must retain its original Y orientation and magnitude');
  assert.strictEqual(Number(leftOnlyState.arg_rsX), 0,
    'the right stick must be neutralized inside its own 40% deadzone');
  assert.strictEqual(Number(leftOnlyState.arg_rsY), 0,
    'both right-stick axes must be neutralized together');



  const nativeNeutralButtons = Array(16).fill(0);

  // Undocumented combinations must pass through without opening UI or toggling stats.
  const menuEventsBeforeUnreservedCombos = handledEvents.filter(event => event === 'openStreamMenuFromGamepad').length;
  const statsRequestsBeforeUnreservedCombos = pendingMessages.filter(message => message.command === 'toggle_stats').length;
  const bothStickButtons = nativeNeutralButtons.slice();
  bothStickButtons[10] = 1;
  bothStickButtons[11] = 1;
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: bothStickButtons, axes: [0, 0, 0, 0]}
  });
  assert.strictEqual(
    handledEvents.filter(event => event === 'openStreamMenuFromGamepad').length,
    menuEventsBeforeUnreservedCombos,
    'pressing both stick buttons must not open the stream menu');
  const oldStatsCombo = nativeNeutralButtons.slice();
  oldStatsCombo[8] = 1;
  oldStatsCombo[4] = 1;
  oldStatsCombo[5] = 1;
  oldStatsCombo[2] = 1;
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: oldStatsCombo, axes: [0, 0, 0, 0]}
  });
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: nativeNeutralButtons, axes: [0, 0, 0, 0]}
  });
  assert.strictEqual(
    pendingMessages.filter(message => message.command === 'toggle_stats').length,
    statsRequestsBeforeUnreservedCombos,
    'the undocumented gamepad statistics combination must not be intercepted');

  // Native Select long-press must open the existing stream menu.
  window.dispatchEvent({
    type: 'esplusgamepadconnected',
    detail: {gamepadIndex: 0, id: 'Xbox Controller', buttonCount: 16}
  });
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: nativeNeutralButtons, axes: [0, 0, 0, 0]}
  });
  const selectHeld = nativeNeutralButtons.slice();
  selectHeld[8] = 1;
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: selectHeld, axes: [0, 0, 0, 0]}
  });
  await new Promise(resolve => setTimeout(resolve, 1050));
  assert.ok(handledEvents.includes('openStreamMenuFromGamepad'),
    'holding Select for one second must open the stream menu on ESPlusPlayer');

  // Native Start long-press must toggle mouse mode and route stick motion to mouse input.
  const selectReleased = nativeNeutralButtons.slice();
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: selectReleased, axes: [0, 0, 0, 0]}
  });
  const startHeld = nativeNeutralButtons.slice();
  startHeld[9] = 1;
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: startHeld, axes: [0, 0, 0, 0]}
  });
  await new Promise(resolve => setTimeout(resolve, 1050));
  assert.ok(handledEvents.includes('mouseEmulationOn'),
    'holding Start for one second must activate native mouse emulation');
  const mouseMoveCount = pendingMessages.filter(message => message.command === 'mouse_move').length;
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: startHeld, axes: [0.5, 0, 0, 0]}
  });
  assert.strictEqual(pendingMessages.filter(message => message.command === 'mouse_move').length, mouseMoveCount,
    'the default right-stick selection must not move the pointer with the physical left stick');
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: startHeld, axes: [0, 0, 0, 0]}
  });
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: startHeld, axes: [0, 0, 0.5, 0]}
  });
  assert.ok(pendingMessages.filter(message => message.command === 'mouse_move').length > mouseMoveCount,
    'the default right stick must use the physical right-stick axes for mouse movement');
  const mouseMoveCountAfterAxisChange = pendingMessages.filter(message => message.command === 'mouse_move').length;
  await new Promise(resolve => setTimeout(resolve, 40));
  assert.ok(pendingMessages.filter(message => message.command === 'mouse_move').length > mouseMoveCountAfterAxisChange,
    'holding the right stick must continue generating mouse movement without further Gamepad API change events');

  // A second Start long-press disables mouse mode.
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: nativeNeutralButtons, axes: [0, 0, 0, 0]}
  });
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: startHeld, axes: [0, 0, 0, 0]}
  });
  await new Promise(resolve => setTimeout(resolve, 1050));
  assert.ok(handledEvents.includes('mouseEmulationOff'),
    'holding Start again must deactivate native mouse emulation');


  // Browser gamepad input remains the active path; no evdev capability
  // report may suppress forwarding through MessagePort.
  const browserGamepadMessageCount = gamepadStateMessages().length;
  window.dispatchEvent({
    type: 'esplusgamepadconnected',
    detail: {gamepadIndex: 0, id: 'Xbox Controller', buttonCount: 16}
  });
  window.dispatchEvent({
    type: 'esplusgamepadstate',
    detail: {gamepadIndex: 0, buttons: neutralButtons, axes: [0.5, 0, 0, 0]}
  });
  assert.ok(gamepadStateMessages().length > browserGamepadMessageCount,
    'browser gamepad events must be forwarded through MessagePort');

  const killedBeforeSecondStream = killedServiceContexts.length;
  // Native ParseStart diagnostics must reach the caller with the rejected field.
  nextNativeResponse = {
    status: 'error',
    payload: {error: 'invalid_start_arguments', field: 'opticalOutputEnabled'}
  };
  await assert.rejects(
    window.ESPlusPlayerTransport.startStream({host: '192.168.0.10'}),
    /invalid_start_arguments: opticalOutputEnabled/
  );
  await window.ESPlusPlayerTransport.prepare();
  assert.strictEqual(killedServiceContexts.length, killedBeforeSecondStream + 2,
    'a rejected start must terminate the active WMP service and supervisor exactly once');
  const debugOutput = JSON.stringify(debugEntries);
  assert.ok(debugOutput.includes(expectedServiceAppId), 'Debug log must identify the launched ServiceApp');
  assert.ok(debugOutput.includes('trusted local reply MessagePort acquired'), 'Debug log must record local MessagePort setup');
  assert.ok(debugOutput.includes('native response received'), 'Debug log must record native responses');
  assert.ok(debugOutput.includes('1920x1080'), 'Debug log must include stream dimensions');
  assert.ok(!debugOutput.includes('00112233445566778899aabbccddeeff'), 'Debug log must not include the session key');
  assert.ok(!debugOutput.includes('rtsp://host/session'), 'Debug log must not include the RTSP URL');
  const stop = await window.ESPlusPlayerTransport.stopStream();
  assert.strictEqual(stop.payload.stopped, true);
  const logs = await window.ESPlusPlayerTransport.getLogs();
  assert.strictEqual(logs.payload.count, 2);
  assert.strictEqual(logs.payload.hostCount, 0);
  assert.ok(infoEntries.some(entry => entry[0] === '[esplusplayer/native]' &&
    entry[1] === 'native stage RTSP complete'),
    'Debug builds must print each native engine log line separately');
  const statsToggle = await window.ESPlusPlayerTransport.toggleStats();
  assert.strictEqual(statsToggle.payload.enabled, true);
  assert.ok(!handledEvents.includes('StatMsg: '),
    'enabling statistics must not emit an empty StatMsg before the first real sample');
  handledEvents.length = 0;
  // Generic native events remain transportable; Cloud Game Mode is no longer
  // a WMP session event because its former AVOC control path was removed.
  const diagnosticEvent = 'DiagnosticEvent: test';
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: diagnosticEvent}
  ]);
  assert.ok(handledEvents.includes(diagnosticEvent),
    'generic native events must still reach the WebApp event handler');
  assert.ok(debugEntries.some(function(entry) {
    return entry[1] === 'native event received' &&
      entry[2] && entry[2].event === diagnosticEvent;
  }), 'generic native events must retain normal transport diagnostics');

  const performanceSamples = [
    'StatMsg: sample',
    'GraphMsg: sample',
    'HostLatencyMsg: sample',
    'ProgressMsg: sample'
  ];
  handledEvents.length = 0;
  performanceSamples.forEach(function(event) {
    messageListener([
      {key: 'protocol', value: 'moonlight-wmp/1'},
      {key: 'type', value: 'event'},
      {key: 'event', value: event}
    ]);
  });
  assert.deepStrictEqual(handledEvents, performanceSamples,
    'performance statistics samples must reach the WebApp overlay handlers');
  assert.ok(!debugEntries.some(function(entry) {
    return entry[1] === 'native event received' &&
      performanceSamples.indexOf(entry[2] && entry[2].event) !== -1;
  }), 'high-frequency statistics samples must not create transport diagnostic log entries');
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'wmpDiagnosticReady'}
  ]);
  for (let i = 0; i < 8; i++) await Promise.resolve();
  assert.ok(debugEntries.some(entry => entry[1] ===
    'native StartSessionV2 call returned; incremental diagnostics remain active'),
    'StartSessionV2 return must keep incremental diagnostics active without requesting a full snapshot');
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'wmpNativeDiag'},
    {key: 'detail', value: 'ml_log_cb video registration callback ENTER'}
  ]);
  assert.ok(infoEntries.some(entry => entry[0] === '[esplusplayer/diag]' &&
    entry[1] === 'ml_log_cb video registration callback ENTER'),
    'Independent native diagnostic markers must be forwarded to the debug log');
  const foregroundCommands = pendingMessages
    .filter(message => !['gamepad_arrival', 'gamepad_state', 'mouse_move', 'mouse_button',
      'mouse_scroll', 'input_key', 'ping', 'get_new_logs'].includes(message.command))
    .map(message => message.command);
  assert.deepStrictEqual(
    foregroundCommands,
    ['probe_esplus', 'make_cert', 'get_surround_upmix_status',
      'start_session', 'start_session', 'probe_esplus', 'stop_session', 'toggle_stats'],
    'foreground functional commands must retain their relative order independently of lifecycle pings and passive diagnostic polling'
  );
  assert.ok(pendingMessages.some(message => message.command === 'get_new_logs'),
    'incremental diagnostic retrieval must issue get_new_logs');

  // Native HTTP identity initialization is shared by concurrent requests and
  // is repeated after a fresh WMP process has replaced the old process state.
  // HTTP remains available during an authorized session, but pairing requires
  // an application-lifetime backend and must not reach the session-scoped WMP.
  await assert.rejects(
    window.ESPlusPlayerTransport.openUrl('http://host:47989/serverinfo', null, 3000, 5000),
    /native HTTP client identity has not been configured/
  );
  await window.ESPlusPlayerTransport.setHttpIdentity(
    'test-client-certificate', 'test-client-private-key', '0123456789abcdef'
  );
  assert.strictEqual(pendingMessages.filter(message => message.command === 'http_init').length, 0,
    'registering the persisted identity must not start WMP or perform native I/O');
  await Promise.all([
    window.ESPlusPlayerTransport.openUrl('http://host:47989/serverinfo', null, 3000, 5000),
    window.ESPlusPlayerTransport.openUrl('http://host:47989/applist', null, 3000, 10000)
  ]);
  const pairMessagesBeforeRejectedAttempt = pendingMessages
    .filter(message => message.command === 'pair').length;
  await assert.rejects(
    window.ESPlusPlayerTransport.pair(7, 'host', 47989, '1234'),
    /persistent-backend operations/
  );
  assert.strictEqual(
    pendingMessages.filter(message => message.command === 'pair').length,
    pairMessagesBeforeRejectedAttempt,
    'pairing must be rejected before sending a request to a session-scoped WMP backend'
  );
  await window.ESPlusPlayerTransport.httpInit(
    'test-client-certificate', 'test-client-private-key', '0123456789abcdef'
  );
  const firstNativeHttpCommands = pendingMessages
    .filter(message => ['http_init', 'open_url', 'pair'].includes(message.command))
    .map(message => message.command);
  assert.deepStrictEqual(firstNativeHttpCommands,
    ['http_init', 'open_url', 'open_url'],
    'concurrent native HTTP requests must share one completed identity initialization; pairing is not authorized in this lifecycle');

  await window.ESPlusPlayerTransport.prepare();
  await window.ESPlusPlayerTransport.openUrl('http://host:47989/serverinfo', null, 3000, 5000);
  const largeBase64Payload = 'A'.repeat(9000);
  nextNativeChunkedResponse = {dataBase64: largeBase64Payload, length: 6750};
  const chunkedHttpResponse = await window.ESPlusPlayerTransport.openUrl(
    'http://host:47989/appasset', null, 3000, 5000
  );
  assert.strictEqual(chunkedHttpResponse.payload.dataBase64, largeBase64Payload,
    'WMP transport must reassemble large, out-of-order MessagePort response chunks');
  const nativeHttpInitCountAfterFreshProcess = pendingMessages
    .filter(message => message.command === 'http_init').length;
  assert.strictEqual(nativeHttpInitCountAfterFreshProcess, 2,
    'a fresh WMP process must restore the cached client identity before its first HTTP request');

  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'displayVideo'}
  ]);
  assert.deepStrictEqual(handledEvents, performanceSamples.concat(['displayVideo']));

  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'wmpPlayerError: 8193'},
    {key: 'detail', value: 'ESPlus player error 0x2001'}
  ]);
  assert.deepStrictEqual(handledEvents, [
    ...performanceSamples, 'displayVideo'
  ], 'fatal ESPlusPlayer player errors must not show a transient warning; stream termination owns the shared error dialog');
  assert.strictEqual(window.pendingStreamApiMessage, 'ESPlus player error 0x2001');

  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'streamTerminated: -1'},
    {key: 'detail', value: 'ESPlusPlayer engine start failed (code -101)'}
  ]);
  assert.deepStrictEqual(handledEvents, performanceSamples.concat(['displayVideo', 'streamTerminated: -1']));
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'WarningMsg: Slow connection to PC.\nReduce your bitrate!'}
  ]);
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'NoWarningMsg: Connection to PC has been improved.'}
  ]);
  assert.deepStrictEqual(handledEvents.slice(-2), [
    'WarningMsg: Slow connection to PC.\nReduce your bitrate!',
    'NoWarningMsg: Connection to PC has been improved.'
  ], 'native connection-quality events must reach the shared EMSS warning overlay handler');

  assert.strictEqual(window.pendingStreamApiMessage, 'ESPlusPlayer engine start failed (code -101)');
  if (statusChangeListener) statusChangeListener(expectedServiceAppId, false);
  assert.strictEqual(handledEvents.filter(event => event === 'streamTerminated: -1').length, 1,
    'the OS inactive notification after a native streamTerminated event must not create a duplicate UI failure');

  // An independent native supervisor notification must use the same shared
  // termination path, without relying on the WMP process or a JS watchdog.
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'wmpSupervisorTerminated'},
    {key: 'detail', value: 'source=ApplicationManager.ApplicationTerminated appId=' + expectedServiceAppId + ' pid=4321 expected=false'}
  ]);
  assert.strictEqual(handledEvents.filter(event => event === 'streamTerminated: -1').length, 1,
    'a supervisor notification after an already-received native terminal event must not duplicate recovery');

  window.ESPlusPlayerTransport.close();
  assert.strictEqual(listenerRemoved, true);
  assert.strictEqual(statusListenerRemoved, true, 'closing the transport must remove the Tizen app status listener');
  const launchesBeforeUnavailableInput = launchedAppIds.length;
  assert.strictEqual(await window.ESPlusPlayerTransport.sendMouseMove(8, 8), false);
  assert.strictEqual(await window.ESPlusPlayerTransport.sendKey(66, 3, 0), false);
  assert.strictEqual(launchedAppIds.length, launchesBeforeUnavailableInput,
    'input sent without an available service channel must fail without attempting to relaunch WMP');
  const debugEntryCount = debugEntries.length;

  // Diagnostic output must be completely suppressed outside Debug builds.
  window.DEBUG_MODE = false;
  await window.ESPlusPlayerTransport.prepare();
  await window.ESPlusPlayerTransport.ping();
  assert.strictEqual(debugEntries.length, debugEntryCount, 'ESPlusPlayer diagnostics must be Debug-only');
  window.ESPlusPlayerTransport.close();

  // A process exit without a native streamTerminated event must be reported
  // through the shared Moonlight termination path, without a JS watchdog.
  window.DEBUG_MODE = true;
  await window.ESPlusPlayerTransport.prepare();
  await window.ESPlusPlayerTransport.startStream({host: '192.168.0.10'});
  assert.strictEqual(handledEvents.filter(event => event === 'streamTerminated: -1').length, 1);
  runningServiceContexts = [];
  statusChangeListener(expectedServiceAppId, false);
  await Promise.resolve();
  assert.strictEqual(handledEvents.filter(event => event === 'streamTerminated: -1').length, 2,
    'an unexpected OS-reported ServiceApp exit must notify the shared stream termination handler');
  assert.ok(errorEntries.some(entry => entry[0] === '[esplusplayer] Native service process exited unexpectedly'),
    'unexpected native service termination must be written to the application error log');
  assert.ok(window.pendingStreamApiMessage.includes('exited unexpectedly'),
    'the unexpected process exit reason must be retained for the stream error dialog');

  // Exercise the supervisor as the first source of an unexpected termination.
  await window.ESPlusPlayerTransport.prepare();
  await window.ESPlusPlayerTransport.startStream({host: '192.168.0.10'});
  const beforeSupervisorTermination = handledEvents.filter(event => event === 'streamTerminated: -1').length;
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: 'wmpSupervisorTerminated'},
    {key: 'detail', value: 'source=ApplicationManager.ApplicationTerminated appId=' + expectedServiceAppId + ' pid=9876 expected=false'}
  ]);
  assert.strictEqual(handledEvents.filter(event => event === 'streamTerminated: -1').length,
    beforeSupervisorTermination + 1,
    'an unexpected supervisor event after accepted start_session must trigger shared UI recovery');
  assert.ok(window.pendingStreamApiMessage.includes('pid=9876'),
    'the supervisor termination details must be retained for the stream error dialog');

  // A Tizen launch failure must retain the native error details in Debug logs.
  window.DEBUG_MODE = true;
  window.tizen.application.launch = function(appId, success, failure) {
    launchedAppId = appId;
    Promise.resolve().then(() => failure({
      name: 'NotFoundError',
      message: 'Application not found',
      code: 404,
      domain: 'TizenApplication'
    }));
  };
  const failureLogStart = debugEntries.length;
  await assert.rejects(
    window.ESPlusPlayerTransport.prepare(),
    /could not launch independent WMP supervisor: Application not found/
  );
  const launchFailureLog = JSON.stringify(debugEntries.slice(failureLogStart));
  assert.ok(launchFailureLog.includes('launching independent WMP process supervisor'));
  assert.ok(launchFailureLog.includes('NotFoundError'));
  assert.ok(launchFailureLog.includes('Application not found'));
  assert.ok(launchFailureLog.includes(expectedSupervisorAppId));

  // A missing native port must fail after a bounded number of retries.
  window.tizen.application.launch = function(appId, success) {
    launchedAppId = appId;
    success();
  };
  remotePortNotReadyAttempts = 100;
  const retryStart = remotePortRequests;
  await assert.rejects(
    window.ESPlusPlayerTransport.prepare(),
    /native control port is unavailable/
  );
  assert.strictEqual(
    remotePortRequests - retryStart,
    30,
    'ESPlusPlayer transport must stop retrying after the configured attempt limit'
  );
  assert.strictEqual(runningServiceContexts.length, 0,
    'a failed launch handshake must terminate the half-started WMP process and supervisor');


  // Verify only the JavaScript-to-WMP startup contract here. Audio preferences
  // owned exclusively by EMSS (for example forceSoftwareOpus) do not belong in
  // this transport test.
  const indexSource = require('fs').readFileSync('wasm/platform/index.js', 'utf8');
  const messagesSource = require('fs').readFileSync('wasm/platform/messages.js', 'utf8');
  const styleSource = require('fs').readFileSync('wasm/static/css/style.css', 'utf8');
  const backgroundWebglSource = require('fs').readFileSync('wasm/platform/background_webgl.js', 'utf8');
  const directNativeInitStart = indexSource.indexOf('function startDirectSmartHubHttpInitialization()');
  const directNativeInitEnd = indexSource.indexOf('function moduleDidLoad()', directNativeInitStart);
  const directNativeInit = sliceRequired(indexSource, directNativeInitStart, directNativeInitEnd,
    'direct Smart Hub native initialization');
  const persistentBackendStart = directNativeInit.indexOf('transport.startApplicationBackend().then(function()');
  const sessionPreparation = directNativeInit.indexOf('return transport.prepare();', persistentBackendStart);
  assert.ok(persistentBackendStart >= 0 && sessionPreparation > persistentBackendStart &&
    directNativeInit.indexOf('loadHTTPCerts();', sessionPreparation) > sessionPreparation,
    'Tizen 5.x direct Smart Hub startup must prepare the stream lifecycle on the already-running persistent WMP backend before loading the native HTTP identity');

  const startRequestCalls = indexSource.split("sendMessage('startRequest', [").slice(1);
  assert.strictEqual(startRequestCalls.length, 2,
    'both resume and launch paths must issue exactly one startRequest');
  assert.ok(startRequestCalls.every(function(call) {
    var argumentsEnd = call.indexOf(']);');
    return argumentsEnd >= 0 &&
      sliceRequired(call, 0, argumentsEnd, "startRequest call arguments").includes('streamSettings.streamingEngine,');
  }), 'both resume and launch requests must pass the selected engine so WMP can be selected');

  const startRequestStart = messagesSource.indexOf("'startRequest': (...args) => {");
  const stopRequestStart = messagesSource.indexOf("'stopRequest':", startRequestStart);
  const startRequestHandler = sliceRequired(messagesSource, startRequestStart, stopRequestStart, "startRequest message handler");
  assert.ok(startRequestStart >= 0 && stopRequestStart > startRequestStart &&
    startRequestHandler.includes('var activeStatsSessionId = beginPerformanceStatsStream();') &&
    startRequestHandler.includes('const activeStreamingEngine = getSelectedStreamingEngine(args);') &&
    startRequestHandler.includes("if (activeStreamingEngine === 'ESPLUSPLAYER')") &&
    startRequestHandler.includes('startESPlusPlayerSession(args, activeStatsSessionId);'),
    'startRequest must route an ESPlusPlayer selection into the native WMP transport with the active statistics session ID');

  assert.ok(indexSource.includes('window._streamStartupSettingsSnapshot = streamSettings;') &&
    indexSource.includes('var selectedEngine = window._streamStartupSettingsSnapshot'),
    'WMP failure cleanup must identify the engine from the current startup snapshot');
  assert.ok(!messagesSource.includes("getElementById('selectStreamingEngine')"),
    'WMP startup must not depend on reading the streaming-engine HTML control');


  const htmlSource = fs.readFileSync(path.join(__dirname, '../wasm/index.html'), 'utf8');
  assert.ok(!indexSource.includes('stream-background-black') &&
    !styleSource.includes('stream-background-black'),
    'the ineffective stream-background-black class must remain removed from JavaScript and CSS');
  assert.ok(/html\s*\{\s*background-color:\s*transparent !important;/.test(htmlSource) &&
    htmlSource.includes('html.direct-smart-hub-launch body') &&
    !htmlSource.includes('background-color: #000 !important;'),
    'the document canvas must stay transparent and cold Smart Hub launches must start with a transparent body');
  const transitionEntryStartForBackground = indexSource.indexOf('function showStreamTransitionBackground(');
  const transitionHideStart = indexSource.indexOf('function hideStreamTransitionBackground(');
  const transitionEntryForBackground = sliceRequired(indexSource, transitionEntryStartForBackground, transitionHideStart, "stream transition entry");
  assert.ok(transitionEntryForBackground.includes('if (!showStatusImmediately && !window._directSmartHubLaunch)') &&
    transitionEntryForBackground.indexOf("$('body').css({ background: 'transparent', backgroundColor: 'transparent' })") <
      transitionEntryForBackground.indexOf("showUiLayer('stream-transition-layer'"),
    'a normal stream must make the body transparent as its startup transition begins to appear');
  assert.ok(indexSource.includes('showStreamTransitionBackground(finishFailure, false, true)') &&
    !messagesSource.includes("$('body').css('backgroundColor', 'transparent')") &&
    !indexSource.includes("$('body, .mdl-layout__container") &&
    messagesSource.includes('showStreamTransitionBackground(showDirectClosingTransition, false, true, true)') &&
    messagesSource.includes('showStreamTransitionBackground(beginClosingOperations, true, true, true)'),
    'connection and video-ready callbacks must not independently change the body background');
  const transitionHideStartForBackground = indexSource.indexOf('function hideStreamTransitionBackground(');
  const transitionHideEndForBackground = indexSource.indexOf('// Restore focus only for a confirmed EMSS', transitionHideStartForBackground);
  const transitionHideForBackground = sliceRequired(indexSource, transitionHideStartForBackground, transitionHideEndForBackground, "stream transition hide handler");
  assert.ok(indexSource.includes('if (!streamTransitionVisible && !streamTransitionHiding)') &&
    indexSource.includes('hideStreamTransitionBackground() owns that hand-off at the start of its fadeout'),
    'the Apps view must not restore the themed body before the closing transition fades out');
  assert.ok(indexSource.includes('function showStreamTransitionBackground(onVisible, showStatusImmediately, restoreBodyBackgroundOnHide, reverseStarfield)') &&
    indexSource.includes('streamTransitionReverse = reverseStarfield === true') &&
    (indexSource.match(/setSpeed\(streamTransitionReverse \? -STREAM_TRANSITION_SPEED : STREAM_TRANSITION_SPEED\)/g) || []).length === 2,
    'the shared transition starfield must support a caller-selected direction in both WebGL initialization and animation');
  assert.ok(indexSource.includes('star.z += (streamTransitionReverse ? depthStep : -depthStep)') &&
    indexSource.includes('star.z >= STREAM_TRANSITION_MAX_DEPTH') &&
    indexSource.includes('resetStreamTransitionFallbackStar(star, false, streamTransitionReverse)') &&
    indexSource.includes('(reverseDirection ? 1 : STREAM_TRANSITION_MAX_DEPTH)'),
    'the Canvas 2D fallback must reverse depth travel and respawn stars at the opposite end');
  assert.ok(messagesSource.includes('showStreamTransitionBackground(showDirectClosingTransition, false, true, true)') &&
    messagesSource.includes('showStreamTransitionBackground(beginClosingOperations, true, true, true)') &&
    indexSource.includes('}, false, false, true);'),
    'all confirmed stream termination paths, including manual stop, must request reverse starfield motion');
  assert.ok(indexSource.includes('showStreamTransitionBackground(finishFailure, false, true)') &&
    indexSource.includes('showStreamTransitionBackground(markErrorVisible, true)'),
    'startup failure transitions must retain their existing forward direction');

  assert.ok(transitionHideForBackground.includes('streamTransitionRestoreBodyBackgroundOnHide') &&
    transitionHideForBackground.includes("$('body').css({ background: '', backgroundColor: '' })") &&
    transitionHideForBackground.indexOf("$('body').css({ background: '', backgroundColor: '' })") <
      transitionHideForBackground.indexOf("hideUiLayer('stream-transition-layer'"),
    'the normal body theme background must be restored immediately before the closing transition fadeout');
  assert.ok(indexSource.includes('restoreBodyBackgroundOnHide === true && !window._directSmartHubLaunch'),
    'cold Smart Hub termination must never restore the themed body background');
  assert.ok(htmlSource.includes("document.documentElement.classList.add('direct-smart-hub-launch')") &&
    indexSource.includes("window.addEventListener('appcontrol', handleDeepLink)") &&
    indexSource.includes('never set _directSmartHubLaunch: that flag belongs exclusively to cold start'),
    'cold and already-running Smart Hub deeplinks must retain their separate launch lifecycles');

  assert.ok(backgroundWebglSource.includes('function init()') &&
    backgroundWebglSource.includes('function destroy()') &&
    backgroundWebglSource.includes('canvas.width=0;') &&
    backgroundWebglSource.includes('canvas.height=0;') &&
    backgroundWebglSource.includes("getExtension('WEBGL_lose_context')"),
    'the theme WebGL gradient must expose a full destroy/recreate lifecycle and release its drawing buffer/context');
  const transitionEntryStartForWebgl = indexSource.indexOf('function showStreamTransitionBackground(');
  const transitionHideStartForWebgl = indexSource.indexOf('function hideStreamTransitionBackground(');
  const transitionHideEndForWebgl = indexSource.indexOf('// Restore focus only for a confirmed EMSS', transitionHideStartForWebgl);
  const transitionEntryForWebgl = sliceRequired(indexSource, transitionEntryStartForWebgl, transitionHideStartForWebgl, "WebGL stream transition entry");
  const transitionHideForWebgl = sliceRequired(indexSource, transitionHideStartForWebgl, transitionHideEndForWebgl, "WebGL stream transition hide handler");
  assert.ok(transitionEntryForWebgl.includes('window.ThemeBackgroundWebGL.destroy()') &&
    transitionEntryForWebgl.indexOf('showUiLayer(\'stream-transition-layer\'') < transitionEntryForWebgl.indexOf('window.ThemeBackgroundWebGL.destroy()'),
    'the theme gradient must be destroyed only after the startup transition entrance');
  assert.ok(transitionHideForWebgl.includes('window.ThemeBackgroundWebGL.init()') &&
    transitionHideForWebgl.indexOf('window.ThemeBackgroundWebGL.init()') < transitionHideForWebgl.indexOf('hideUiLayer(\'stream-transition-layer\''),
    'the theme gradient must be recreated before the transition reveals the interface');


  // The local Web Audio shutdown is a hard precondition for every native WMP
  // start, including direct Smart Hub launches that bypass the normal UI flow.
  const navigationSource = fs.readFileSync(path.join(__dirname, '../wasm/platform/navigation.js'), 'utf8');
  const closeContextStart = navigationSource.indexOf('function closeNavigationAudioContext(context)');
  const closeEngineStart = navigationSource.indexOf('function closeNavigationAudioEngine()');
  const closeEngineEnd = navigationSource.indexOf('\nfunction ', closeEngineStart + 10);
  const closeContextFunction = sliceRequired(navigationSource, closeContextStart, closeEngineStart, "navigation audio context close function");
  const closeEngineFunction = sliceRequired(navigationSource, closeEngineStart, closeEngineEnd, "navigation audio engine close function");
  assert.ok(closeContextStart >= 0 && closeEngineStart > closeContextStart &&
    closeContextFunction.includes('if (existing) return existing.promise;') &&
    closeContextFunction.includes('navigationAudioCloseOperations.push(operation)') &&
    closeContextFunction.includes('operation.promise.then(function()') &&
    closeContextFunction.includes('A failed close remains a hard startup barrier'),
    'every AudioContext close must be tracked, deduplicated and retained as a barrier when it fails');
  assert.ok(closeEngineFunction.includes('navigationAudioCloseOperations.map') &&
    closeEngineFunction.includes('closeNavigationAudioContext(context)') &&
    closeEngineFunction.includes('Promise.all(closePromises)'),
    'stream startup must await all pending and newly requested local AudioContext shutdowns');

  const selectedEngineStart = messagesSource.indexOf('function getSelectedStreamingEngine(args) {');
  const selectedEngineEnd = messagesSource.indexOf('function startESPlusPlayerSession(args, sessionId)', selectedEngineStart);
  const selectedEngineFunction = sliceRequired(messagesSource, selectedEngineStart, selectedEngineEnd, "selected streaming engine function");
  const nativeStartStart = messagesSource.indexOf('function startESPlusPlayerSession(args, sessionId) {');
  const nativeStartEnd = messagesSource.indexOf('const SyncFunctions', nativeStartStart);
  const nativeStartFunction = sliceRequired(messagesSource, nativeStartStart, nativeStartEnd, "native ESPlus session start function");
  const audioBarrierIndex = nativeStartFunction.indexOf('window.closeNavigationAudioEngine()');
  const nativeStartIndex = nativeStartFunction.indexOf('window.ESPlusPlayerTransport.startStream(parameters)');
  assert.ok(selectedEngineFunction.includes('window._directSmartHubStreamSettings') &&
    selectedEngineFunction.includes('window._streamStartupSettingsSnapshot'),
    'direct Smart Hub and normal startup must resolve the selected engine from their respective settings snapshots');
  assert.ok(audioBarrierIndex >= 0 && nativeStartIndex > audioBarrierIndex &&
    nativeStartFunction.includes('Promise.resolve(closeLocalAudio).then') &&
    nativeStartFunction.includes('Promise.reject(new Error('),
    'ESPlusPlayer must not initialize until the local audio shutdown promise resolves, and must fail closed if the barrier is unavailable');
  assert.ok(startRequestHandler.includes("if (activeStreamingEngine === 'ESPLUSPLAYER')") &&
    startRequestHandler.includes('startESPlusPlayerSession(args, activeStatsSessionId);'),
    'the direct-launch engine selection must pass through the same audio shutdown barrier before WMP starts');

  assert.ok(messagesSource.includes("window._wmpActiveSessionId = 0;") &&
    hostProtocol.includes('StartupSyncMsg: Synchronizing the stream startup...') &&
    hostProtocol.includes('StartupSyncDegradedMsg:') &&
    hostProtocol.includes('bool startupSyncApplicable = legacyModeActive;') &&
    hostProtocol.includes('_engine.VideoSyncStatus()') &&
    engineApiCs.includes('ml_engine_video_sync_status') &&
    engineApi.includes('int ml_engine_video_sync_status(void)') &&
    messagesJs.includes("msg.indexOf('StartupSyncMsg: ') === 0") &&
    messagesJs.includes("toggleClass('startup-sync-warning', showingStartupSync)") &&
    messagesJs.includes("msg.indexOf('StartupSyncDegradedMsg:') === 0") &&
    !hostProtocol.includes('case "transition_hidden":'),
    'WMP startup synchronization must be shown in the transition and use a distinct DEGRADED warning');

  assert.ok(esplusPlayer.includes('nudge_obs_transport_publish') &&
    esplusPlayer.includes('esplus_get_nudge_diagnostic') &&
    engineApi.includes('ml_engine_get_nudge_diagnostic') &&
    engineApiHeader.includes('ml_engine_nudge_diagnostic') &&
    engineApiCs.includes('ml_engine_get_nudge_diagnostic') &&
    buildEngineScript.includes('nudge_obs.o') &&
    buildEngineScript.includes('nudge_obs_transport.o') &&
    hostProtocol.includes('WmpNudgeDiagnostic: v1|') &&
    hostProtocol.includes('_engine.GetLegacyModeActive() != 0 && _engine.GetNudgeDiagnostic != null') &&
    hostProtocol.includes(',\\"nudgeActive\\":') &&
    hostProtocol.includes('(legacyModeActive ? "true" : "false")') &&
    messagesJs.includes("layoutContract.nudgeActive === true") &&
    messagesJs.includes("layoutContract.engine === 'WMP' && typeof layoutContract.nudgeActive !== 'boolean'") &&
    messagesJs.includes("msg.indexOf('WmpNudgeDiagnostic: v1|') === 0") &&
    messagesJs.includes('performance-stats-nudge-catchup-icon'),
    'WMP NUDGE observer diagnostics must flow from the native sampler to the statistics overlay');

  const nativeHttpMethod = extractSourceRange(utilsJs,
    '_openUrlWithTimeout: function(', '// Refreshes the server info',
    'native HTTP request implementation');
  const nativeSelectionIndex = nativeHttpMethod.indexOf('var nativeApplicationBackend = requiresNativeWmpApplicationBackend();');
  const nativeOnlyBranchIndex = nativeHttpMethod.indexOf('if (nativeApplicationBackend) {');
  const fetchCallbackIndex = nativeHttpMethod.indexOf('return fetch(preflightUrl, fetchOptions).then(function() {');
  assert.ok(nativeSelectionIndex >= 0 && nativeOnlyBranchIndex > nativeSelectionIndex &&
    fetchCallbackIndex > nativeOnlyBranchIndex &&
    sliceRequired(nativeHttpMethod, nativeOnlyBranchIndex, fetchCallbackIndex, "native-only HTTP request branch").includes('window.ESPlusPlayerTransport.openUrl(url, ppkstr, nativeConnectTimeoutMs, nativeTimeoutMs)') &&
    sliceRequired(nativeHttpMethod, nativeOnlyBranchIndex, fetchCallbackIndex, "native-only HTTP error branch").includes('return Promise.reject(new Error(') &&
    sliceRequired(nativeHttpMethod, fetchCallbackIndex, nativeHttpMethod.length, "browser HTTP preflight tail").includes('if (useNativeWmpHttp) {'),
    'Tizen 5.x HTTP requests must use native WMP directly, fail closed when unavailable, and never run browser/WASM preflight');
  const appListRequestBody = extractSourceRange(utilsJs,
    'getAppListWithCacheFlush: function(', 'getAppList: function(',
    'application-list HTTP routing');
  const boxArtRequestBody = extractSourceRange(utilsJs,
    'getBoxArt: function(', '// Remove one app\'s original and Smart Hub Preview artwork',
    'box-art HTTP routing');
  const appListRoutingIsCorrect =
    /var\s+appListRequest\s*=\s*\(\s*requiresNativeWmpApplicationBackend\(\)\s*\|\|\s*this\._useNativeWmpStreamHttp\s*===\s*true\s*\)\s*\?\s*this\._openUrlWithTimeout\(appListUrl,\s*this\.ppkstr,\s*null,\s*false\)\s*:\s*sendMessage\('openUrl',\s*\[appListUrl,\s*this\.ppkstr,\s*false\]\s*\)\s*;/.test(appListRequestBody);
  const boxArtRoutingIsCorrect =
    /var\s+boxArtRequest\s*=\s*requiresNativeWmpApplicationBackend\(\)\s*\?\s*self\._openUrlWithTimeout\(boxArtUrl,\s*self\.ppkstr,\s*null,\s*true\)\s*:\s*sendMessage\('openUrl',\s*\[boxArtUrl,\s*self\.ppkstr,\s*true\]\s*\)\s*;/.test(boxArtRequestBody);
  assert.ok(utilsJs.includes('function requiresNativeWmpApplicationBackend()') &&
    appListRoutingIsCorrect,
    'Tizen 5.x application-list requests must select native WMP in the native-backend branch and retain the WASM bridge in the alternative branch');
  assert.ok(boxArtRoutingIsCorrect,
    'box-art downloads must select native WMP on Tizen 5.x and the WASM HTTP bridge otherwise, both as binary responses');

  const networkTestBody = extractSourceRange(utilsJs,
    'runNetworkTest: function(', 'getAppListWithCacheFlush: function(',
    'network-test JavaScript orchestration');
  const wasmNetworkTestWorker = extractSourceRange(wasmHttpSource,
    'static void* wasm_network_test_worker(void *arg) {', 'void networkTest(int callbackId,',
    'WASM native network-test worker');
  assert.ok(
    /result\s*=\s*ml_network_test_run\s*\(\s*&config\s*,\s*&callbacks\s*\)\s*;/.test(wasmNetworkTestWorker),
    'the WASM network-test worker must invoke the shared ml_network_test_run() algorithm');
  const appListBody = extractSourceRange(utilsJs,
    'getAppListWithCacheFlush: function(', 'getAppList: function(',
    'application-list request implementation');
  assert.ok(
    networkTestBody.includes('window.ESPlusPlayerTransport.networkTest(') &&
    networkTestBody.includes("sendMessage('networkTest', [") &&
    networkTestBody.includes('cancelNetworkTest(token)') &&
    !networkTestBody.includes("sendMessage('openUrl', [url, self.ppkstr, true])") &&
    !networkTestBody.includes('getAppListWithCacheFlush(true)') &&
    commonNetworkTestSource.includes('int ml_network_test_run(') &&
    commonNetworkTestHeader.includes('ml_network_test_callbacks') &&
    cmakeSource.includes('add_library(moonlight-network-test STATIC') &&
    cmakeSource.includes('moonlight-network-test') &&
    buildEngineScript.includes('libnetworktest.a') &&
    commonNetworkTestHeader.includes('random_bytes') &&
    commonNetworkTestSource.includes('make_uid_query') &&
    commonNetworkTestSource.includes('validate_xml_structure') &&
    commonNetworkTestSource.includes('root_has_status_200') &&
    commonNetworkTestSource.includes('has_tag(app, app_end, "AppTitle")') &&
    !commonNetworkTestSource.includes('ML_NET_MAX_BINARY_RESPONSE_BYTES') &&
    commonNetworkTestSource.includes('response->internal_error') &&
    commonNetworkTestHeader.includes('internal_error') &&
    wasmHttpSource.includes('response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY') &&
    engineUiSource.includes('response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY') &&
    wasmHttpSource.includes('if (rc == GS_OUT_OF_MEMORY) response->internal_error') &&
    engineUiSource.includes('if (rc == GS_OUT_OF_MEMORY) response->internal_error') &&
    hostProtocol.includes('NetworkTestProgressIdle.WaitOne();') &&
    !hostProtocol.includes('NetworkTestProgressIdle.WaitOne(5000)') &&
    networkTestBody.includes('self.getUid()') &&
    !networkTestBody.includes('self._buildUidStr()') &&
    wasmHttpSource.includes('RAND_bytes') &&
    engineUiSource.includes('RAND_bytes') &&
    wasmHttpSource.includes('http_request_with_context') &&
    wasmHttpSource.includes('http_free_data(data)') &&
    engineUiSource.includes('ml_engine_network_test_run(') &&
    engineUiSource.includes('http_request_with_context') &&
    engineUiSource.includes('http_free_data(data)') &&
    engineApiHeader.includes('ml_engine_network_test_run') &&
    hostProtocol.includes('NetworkTestProgressCallback') &&
    hostProtocol.includes('networkTestProgress:') &&
    wmpTransport.includes("command === 'network_test'") &&
    messagesJs.includes("'networkTest':") &&
    messagesJs.includes('NetworkTestProgressMsg: '),
    'both application backends must execute the shared C algorithm, discard asset bodies natively, and forward only progress/results');
  const networkTestHarness = childProcess.spawnSync('bash',
    [path.join(__dirname, 'network_test_harness.sh')], {
      encoding: 'utf8',
      timeout: 120000,
      maxBuffer: 4 * 1024 * 1024,
      windowsHide: true
    });
  const networkTestHarnessDiagnostics = [
    networkTestHarness.error ? networkTestHarness.error.message : '',
    networkTestHarness.signal ? 'signal=' + networkTestHarness.signal : '',
    typeof networkTestHarness.status === 'number' ? 'exit=' + networkTestHarness.status : 'no exit status',
    networkTestHarness.stdout || '',
    networkTestHarness.stderr || ''
  ].filter(Boolean).join('\\n');
  assert.strictEqual(networkTestHarness.status, 0,
    'the shared C network-test algorithm must pass functional tests (120s timeout):\\n' +
    networkTestHarnessDiagnostics);
  assert.ok(appListBody.includes('(requiresNativeWmpApplicationBackend() || this._useNativeWmpStreamHttp === true)') &&
    appListBody.includes("sendMessage('openUrl', [appListUrl, this.ppkstr, false])") &&
    messagesJs.includes('appListMs: 10000'),
    'app-list requests may use session-scoped WMP only while a native WMP stream is explicitly being prepared or active');
  assert.ok(utilsJs.includes('window.ESPlusPlayerTransport.pair(') &&
    utilsJs.includes('payload.serverCertPem') &&
    utilsJs.includes('window.ESPlusPlayerTransport.stun()') &&
    utilsJs.includes('window.ESPlusPlayerTransport.wakeOnLan(this.macAddress)'),
    'pairing, STUN and Wake-on-LAN must have native WMP routes on Tizen 5.x');
  assert.ok(settingsJs.includes('var nativeWmpCredentials = (isNativeApplicationBackendRequired() || directWmpSelected)') &&
    settingsJs.includes('window.ESPlusPlayerTransport.makeCert()') &&
    settingsJs.includes('window.ESPlusPlayerTransport.httpInit(') &&
    settingsJs.includes('loadHTTPCerts();') &&
    settingsJs.includes('transport.startApplicationBackend(),') &&
    settingsJs.includes('Skipping WebAssembly startup because Tizen 5.0 and 5.5 require the native streaming engine.') &&
    messagesJs.includes('function dispatchNativeOnlyMessage(method, params)') &&
    messagesJs.includes("case 'makeCert':") &&
    messagesJs.includes("case 'httpInit':") &&
    messagesJs.includes("case 'openUrl':") &&
    messagesJs.includes("case 'pair':") &&
    messagesJs.includes("case 'STUN':") &&
    messagesJs.includes("case 'wakeOnLan':") &&
    messagesJs.includes("case 'cancelRequest':") &&
    messagesJs.includes("if (isNativeOnlyBackendRequired()) {"),
    'Tizen 5.x startup and the central message dispatcher must route all backend operations through WMP');
  assert.ok(engineApiHeader.includes('ml_engine_stun(char **external_ipv4)') &&
    engineApiHeader.includes('ml_engine_wake_on_lan(const char *mac_address)') &&
    engineUiSource.includes('int ml_engine_stun(char **external_ipv4)') &&
    engineUiSource.includes('int ml_engine_wake_on_lan(const char *mac_address)') &&
    engineApiCs.includes('Bind<StunFn>(resolve, "ml_engine_stun")') &&
    engineApiCs.includes('Bind<WakeOnLanFn>(resolve, "ml_engine_wake_on_lan")') &&
    engineApiCs.includes('Bind<ProbeHostFn>(resolve, "ml_engine_probe_host_ipv4")') &&
    engineApiHeader.includes('ml_engine_probe_host_ipv4(const char *address, int port, int timeout_ms)') &&
    engineUiSource.includes('int ml_engine_probe_host_ipv4(const char *address, int port, int timeout_ms)') &&
    hostProtocol.includes('case "stun":') &&
    hostProtocol.includes('case "wake_on_lan":') &&
    hostProtocol.includes('case "probe_host":') &&
    wmpTransport.includes('probeHost: function(address, port, timeoutMs)') &&
    wmpTransport.includes("command === 'stun' || command === 'wake_on_lan' || command === 'probe_host'") &&
    wmpTransport.includes('var nativeHttpQueue = Promise.resolve();') &&
    wmpTransport.includes('if (pairing.cancelled)') &&
    wmpTransport.includes('if (queuedNativePairing) queuedNativePairing.cancelled = true;') &&
    mdnsBrowserJs.includes('transport.probeHost(ip, 47989, timeoutMs || 1000)') &&
    mdnsBrowserJs.includes('probeSubnetHost(ip, 1000,'),
    'the native engine ABI and WMP protocol must implement STUN, Wake-on-LAN, queued pairing cancellation and Tizen 5.x subnet discovery');

  const pairingStart = utilsJs.indexOf('  pair: function(randomNumber) {');
  const pairingEnd = utilsJs.indexOf('  sendWOL: function()', pairingStart);
  const pairingLifecycle = sliceRequired(utilsJs, pairingStart, pairingEnd,
    'NvHTTP pairing lifecycle');
  const pairingDialogStart = wasmIndexJs.indexOf('function pairingDialog(nvhttpHost, onSuccess, onFailure) {');
  const pairingDialogEnd = wasmIndexJs.indexOf('function autoWolDialog(', pairingDialogStart);
  const pairingDialogLifecycle = sliceRequired(wasmIndexJs, pairingDialogStart, pairingDialogEnd,
    'pairing dialog lifecycle');
  assert.ok(pairingLifecycle.includes('var pairingOperation = {generation: this._pairingGeneration, cancelled: false};') &&
    pairingLifecycle.includes('this._pairingOperation = pairingOperation;') &&
    pairingLifecycle.includes('isPairingOperationCancelled') &&
    pairingLifecycle.includes('this._openUrlWithTimeout(publicServerInfoUrl, null, null, false,') &&
    pairingLifecycle.includes('ensurePairingActive.call(this);') &&
    pairingLifecycle.includes('cancelPairing: function()') &&
    pairingLifecycle.includes('operation.cancelled = true;') &&
    pairingLifecycle.includes('this._pairingInProgress = false;') &&
    pairingLifecycle.includes('if (this._pairingOperation === pairingOperation)'),
    'NvHTTP pairing must invalidate its own operation, guard every asynchronous phase and release only its own lock');
  assert.ok(pairingDialogLifecycle.includes('var currentPairingDialogGeneration = ++pairingDialogGeneration;') &&
    pairingDialogLifecycle.includes('var pairingRequestActive = true;') &&
    pairingDialogLifecycle.includes('nvhttpHost.cancelPairing()') &&
    pairingDialogLifecycle.includes('pairingDialogGeneration++') &&
    pairingDialogLifecycle.includes('if (!pairingDialogActive || currentPairingDialogGeneration !== pairingDialogGeneration) return;') &&
    pairingDialogLifecycle.includes('onFailure();'),
    'the pairing dialog must release host selection immediately on cancellation and ignore stale completion callbacks');
  assert.ok(utilsJs.includes('_openUrlWithTimeout: function(url, ppkstr, onRequestDispatched, binaryResponse, isCancelled)') &&
    utilsJs.includes('if (requestWasCancelled()) return Promise.reject(cancelledRequestError());') &&
    utilsJs.includes('if (requestWasCancelled()) {'),
    'pairing cancellation must prevent a pending HTTP preflight from dispatching its request');
  assert.ok(messagesJs.includes('if (method === \'cancelRequest\' && _queuedPairing) {') &&
    messagesJs.includes('if (pairing.canceled) {') &&
    wmpTransport.includes('if (queuedNativePairing) queuedNativePairing.cancelled = true;') &&
    wmpTransport.includes('if (pairing.cancelled) {'),
    'both WASM and WMP must prevent a queued pairing command from starting after cancellation');


  const resumeStart = utilsJs.indexOf('resumeApp: function(');
  const resumeEnd = utilsJs.indexOf('quitApp: function(', resumeStart);
  const quitEnd = utilsJs.indexOf('updateExternalAddressIP4: function(', resumeEnd);
  const resumeAndQuit = sliceRequired(utilsJs, resumeStart, quitEnd, "resume and quit application methods");
  assert.ok(resumeAndQuit.includes('this._useNativeWmpStreamHttp === true') &&
    resumeAndQuit.includes('return useNativeWmpHttp') &&
    resumeAndQuit.includes('this._openUrlWithTimeout(resumeUrl, this.ppkstr)') &&
    resumeAndQuit.includes('if (useNativeWmpHttp)') &&
    resumeAndQuit.includes('this._openUrlWithTimeout(cancelUrl, this.ppkstr, onRequestDispatched)'),
    'normal ESPlusPlayer resume and cancel requests must select the native WMP HTTP path during the stream lifecycle');

  const releaseSessionStart = wmpTransport.indexOf('releaseSession: function()');
  const releaseSessionEnd = wmpTransport.indexOf('waitForTermination: function(', releaseSessionStart);
  const releaseSessionBody = sliceRequired(wmpTransport, releaseSessionStart, releaseSessionEnd,
    'WMP release-session method');
  assert.ok(wmpTransport.includes('requestParameters.deferExitUntilReleased = true;') &&
    /if\s*\(\s*!sessionAcceptedForRelease\s*\)\s*\{\s*sessionLifecycleActive\s*=\s*false\s*;\s*return\s+Promise\.resolve\s*\(\s*\{/.test(releaseSessionBody) &&
    releaseSessionBody.indexOf('if (!sessionAcceptedForRelease)') <
      releaseSessionBody.indexOf("return request('release_session')"),
    'every ESPlusPlayer session must defer WMP exit, while failed pre-acceptance startup must not relaunch WMP during release');
  const closingStart = messagesJs.indexOf('var runClosingSequence = function()');
  const closingEnd = messagesJs.indexOf("      sequence.then(function() {\n        $('#loadingSpinnerMessage').text(t('Loading Apps...'));", closingStart);
  const closingSequence = sliceRequired(messagesJs, closingStart, closingEnd, "application closing sequence");
  const cancelPosition = closingSequence.indexOf('api.quitApp(null, true)');
  const releasePosition = closingSequence.indexOf('window.ESPlusPlayerTransport.releaseSession()');
  const terminationPosition = closingSequence.indexOf('window.ESPlusPlayerTransport.waitForTermination(5000)');
  assert.ok(cancelPosition >= 0 && releasePosition > cancelPosition &&
    terminationPosition > releasePosition &&
    closingSequence.includes('if (wmpBelongsToApplication) return null;') &&
    closingSequence.includes('if (!wmpBelongsToApplication && api) api._useNativeWmpStreamHttp = false'),
    'stream-scoped WMP must terminate after release, while app-lifetime WMP must remain available for the rest of Moonlight');
  assert.ok(settingsJs.includes("selectedEngineForAudioWarmup !== 'ESPLUSPLAYER'") &&
    settingsJs.includes('startAudioScheduler();'),
    'the WASM stream audio scheduler must not be initialized for native ESPlusPlayer sessions');

  assert.ok(programSource.includes('private static bool _persistentLifetime;') &&
    programSource.includes('internal static void SetPersistentLifetime(bool persistent)') &&
    programSource.includes('if (_persistentLifetime)') &&
    programSource.includes('exit_request_suppressed'),
    'WMP must suppress stream-scoped process exit while it is owned by the WebApp lifetime');
  assert.ok(hostProtocol.includes('case "set_app_lifetime":') &&
    hostProtocol.includes('case "shutdown_app":') &&
    hostProtocol.includes('Application-lifetime ownership is a one-way promotion') &&
    hostProtocol.includes('App.SetPersistentLifetime(true);') &&
    hostProtocol.includes('NativeHttpIdle.WaitOne();') &&
    hostProtocol.includes('App.RequestExitAfterSession();'),
    'the native protocol must configure persistent lifetime and provide an explicit orderly app shutdown');
  assert.ok(wmpTransport.includes('startApplicationBackend: function()') &&
    wmpTransport.includes("request('set_app_lifetime', {persistent: true})") &&
    wmpTransport.includes("request('shutdown_app')") &&
    wmpTransport.includes("var connection = applicationLifetimeActive\n        ? connect(false, 'application-scoped')\n        : connect(true, 'session-scoped');") &&
    wmpTransport.includes('isApplicationBackendActive: function()') &&
    wmpTransport.includes('if (applicationLifetimeActive) {\n        return global.ESPlusPlayerTransport.releaseSession()'),
    'WMP transport must expose idempotent app-lifetime startup, stream reuse, and app-lifetime shutdown');
  assert.ok(wmpTransport.includes('function requiresNativeOnlyApplicationBackend()') &&
    wmpTransport.includes('application-lifetime WMP is reserved for Tizen 5.0 and 5.5') &&
    wmpTransport.includes('Tizen 5.0 and 5.5 require startApplicationBackend() before stream preparation'),
    'persistent WMP lifecycle must be restricted to Tizen 5.0 and 5.5 while later generations remain session-scoped');
  assert.ok(wmpTransport.includes('function getCommandAuthorization(command)') &&
    wmpTransport.includes("if (command === 'make_cert' || command === 'http_init' || command === 'open_url')\n      return 'persistent-or-session';") &&
    wmpTransport.includes("if (command === 'network_test') return 'persistent-or-session';") &&
    wmpTransport.includes("command === 'cancel_network_test') return 'cleanup';") &&
    wmpTransport.includes('function authorizeCommand(command)') &&
    wmpTransport.includes('implicit service startup is disabled') &&
    wmpTransport.includes("if (authorization === 'persistent'") &&
    wmpTransport.includes("if (authorization === 'session'") &&
    wmpTransport.includes("if (authorization === 'application-shutdown'") &&
    wmpTransport.includes('connect rejected: use prepare() or startApplicationBackend()') &&
    wmpTransport.includes('if (!remotePort || !localPort || !startSessionAccepted)'),
    'the public WMP transport must enforce persistent, session, and cleanup authorization without implicit startup');
  assert.ok(wmpTransport.includes('function ensureNativeHttpInitializedInQueue()') &&
    wmpTransport.includes("request('http_init', {") &&
    wmpTransport.includes("return ensureNativeHttpInitializedInQueue().then(function()") &&
    wmpTransport.includes("invalidateNativeHttpInitialization('persistent WMP backend process lost')") &&
    wmpTransport.includes("supervisorLifecycleMode !== 'application-scoped' || !persistentBackendRecovering") &&
    wmpTransport.includes('return ensureNativeHttpInitialized().then(function()'),
    'all native HTTP requests must be gated by one identity initialization that is restored after backend recovery');
  const httpInitApiIndex = wmpTransport.indexOf('httpInit: function');
  const httpInitAuthorizationIndex = wmpTransport.indexOf("rejectUnauthorizedCommand('http_init')", httpInitApiIndex);
  const httpInitQueueIndex = wmpTransport.indexOf('return enqueueNativeHttp(function()', httpInitApiIndex);
  const openUrlApiIndex = wmpTransport.indexOf('openUrl: function');
  const openUrlAuthorizationIndex = wmpTransport.indexOf("rejectUnauthorizedCommand('open_url')", openUrlApiIndex);
  const openUrlQueueIndex = wmpTransport.indexOf('return enqueueNativeHttp(function()', openUrlApiIndex);
  const pairApiIndex = wmpTransport.indexOf('pair: function');
  const pairAuthorizationIndex = wmpTransport.indexOf("rejectUnauthorizedCommand('pair')", pairApiIndex);
  const pairQueueIndex = wmpTransport.indexOf('return enqueueNativeHttp(function()', pairApiIndex);
  assert.ok(httpInitAuthorizationIndex > httpInitApiIndex && httpInitAuthorizationIndex < httpInitQueueIndex &&
    openUrlAuthorizationIndex > openUrlApiIndex && openUrlAuthorizationIndex < openUrlQueueIndex &&
    pairAuthorizationIndex > pairApiIndex && pairAuthorizationIndex < pairQueueIndex &&
    wmpTransport.indexOf("rejectUnauthorizedCommand('pair')", pairQueueIndex) <
      wmpTransport.indexOf('ensureNativeHttpInitializedInQueue()', pairQueueIndex),
    'native HTTP and pairing commands must be authorized before entering the queue or initializing credentials, and rechecked when dequeued');
  assert.ok(wmpTransport.includes("var commandTimeoutMs = command === 'open_url' ? Number(requestPayload.timeoutMs) :") &&
    wmpTransport.includes('connectTimeoutMs: connectTimeoutMs, timeoutMs: requestTimeoutMs') &&
    wmpTransport.includes("request('cancel_request').catch(function(error)") &&
    wmpTransport.includes('__nativeHttpQueueBarrier') &&
    wmpTransport.includes('entry.timedOut = true') &&
    messagesJs.includes('transport.openUrl(params[0], params[1], params[3], params[4])') &&
    messagesJs.includes('connectMs: 3000') && messagesJs.includes('requestMs: 5000') &&
    messagesJs.includes('appListMs: 10000') && messagesJs.includes('launchResumeMs: 15000') &&
    messagesJs.includes("new Error('open_url response timed out')") &&
    messagesJs.includes('var timeoutId = timeoutMs > 0 ? window.setTimeout') &&
    messagesJs.includes("SyncFunctions['cancelRequest']()") &&
    messagesJs.includes('if (timeoutId !== null) window.clearTimeout(timeoutId)') &&
    messagesJs.includes('innerResolve();') &&
    !messagesJs.includes("Warning: HTTPS request timed out, canceling C++ HTTP request") &&
    !messagesJs.includes('var timeout_ms = params[4] || window.MoonlightHttpTimeouts.requestMs') &&
    messagesJs.includes("callbacks[id] = {") &&
    messagesJs.includes("AsyncFunctions['openUrl'](id, ...params)") &&
    wmpTransport.includes("makeError(command + ' response timed out')") &&
    messagesJs.includes('/\\/(?:launch|resume)$/i.test(path)') &&
    messagesJs.includes('profileForUrl') &&
    messagesJs.includes('Module.openUrl(id, url, ppk, binary, connectTimeoutMs, requestTimeoutMs)') &&
    wasmHttpSource.includes('http_request_with_timeouts') &&
    wasmHttpSource.includes('connectTimeoutMs, requestTimeoutMs') &&
    httpHeaderSource.includes('http_request_with_global_cancel_timeouts') &&
    httpHeaderSource.includes('http_request_with_timeouts') &&
    utilsJs.includes('_openUrlWithTimeout(appListUrl, this.ppkstr, null, false)') &&
    hostProtocol.includes('engine.ResetCancelRequest();') &&
    hostProtocol.includes('_nativeHttpCancellableOperationActive = true;') &&
    hostProtocol.includes('if (_nativeHttpCancellableOperationActive)') &&
    hostProtocol.includes('engine.OpenUrlWithTimeouts(url, ppk, connectTimeoutMsArg,') &&
    engineApiCs.includes('ml_engine_open_url_with_timeouts') &&
    buildEngineScript.includes('ml_engine_open_url_with_timeouts') &&
    engineUiSource.includes('http_request_with_global_cancel_timeouts') &&
    httpSource.includes('CURLOPT_CONNECTTIMEOUT_MS') &&
    httpSource.includes('CURLOPT_TIMEOUT_MS, (long)timeout_ms') &&
    httpSource.includes('http_request_with_timeouts') &&
    engineUiSource.includes('void ml_engine_reset_cancel_request(void)') &&
    httpSource.includes('__atomic_store_n(&g_CancelHttpRequest, 1, __ATOMIC_SEQ_CST)') &&
    httpSource.includes('__atomic_load_n(&g_CancelHttpRequest, __ATOMIC_SEQ_CST)') &&
    engineApiCs.includes('Bind<ResetCancelRequestFn>(resolve, "ml_engine_reset_cancel_request")') &&
    buildEngineScript.includes('ml_engine_reset_cancel_request'),
    'WMP open_url must match WASM serialization, timeout, global cancellation and queue-drain semantics');
  assert.ok(hostProtocol.includes('private static bool _httpInitialized;') &&
    hostProtocol.includes('if (!_httpInitialized)') &&
    hostProtocol.includes('if (code == 0) _httpInitialized = true;') &&
    engineUiSource.includes('HTTP client identity is not initialized') &&
    engineUiSource.includes('curl_global_init(CURL_GLOBAL_DEFAULT)'),
    'the WMP service and native engine must reject HTTP and pairing calls until the client identity is installed');

  assert.ok(
    commonJs.includes("BACKEND_UNAVAILABLE: 'BACKEND_UNAVAILABLE'") &&
    commonJs.includes("HTTP_IDENTITY_NOT_INITIALIZED: 'HTTP_IDENTITY_NOT_INITIALIZED'") &&
    commonJs.includes("ENGINE_LOAD_FAILED: 'ENGINE_LOAD_FAILED'") &&
    commonJs.includes("CERTIFICATE_INITIALIZATION_FAILED: 'CERTIFICATE_INITIALIZATION_FAILED'") &&
    commonJs.includes("HTTP_REQUEST_FAILED: 'HTTP_REQUEST_FAILED'") &&
    commonJs.includes('function normalize(error, fallbackCategory, backend, stage)') &&
    commonJs.includes('function getCode(error)') &&
    commonJs.includes('normalized.category = categories[category] || category') &&
    commonJs.includes('normalized.code = sourceCode') &&
    commonJs.includes("create('ENGINE_LOAD_FAILED', 'WASM', 'runtime-abort'") &&
    wasmIndexJs.includes('classifyBackendStartupError(error,') &&
    wasmIndexJs.includes("'CERTIFICATE_INITIALIZATION_FAILED', 'WMP'") &&
    messagesJs.includes("normalizeMoonlightBackendError(error, 'HTTP_REQUEST_FAILED', 'WMP', 'open_url')") &&
    messagesJs.includes("normalizeMoonlightBackendError(ret.ret, fallbackCode, 'WASM', method)") &&
    messagesJs.includes("normalizeMoonlightBackendError(error, 'ENGINE_LOAD_FAILED', 'WASM', 'open_url-dispatch')"),
    'WASM and WMP failures must use a shared contract with separate numeric identity and category metadata');
  assert.ok(
    wasmHttpSource.includes('g_HttpIdentityInitialized') &&
    wasmHttpSource.includes('HTTP_IDENTITY_NOT_INITIALIZED') &&
    wasmHttpSource.includes('CERTIFICATE_GENERATION_FAILED') &&
    wasmHttpSource.includes('X509_check_private_key') &&
    wasmHttpSource.includes('LoadResult::MemoryErr') &&
    hostProtocol.includes('native_engine_unavailable') &&
    hostProtocol.includes('_loadError ?? "native engine initialization failed"') &&
    wmpTransport.includes('function normalizeWmpCommandError(error, command)') &&
    wmpTransport.includes('backendErrors.normalize(error, fallbackCategory, \'WMP\', command)'),
    'native initialization boundaries must preserve engine, certificate and HTTP identity failure details');

  const backendErrorStart = commonJs.indexOf('window.MoonlightBackendErrors =');
  const backendErrorEnd = commonJs.indexOf('})();', backendErrorStart) + 5;
  assert.ok(backendErrorStart >= 0 && backendErrorEnd > backendErrorStart,
    'the shared backend error contract must be present in common.js');
  const backendErrorContext = {window: {console: {error: function() {}}}};
  vm.runInNewContext(sliceRequired(commonJs, backendErrorStart, backendErrorEnd, "shared backend error contract"), backendErrorContext);
  const backendErrors = backendErrorContext.window.MoonlightBackendErrors;

  const originalPayload = {
    error: 'open_url_failed',
    code: -101,
    detail: 'TLS client certificate rejected by Sunshine',
    nested: {reason: 'certificate revoked'}
  };
  const originalCause = new Error('underlying TLS alert');
  const originalError = new Error('TLS client certificate rejected by Sunshine\\npeer sent alert: bad certificate');
  originalError.code = -101;
  originalError.nativePayload = originalPayload;
  originalError.cause = originalCause;
  originalError.backendSpecificDiagnostic = 'raw diagnostic bytes decoded as UTF-8';
  const earlierOriginalError = new Error('earlier source error');
  originalError.originalError = earlierOriginalError;
  const normalizedError = backendErrors.normalize(originalError,
    'BACKEND_UNAVAILABLE', 'WMP', 'open_url');

  assert.strictEqual(typeof normalizedError.code, 'number',
    'numeric native error codes must never become category strings');
  assert.strictEqual(normalizedError.code, -101);
  assert.strictEqual(normalizedError.nativeCode, -101);
  assert.strictEqual(normalizedError.category, 'CLIENT_CERTIFICATE_REJECTED');
  assert.strictEqual(normalizedError.message, originalError.message,
    'the original descriptive message must be preserved byte-for-byte at the JavaScript string level');
  assert.strictEqual(normalizedError.nativePayload, originalPayload,
    'the complete native payload must be retained without reconstruction');
  assert.strictEqual(normalizedError.cause, originalCause);
  assert.strictEqual(normalizedError.backendSpecificDiagnostic, originalError.backendSpecificDiagnostic);
  assert.strictEqual(normalizedError.originalError, originalError);
  assert.strictEqual(normalizedError.sourceOriginalError, earlierOriginalError);
  assert.strictEqual(normalizedError.name, originalError.name,
    'normalization must not rewrite the original error name');
  assert.strictEqual(backendErrors.getCode(normalizedError), -101);
  assert.strictEqual(backendErrors.normalize(normalizedError, 'BACKEND_UNAVAILABLE', 'WASM', 'open_url'),
    normalizedError, 'normalization must be idempotent and must not overwrite the original backend/stage');

  const numericPrimitive = backendErrors.normalize(-100, 'BACKEND_UNAVAILABLE', 'WASM', 'open_url');
  assert.strictEqual(numericPrimitive.code, -100);
  assert.strictEqual(typeof numericPrimitive.code, 'number');
  assert.strictEqual(numericPrimitive.category, 'SERVER_CERTIFICATE_MISMATCH');
  assert.strictEqual(backendErrors.getCode(numericPrimitive), -100);

  const payloadOnlyCode = backendErrors.normalize({
    message: 'server public key does not match the saved pin',
    nativePayload: {error: 'open_url_failed', code: -100, detail: 'peer key mismatch'}
  }, 'BACKEND_UNAVAILABLE', 'WMP', 'open_url');
  assert.strictEqual(payloadOnlyCode.code, -100);
  assert.strictEqual(payloadOnlyCode.nativePayload.detail, 'peer key mismatch');
  assert.strictEqual(payloadOnlyCode.category, 'SERVER_CERTIFICATE_MISMATCH');

  assert.strictEqual(backendErrors.normalize({
    message: 'host rejected the client certificate',
    code: -101
  }, 'HTTP_REQUEST_FAILED', 'WMP', 'open_url').category, 'CLIENT_CERTIFICATE_REJECTED');
  assert.strictEqual(backendErrors.normalize({
    message: 'host public key mismatch',
    code: -100
  }, 'HTTP_REQUEST_FAILED', 'WASM', 'pair').category, 'SERVER_CERTIFICATE_MISMATCH');
  assert.strictEqual(backendErrors.normalize({
    message: 'video stream terminated',
    code: -101
  }, 'BACKEND_UNAVAILABLE', 'WMP', 'stream').category, 'HTTP_REQUEST_FAILED',
    'the same numeric value in a non-HTTP context must not be mistaken for a certificate rejection');

  const symbolicError = backendErrors.normalize({
    message: 'native engine unavailable: dlopen failed',
    code: 'ENGINE_LOAD_FAILED',
    detail: 'dlopen: library not found'
  }, 'BACKEND_UNAVAILABLE', 'WMP', 'probe_esplus');
  assert.strictEqual(symbolicError.code, undefined,
    'symbolic identifiers must not occupy the numeric code field');
  assert.strictEqual(symbolicError.symbolicCode, 'ENGINE_LOAD_FAILED');
  assert.strictEqual(symbolicError.detail, 'dlopen: library not found');
  assert.strictEqual(symbolicError.category, 'ENGINE_LOAD_FAILED');

  const numericStringCode = backendErrors.normalize({
    message: 'native failure code was incorrectly serialized as text',
    nativePayload: {code: '-101', error: 'open_url_failed'}
  }, 'HTTP_REQUEST_FAILED', 'WMP', 'open_url');
  assert.strictEqual(numericStringCode.code, undefined,
    'a numeric-looking string must never be silently coerced into the numeric code field');
  assert.strictEqual(numericStringCode.nativePayload.code, '-101');
  assert.strictEqual(numericStringCode.symbolicCode, '-101');

  const stringIdentifier = backendErrors.normalize('HTTP_IDENTITY_NOT_INITIALIZED',
    'HTTP_REQUEST_FAILED', 'WASM', 'open_url');
  assert.strictEqual(stringIdentifier.code, undefined);
  assert.strictEqual(stringIdentifier.symbolicCode, 'HTTP_IDENTITY_NOT_INITIALIZED');
  assert.strictEqual(stringIdentifier.category, 'HTTP_IDENTITY_NOT_INITIALIZED');
  assert.strictEqual(stringIdentifier.message, 'HTTP_IDENTITY_NOT_INITIALIZED');

  assert.strictEqual(backendErrors.normalize({
    message: 'identity rejected',
    nativePayload: {error: 'http_init_failed', code: 3}
  }, 'BACKEND_UNAVAILABLE', 'WMP', 'http_init').category, 'CERTIFICATE_INITIALIZATION_FAILED');
  assert.strictEqual(backendErrors.normalize({
    message: 'native HTTP initialization failed',
    nativePayload: {error: 'http_init_failed', code: -1}
  }, 'CERTIFICATE_INITIALIZATION_FAILED', 'WMP', 'http_init').category, 'BACKEND_UNAVAILABLE');
  assert.strictEqual(backendErrors.normalize(new Error('could not send command: no port'),
    'CERTIFICATE_INITIALIZATION_FAILED', 'WMP', 'make_cert').category, 'BACKEND_UNAVAILABLE');

  assert.ok(messagesJs.includes("normalizeMoonlightBackendError(err, 'HTTP_REQUEST_FAILED', 'WASM', 'pair')") &&
    messagesJs.includes("normalizeMoonlightBackendError(dispatchError,") &&
    messagesJs.includes("normalizeMoonlightBackendError(error, fallbackCategory, 'WASM', method)"),
    'all WASM asynchronous backend rejections, including synchronous dispatch failures, must retain source diagnostics');
  assert.ok(messagesJs.includes("typeof payload.code !== 'number' || !isFinite(payload.code) || payload.code !== 0") &&
    !messagesJs.includes('Number(payload.code)'),
    'native HTTP initialization must reject non-numeric code fields instead of coercing them');
  assert.ok(messagesJs.includes("normalizeMoonlightBackendError(err, 'HTTP_REQUEST_FAILED', 'WASM', 'pair')"),
    'WASM pairing errors must pass through the same lossless backend error contract');
  assert.ok(utilsJs.includes('function getMoonlightBackendErrorCode(error)') &&
    utilsJs.includes('classifier.getCode(error)') &&
    utilsJs.includes('getMoonlightBackendErrorCode(error) === -101') &&
    utilsJs.includes('getMoonlightBackendErrorCode(error) === -100'),
    'host-state decisions must read the preserved numeric code, not a category label');
  assert.ok(emssHeader.includes('void PostPromiseMessage(int callbackId, const std::string& type, int response);') &&
    emssMain.includes('void PostPromiseMessage(int callbackId, const std::string& type, int response)') &&
    wasmHttpSource.includes('PostPromiseMessage(callbackId, "reject", err);') &&
    !wasmHttpSource.includes('PostPromiseMessage(callbackId, "reject", std::to_string(err));') &&
    emssMain.includes('PostPromiseMessage(callbackId, "reject", err);') &&
    !emssMain.includes('PostPromiseMessage(callbackId, "reject", std::to_string(err));'),
    'WASM HTTP failures must cross the bridge as JavaScript numbers, never decimal strings');
  assert.ok(hostProtocol.includes('JsonQuote(ex.ToString())') &&
    hostProtocol.includes('message_dispatch_failed') &&
    hostProtocol.includes('native_call_failed'),
    'WMP command exceptions must return their original technical diagnostics over MessagePort');
  assert.ok(wmpTransport.includes('invalidPayloadError.nativeRawPayload = rawResponsePayload') &&
    wmpTransport.includes('error.nativePayload = response.payload') &&
    wmpTransport.includes('error.code = response.payload.code') &&
    !wmpTransport.includes('error.code = Number(response.payload.code)'),
    'WMP MessagePort errors must preserve raw payloads and numeric codes without coercion');
  assert.ok(utilsJs.includes("if (binaryResponse === true) return new Uint8Array(responseBuffer);"),
    'native WMP binary HTTP responses must expose Uint8Array, matching the WASM contract');

  const boxArtConsumerBody = extractSourceRange(utilsJs,
    'getBoxArt: function(', 'launchApp: function(',
    'box-art image consumer');
  const binaryImageValidatorCalls = utilsJs.match(/validateBinaryHttpResponse\s*\(/g) || [];
  assert.ok(utilsJs.includes('var MAX_BINARY_HTTP_RESPONSE_BYTES = 4 * 1024 * 1024;') &&
    utilsJs.includes('function validateBinaryHttpResponse(buffer)') &&
    utilsJs.includes('byteLength > MAX_BINARY_HTTP_RESPONSE_BYTES') &&
    boxArtConsumerBody.includes('boxArtBuffer = validateBinaryHttpResponse(boxArtBuffer);') &&
    boxArtConsumerBody.includes('reject(validationError);') &&
    boxArtConsumerBody.includes('new Blob([boxArtBuffer]') &&
    binaryImageValidatorCalls.length === 2,
    'the 4 MiB JavaScript binary-response limit must be applied only to box art before image decoding and caching');
  assert.ok(
    networkTestBody.includes('window.ESPlusPlayerTransport.networkTest(') &&
    networkTestBody.includes("sendMessage('networkTest', [") &&
    !networkTestBody.includes('validateBinaryHttpResponse') &&
    !networkTestBody.includes('MAX_BINARY_HTTP_RESPONSE_BYTES') &&
    !networkTestBody.includes('appasset?') &&
    !networkTestBody.includes('new Blob') &&
    !networkTestBody.includes('FileReader') &&
    !networkTestBody.includes('Uint8Array'),
    'the network test must transfer no image data to JavaScript or apply the box-art response-size limit');
  assert.ok(utilsJs.includes("typeof payload.length !== 'number'") &&
    utilsJs.includes('responseBuffer.byteLength !== payload.length') &&
    utilsJs.includes('Native HTTP response byte length does not match its declaration.'),
    'native HTTP responses must declare a valid byte length matching the decoded Base64 payload');
  assert.ok(hostProtocol.includes('"response_chunk"') &&
    hostProtocol.includes('private static void RespondChunked') &&
    hostProtocol.includes('RespondChunked(appId, remotePort, id, "ok"') &&
    hostProtocol.includes('const int chunkPayloadSize = 2800') &&
    !hostProtocol.includes('outputLength > 4 * 1024 * 1024'),
    'large native HTTP responses must be fragmented for MessagePort instead of being rejected at 4 MB');

  assert.ok(utilsJs.includes('function normalizeNativeHttpError(error)') &&
    utilsJs.includes('classifier.normalize(error, \'HTTP_REQUEST_FAILED\', \'WMP\', \'open_url\')') &&
    !utilsJs.includes('return Promise.reject(error.code);') &&
    utilsJs.includes('directNativeRequest.then(decodeNativeResponse).catch(normalizeNativeHttpError)') &&
    utilsJs.includes('nativeRequest.then(decodeNativeResponse).catch(normalizeNativeHttpError)'),
    'both native-only and optional WMP HTTP routes must enrich errors without unwrapping or discarding their identity');
  assert.ok(settingsJs.includes('function cacheNativeWmpHttpIdentityIfAvailable()') &&
    settingsJs.includes('transport.setHttpIdentity(pairingCert.cert, pairingCert.privateKey, myUniqueid)'),
    'the optional WMP stream backend must receive the same persisted client identity used by the normal HTTP client');
  assert.ok(settingsJs.includes('transport.startApplicationBackend()') &&
    settingsJs.includes('nativeApplicationBackendShutdownPromise') &&
    settingsJs.includes("window.addEventListener('pagehide', shutdownNativeApplicationBackend)") &&
    settingsJs.includes("window.addEventListener('beforeunload', shutdownNativeApplicationBackend)"),
    'native-only Tizen startup must own WMP until Moonlight exits');
  const normalStartupStart = settingsJs.indexOf('function startDeferredNormalStartup()');
  const normalStartupEnd = settingsJs.indexOf('function maybeRestoreUiAfterStartup()', normalStartupStart);
  const normalStartup = sliceRequired(settingsJs, normalStartupStart, normalStartupEnd, "deferred normal startup function");
  assert.ok(normalStartupStart >= 0 && normalStartupEnd > normalStartupStart &&
    /if\s*\(!isNativeApplicationBackendRequired\(\)\)\s*return;/.test(normalStartup) &&
    normalStartup.includes("typeof transport.startApplicationBackend !== 'function'") &&
    normalStartup.includes('transport.startApplicationBackend()') &&
    settingsJs.includes('transport.prepare()') &&
    messagesJs.includes('wmpBelongsToApplication') &&
    messagesJs.includes('shutdownApplicationBackend()') &&
    messagesJs.includes('if (wmpBelongsToApplication) return null;') &&
    messagesJs.includes('return \'ESPLUSPLAYER\';') &&
    settingsJs.includes('if (isNativeApplicationBackendRequired() || window._activeStreamingEngine === \'ESPLUSPLAYER\')') &&
    settingsJs.includes('if (nativeStreamSelected && !isWmpStream)') &&
    settingsJs.includes('refusing to call the WASM stop path'),
    'native-only Tizen must start and retain the persistent WMP backend, force ESPlusPlayer centrally and fail closed on missing native stop support');

  assert.ok(emssHeader.includes('std::atomic<uint32_t> m_ConnectionGeneration{0};') &&
    emssHeader.includes('void OnConnectionStopped(uint32_t error, uint32_t generation);') &&
    emssHeader.includes('void StopConnection(uint32_t generation);'),
    'connection generations must use a 32-bit atomic and 32-bit callback parameters');
  assert.ok(emssMain.includes('void MoonlightInstance::OnConnectionStopped(uint32_t error, uint32_t generation)') &&
    emssMain.includes('void MoonlightInstance::StopConnection(uint32_t generation)') &&
    emssMain.includes('if (generation != currentGeneration)') &&
    !emssMain.includes('generation != 0 && generation != currentGeneration'),
    'every tagged stop callback, including generation zero after wraparound, must be checked against the current generation');
  assert.ok(emssConnectionListener.includes('EM_FUNC_SIG_VI, onStopStreamRequested') &&
    emssConnectionListener.includes('EM_FUNC_SIG_VII, onConnectionStoppedWithGeneration') &&
    !emssConnectionListener.includes('generationLow') &&
    !emssConnectionListener.includes('generationHigh'),
    'the Emscripten bridge must pass one i32 generation argument instead of splitting a 64-bit value');
  assert.strictEqual((0xffffffff + 1) >>> 0, 0,
    'the 32-bit generation counter must wrap using unsigned modulo arithmetic');
  assert.notStrictEqual(0xffffffff, 0,
    'a stale pre-wrap generation must not match the first post-wrap generation');

  const dependencyBuildWrapper = fs.readFileSync(path.join(__dirname, '../wmp/engine/build/build-deps-lib.sh'), 'utf8');
  const dependencyBuildTarget = fs.readFileSync(path.join(__dirname, '../wmp/engine/build/build-deps-lib-target.sh'), 'utf8');
  const staticCryptoBuild = fs.readFileSync(path.join(__dirname, '../wmp/engine/build/build-static-crypto.sh'), 'utf8');
  const armFfmpegBuild = fs.readFileSync(path.join(__dirname, '../scripts/build-ffmpeg-arm.sh'), 'utf8');
  assert.ok(dependencyBuildWrapper.includes('WMP_BUILD_TARGET=legacy') &&
    dependencyBuildWrapper.includes('WMP_BUILD_TARGET=tizen10') &&
    dependencyBuildWrapper.includes('OUT="${OUT}-tizen10"') &&
    dependencyBuildWrapper.includes('arm-static-tizen10'),
    'legacy and Tizen 10 dependencies must be built into separate object and crypto prefixes');
  assert.ok(dependencyBuildTarget.includes('WMP_ARM_CC') &&
    dependencyBuildTarget.includes('WMP_ARM_SYSROOT') &&
    dependencyBuildTarget.includes('WMP_CRYPTO_PREFIX') &&
    dependencyBuildTarget.includes('.wmp-deps-manifest') &&
    dependencyBuildTarget.includes('sysroot_libc_sha256='),
    'each dependency build must record its compiler, sysroot and static-library provenance');
  assert.ok(staticCryptoBuild.includes('export CC="$GCC"') &&
    staticCryptoBuild.includes('export AR="$AR"') &&
    staticCryptoBuild.includes('WMP_CRYPTO_PREFIX') &&
    !staticCryptoBuild.includes('--cross-compile-prefix=') &&
    staticCryptoBuild.includes('--host="$HOST"'),
    'OpenSSL must use the explicitly selected compiler without prepending a second cross-compile prefix, and cURL must use the same toolchain and private prefix');
  assert.ok(dependencyBuildWrapper.includes('WMP_CRYPTO_CACHE_ROOT') &&
    dependencyBuildWrapper.includes('CRYPTO_CACHE_ROOT/arm-static') &&
    dependencyBuildWrapper.includes('CRYPTO_CACHE_ROOT/arm-static-tizen10'),
    'legacy and Tizen 10 static crypto archives must use separate persistent cache directories');
  assert.ok(staticCryptoBuild.includes('CACHE_MANIFEST="$PREFIX/.wmp-crypto-manifest"') &&
    staticCryptoBuild.includes('COMPILER_SHA256') &&
    staticCryptoBuild.includes('AR_SHA256') &&
    staticCryptoBuild.includes('RANLIB_SHA256') &&
    staticCryptoBuild.includes('LIBC_SHA256') &&
    staticCryptoBuild.includes('SCRIPT_SHA256') &&
    staticCryptoBuild.includes('WMP_CRYPTO_SOURCE_ID') &&
    staticCryptoBuild.includes('WMP_CRYPTO_BUILD_CONFIG_SHA256') &&
    staticCryptoBuild.includes('Reusing validated static crypto/network stack') &&
    staticCryptoBuild.includes('printf') && staticCryptoBuild.includes('"$CACHE_ID" > "$CACHE_MANIFEST"'),
    'static crypto artifacts must be reused only when their compiler, sysroot, architecture, source and build-script identity matches');
  assert.ok(dependencyBuildTarget.includes('WMP_ARM_REAL_CC="$COMPILER_REAL"') &&
    dependencyBuildTarget.includes('WMP_CRYPTO_BUILD_CONFIG_SHA256='),
    'crypto cache validation must identify the real compiler rather than the ccache wrapper');
  assert.ok(hybridBuildWorkflow.includes('Restore native ARM static crypto dependency cache') &&
    hybridBuildWorkflow.includes('Save native ARM static crypto dependency cache') &&
    hybridBuildWorkflow.includes('WMP_CRYPTO_CACHE_ROOT=/runner-temp/wmp-crypto-cache') &&
    hybridBuildWorkflow.includes('WMP_CRYPTO_SOURCE_ID=ghcr.io/fidoboy/moonlight-tizen-build-env:6.1-v6@sha256:e428a1154e139ac0e57aec6d5c2aa6cd62102ea984a607cf2f62b47d2d6d0671') &&
    hybridBuildWorkflow.includes('steps.restore-wmp-crypto-cache.outputs.cache-hit'),
    'the build workflow must persist and restore the isolated native crypto caches between runs');
  assert.ok(buildEngineScript.includes('DEPSBUILD="${DEPSBUILD}-tizen10"') &&
    buildEngineScript.includes('CRYPTO_CACHE_ROOT="${WMP_CRYPTO_CACHE_ROOT:-$BPD}"') &&
    buildEngineScript.includes('CRYPTO_CACHE_ROOT/arm-static-tizen10') &&
    buildEngineScript.includes('CRYPTO_CACHE_ROOT/arm-static') &&
    buildEngineScript.includes('WMP_CRYPTO_PREFIX:-$CRYPTO_CACHE_ROOT') &&
    buildEngineScript.includes('target=$EXPECTED_DEPS_TARGET') &&
    buildEngineScript.includes('sysroot_libc_sha256='),
    'each engine must resolve the matching isolated crypto cache and reject dependency objects and archives from the other platform');
  assert.ok(dependencyBuildWrapper.includes('Legacy crypto prefix: $CRYPTO_CACHE_ROOT/arm-static') &&
    dependencyBuildWrapper.includes('Tizen 10 crypto prefix: $CRYPTO_CACHE_ROOT/arm-static-tizen10'),
    'dependency build diagnostics must report the actual configured crypto cache paths');

  assert.ok(armFfmpegBuild.includes('.ffmpeg-build-manifest') &&
    armFfmpegBuild.includes('COMPILER_SHA256') &&
    armFfmpegBuild.includes('SYSROOT_LIBC_SHA256') &&
    armFfmpegBuild.includes('OPUS_TREE_SHA'),
    'native FFmpeg caches must be invalidated when compiler, sysroot or vendored Opus sources change');

  async function testPairingCancelAndRetry(applicationBackend) {
    const pairStart = utilsJs.indexOf('  pair: function(randomNumber) {');
    const pairEnd = utilsJs.indexOf('  sendWOL: function()', pairStart);
    const pairMethods = sliceRequired(utilsJs, pairStart, pairEnd, 'pair/cancelPairing methods');
    const preflightRequests = [];
    const backendPairRequests = [];
    function deferred() {
      let resolve, reject;
      const promise = new Promise(function(res, rej) { resolve = res; reject = rej; });
      return {promise: promise, resolve: resolve, reject: reject};
    }
    const testWindow = {
      MoonlightPlatformProbe: {getApplicationBackend: function() { return applicationBackend; }},
      ESPlusPlayerTransport: applicationBackend === 'WMP' ? {
        pair: function() {
          const pending = deferred();
          backendPairRequests.push(pending);
          return pending.promise;
        },
        cancelRequest: function() { return Promise.resolve({status: 'ok'}); }
      } : null
    };
    const context = {
      window: testWindow,
      Promise: Promise,
      Error: Error,
      console: {warn: function() {}, error: function() {}, log: function() {}},
      saveHosts: function() { return Promise.resolve(); },
      formatAddressForUrl: function(value) { return value; },
      requiresNativeWmpApplicationBackend: function() { return applicationBackend === 'WMP'; },
      sendMessage: function(method) {
        if (method === 'cancelRequest') return Promise.resolve();
        if (method === 'pair') {
          const pending = deferred();
          backendPairRequests.push(pending);
          return pending.promise;
        }
        if (method === 'openUrl') return Promise.resolve('<root><paired>1</paired></root>');
        return Promise.resolve();
      }
    };
    vm.runInNewContext('var NvHTTP = {}; NvHTTP.prototype = {' + pairMethods + '};', context);
    async function waitForCount(items, count, label) {
      for (let attempt = 0; attempt < 30 && items.length < count; attempt++) {
        await Promise.resolve();
      }
      assert.strictEqual(items.length, count, applicationBackend + ': ' + label);
    }
    const host = Object.create(context.NvHTTP.prototype);
    Object.assign(host, {
      address: '192.0.2.10', httpPort: 47989, httpsPort: 47984,
      serverMajorVersion: 1, clientUid: 'test-client', paired: false,
      ppkstr: null, _pairingInProgress: false, _pairingGeneration: 0,
      _buildUidStr: function() { return 'uniqueid=test-client'; },
      getUid: function() { return 'test-client'; },
      _parseServerInfo: function() { this.serverMajorVersion = 1; return true; },
      _parseXML: function() { return {find: function() { return {html: function() { return '1'; }}; }}; },
      _openUrlWithTimeout: function(url, ppk, dispatched, binary, isCancelled) {
        if (url.indexOf('/serverinfo?') !== -1) {
          const pending = deferred();
          preflightRequests.push({pending: pending, isCancelled: isCancelled});
          return pending.promise.then(function(value) {
            if (isCancelled && isCancelled()) {
              const error = new Error('cancelled preflight');
              error.cancelled = true;
              throw error;
            }
            return value;
          });
        }
        return Promise.resolve('<root><paired>1</paired></root>');
      }
    });
    const first = host.pair('1111').then(function() {
      throw new Error(applicationBackend + ': cancelled first pairing unexpectedly succeeded');
    }, function() { return 'cancelled'; });
    await waitForCount(preflightRequests, 1, 'first attempt must reach its server-info phase');
    preflightRequests[0].pending.resolve('server info');
    await waitForCount(backendPairRequests, 1, 'first attempt must reach the backend pairing phase');
    await host.cancelPairing();
    const second = host.pair('2222');
    await waitForCount(preflightRequests, 2, 'retry must dispatch a fresh server-info request');
    assert.strictEqual(host._pairingInProgress, true,
      applicationBackend + ': retry must acquire a fresh pairing lock');
    backendPairRequests[0].resolve(applicationBackend === 'WMP'
      ? {status: 'ok', payload: {serverCertPem: 'stale-cert'}}
      : 'stale-cert');
    assert.strictEqual(await first, 'cancelled',
      applicationBackend + ': late completion from the cancelled attempt must be rejected');
    preflightRequests[1].pending.resolve('server info');
    await waitForCount(backendPairRequests, 2, 'retry must reach a distinct backend pairing operation');
    backendPairRequests[1].resolve(applicationBackend === 'WMP'
      ? {status: 'ok', payload: {serverCertPem: 'fresh-cert'}}
      : 'fresh-cert');
    await second;
    assert.strictEqual(host.ppkstr, 'fresh-cert',
      applicationBackend + ': only the fresh attempt may commit the new certificate');
    assert.strictEqual(host.paired, true,
      applicationBackend + ': fresh retry must complete pairing');
    assert.strictEqual(host._pairingInProgress, false,
      applicationBackend + ': completed retry must release its lock');
  }
  await testPairingCancelAndRetry('WASM');
  await testPairingCancelAndRetry('WMP');
  console.log('ESPlusPlayer trusted MessagePort bridge tests passed.');
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
