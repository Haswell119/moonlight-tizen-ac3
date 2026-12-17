'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/ambilight.js'), 'utf8');
const platformSource = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const messagesSource = fs.readFileSync(path.join(__dirname, '../wasm/platform/messages.js'), 'utf8');
const ppiSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/PpiCapture.cs'), 'utf8');
const serviceSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/Program.cs'), 'utf8');
const captureSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/VideoPlaneCapture.cs'), 'utf8');
const samplerSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/PpiSampler.cs'), 'utf8');
const outputSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/WledOutput.cs'), 'utf8');
const preloadSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/VideoPlanePreload.cs'), 'utf8');
const hdrSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/VideoPlaneHdr.cs'), 'utf8');
const hdrSelfTestSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/VideoPlaneHdrSelfTest.cs'), 'utf8');
const projectSource = fs.readFileSync(path.join(__dirname, '../ambilight-service/TizenAmbilight.csproj'), 'utf8');
const packageSource = fs.readFileSync(path.join(__dirname, '../scripts/package-hybrid-wgt.sh'), 'utf8');

// Startup-order regression checks: both readiness events converge on one
// guarded coordinator, which starts the optional service at most once.
assert.strictEqual(platformSource.split('moonlightAmbilight.start(').length - 1, 1,
  'there must be exactly one automatic Ambilight service start call');
assert(platformSource.includes('window._streamConnectionEstablished !== true') &&
  platformSource.includes('!profile'),
  'the coordinator must wait for both connection and negotiated-profile readiness');
assert(platformSource.includes('window._ambilightStreamStartRequested === true'),
  'repeated readiness notifications must not start the service more than once');
assert(platformSource.includes('ambilightPreferences.ambilightEnabled !== true'),
  'the coordinator must require the enabled Ambilight preference');
assert(platformSource.includes('var profile = window._ambilightColorProfile;') &&
  !platformSource.includes('var profile = window._ambilightColorProfile ||'),
  'the service must receive the negotiated profile, never a guessed fallback');
assert(platformSource.includes("ambilightPreferences.ambilightCaptureBackend === 'ppi'") &&
  platformSource.includes(" ? 'ppi' : 'video_plane'") &&
  platformSource.includes('ip, 21324, 73, profile, captureBackend'),
  'the stream coordinator must honor only an explicit persisted PPI backend selection');
assert(messagesSource.includes("msg.indexOf('AmbilightProfile: ') === 0") &&
  messagesSource.includes("msg === 'Connection Established'") &&
  messagesSource.includes('window.startAmbilightForStreamIfEnabled();'),
  'profile and connection readiness events must both notify the common coordinator');
assert(messagesSource.includes('window._ambilightStreamStartRequested = false;') &&
  messagesSource.includes('window._streamConnectionEstablished = false;') &&
  messagesSource.includes('window._ambilightColorProfile = null;'),
  'a new stream must reset the coordinator state');

// Capture preload, packaging and HDR regression coverage.
assert(captureSource.includes('libvideo-capture.so.0') &&
  captureSource.includes('/prd/usr/lib/') &&
  captureSource.includes('/usr/lib/'),
  'capture wrapper resolution must cover the Tizen 6/8 SONAME and firmware locations');
assert(preloadSource.includes('libvideo-capture-impl-sec.so.0.1.0') &&
  preloadSource.includes('RTLD_GLOBAL') &&
  preloadSource.includes('Path.Combine(StubDir, TzLib)'),
  'capture preload must probe SEC library paths and verify the bundled upstream stub');
assert(projectSource.includes('TizenTpkFiles Include="res/libtzcapturec.so"') &&
  packageSource.includes('VideoPlanePreload.cs') &&
  packageSource.includes('VideoPlaneHdr.cs') &&
  packageSource.includes('VideoPlaneHdrSelfTest.cs') &&
  packageSource.includes('base64 --decode ambilight-service/res/libtzcapturec.so.b64') &&
  packageSource.includes('sha256sum -c -') &&
  packageSource.includes('Verified upstream libtzcapturec.so in Ambilight TPK'),
  'the hybrid packager must stage every new capture source and verify the stub in the TPK');
assert(hdrSource.includes('PqDecodeLinear') &&
  hdrSource.includes('LinearHdrDecode') &&
  hdrSelfTestSource.includes('Q60T red saturation regression') &&
  hdrSelfTestSource.includes('HDR vectors'),
  'the per-channel linear-light HDR decoder must retain an executable regression self-test');

// PPI remains an explicit diagnostic backend until hardware validation is complete.
assert(ppiSource.includes('libvideoenhance.so') &&
  ppiSource.includes('ppi_ve') && ppiSource.includes('cs_ve'),
  'PPI must resolve the supported Samsung export families');
assert(ppiSource.includes('Slots > MaxSlots') &&
  ppiSource.includes('slot >= Slots') &&
  ppiSource.includes('x >= MeasureWidth') && ppiSource.includes('y >= MeasureHeight'),
  'PPI must validate reported capabilities, slot indexes and measurement coordinates');
assert(ppiSource.includes('lock (Gate)') &&
  ppiSource.includes('Thread.Sleep(SettleMs)'),
  'PPI native reads must be serialized and respect the TV-reported settle interval');
assert(serviceSource.includes('command, "ppi-probe"') &&
  serviceSource.includes('PpiCapture.Read(0, x, y)'),
  'PPI initialization and one-shot reading must be explicitly diagnosable');
assert(samplerSource.includes('PpiCapture.ReadBatch(bx, by)') &&
  samplerSource.includes('new Thread(Run)') && samplerSource.includes('TrySnapshot'),
  'continuous PPI sampling must use a dedicated thread and non-blocking snapshots');
assert(outputSource.includes('BuildPpiFrame(byte[] spotsRgb, bool[] valid, int ledCount)') &&
  outputSource.includes('FindValid(valid, left, -1)') &&
  outputSource.includes('Blend(_previous[offset], red)'),
  'PPI spot RGB must interpolate around the perimeter and share temporal output smoothing');
assert(serviceSource.includes('captureBackend') &&
  serviceSource.includes('selected, PpiCapture.BackendName') &&
  serviceSource.includes('PpiCapture.Shutdown()'),
  'PPI must be selected explicitly and released during service shutdown');
assert(!serviceSource.includes('PpiCapture.Read(') ||
  serviceSource.indexOf('PpiCapture.Read(') > serviceSource.indexOf('command, "ppi-probe"'),
  'PPI reads must not be wired into the automatic video-plane capture loop');

function createEnvironment(platformVersion, behavior) {
  behavior = behavior || {};
  let running = [];
  let nextId = 0;
  const commands = [];
  const payloads = [];
  const killed = [];

  function ApplicationControl(operation, uri, mime, category, data) {
    this.operation = operation;
    this.data = data;
  }
  function ApplicationControlData(key, value) {
    this.key = key;
    this.value = value;
  }

  const tizen = {
    systeminfo: {
      getCapability() { return platformVersion; }
    },
    ApplicationControl,
    ApplicationControlData,
    application: {
      getAppsContext(success) { success(running.slice()); },
      kill(contextId, success) {
        killed.push(contextId);
        running = running.filter(context => context.id !== contextId);
        success();
      },
      launchAppControl(control, appId, success, failure, reply) {
        const values = {};
        control.data.forEach(item => { values[item.key] = item.value[0]; });
        const command = values.command;
        commands.push(command);
        payloads.push(values);
        let context = running.find(item => item.appId === appId);
        if (!context) {
          context = {id: 'ambilight-' + (++nextId), appId};
          running.push(context);
        }
        success();
        setTimeout(() => {
          let replyData;
          const failed = (command === 'start' && behavior.failStart) ||
            (command === 'stop' && behavior.failStop) ||
            (command === 'shutdown' && behavior.failShutdown);
          if (command === 'initialize' || command === 'start') {
            replyData = [
              {key: 'ok', value: [failed ? 'false' : 'true']},
              {key: 'supported', value: ['true']}
            ];
          } else {
            replyData = [{key: 'ok', value: [failed ? 'false' : 'true']}];
          }
          if (failed) replyData.push({key: 'error', value: ['simulated ' + command + ' failure']});
          reply.onsuccess(replyData);
          if ((command === 'initialize' || command === 'shutdown') && !failed) {
            running = running.filter(item => item.id !== context.id);
          }
        }, 0);
      }
    }
  };
  const window = {tizen, setTimeout, clearTimeout, console};
  vm.runInNewContext(source, {window, tizen, Promise, console, isFinite});
  return {
    api: window.moonlightAmbilight,
    commands,
    payloads,
    killed,
    addStaleService() {
      running.push({id: 'stale-ambilight', appId: 'MoonLightS.MoonlightAmbilight'});
    },
    running() { return running.slice(); }
  };
}

(async function() {
  const env = createEnvironment('6.0');
  assert.strictEqual(await env.api.checkPlatformCompatibility(), true);
  assert.deepStrictEqual(env.commands, [],
    'the Tizen-version compatibility check must never launch the native service');
  assert.strictEqual(env.running().length, 0,
    'compatibility detection must not create a resident Ambilight process');

  await env.api.start('192.168.0.100', 21324, 73, {
    hdr: true,
    colorSpace: 2,
    fullRange: false,
    captureBackend: 'video_plane'
  });
  assert.deepStrictEqual(env.payloads[0], {
    command: 'start',
    wledIp: '192.168.0.100',
    wledPort: '21324',
    ledCount: '73',
    hdr: 'true',
    colorSpace: '2',
    fullRange: 'false',
    captureBackend: 'video_plane'
  }, 'the negotiated HDR profile and default capture backend must be forwarded to the service');
  assert.deepStrictEqual(env.killed, [],
    'starting this stream must not kill a service process it did not start');
  assert.deepStrictEqual(env.commands, ['start']);
  assert.strictEqual(env.running().length, 1);
  assert.strictEqual(env.api.isActive(), true);

  await env.api.start('192.168.0.100', 21324, 73, null, 'ppi');
  assert.strictEqual(env.payloads[1].captureBackend, 'ppi',
    'PPI must be selectable explicitly through the AppControl API');
  assert.strictEqual(env.killed.length, 0,
    'restarting Ambilight must not kill unrelated service processes');
  assert.strictEqual(env.commands.filter(command => command === 'start').length, 2);

  await env.api.shutdown();
  assert.strictEqual(env.running().length, 0,
    'stream shutdown must leave no Ambilight service process running');
  assert.strictEqual(env.api.isActive(), false);

  const tizen65 = createEnvironment('6.5');
  assert.strictEqual(await tizen65.api.checkPlatformCompatibility(), true,
    'Tizen 6.5 must pass the minimum platform version check');
  assert.deepStrictEqual(tizen65.commands, [], 'Tizen 6.5 version check must not launch the service');
  assert.strictEqual(tizen65.running().length, 0,
    'the Tizen 6.5 capability probe must leave no resident service process');

  const tizen60 = createEnvironment('6.0');
  assert.strictEqual(await tizen60.api.checkPlatformCompatibility(), true,
    'Tizen 6.0 must pass the minimum platform version check');
  assert.deepStrictEqual(tizen60.commands, [], 'Tizen 6.0 version check must not launch the service');
  assert.strictEqual(tizen60.running().length, 0,
    'Tizen 6.0 eligibility must not create a service process outside a stream');

  const unsupported = createEnvironment('5.5');
  assert.strictEqual(await unsupported.api.checkPlatformCompatibility(), false);
  assert.deepStrictEqual(unsupported.commands, [],
    'platforms below Tizen 6.0 must not launch the optional service');

  // Turning Ambilight off stops capture but keeps the service scoped to the current
  // streaming session; stream shutdown then terminates the process.
  const stoppedDuringStream = createEnvironment('6.0');
  await stoppedDuringStream.api.start('192.168.0.100', 21324, 73, {hdr: false});
  await stoppedDuringStream.api.stop();
  assert.deepStrictEqual(stoppedDuringStream.commands, ['start', 'stop']);
  assert.strictEqual(stoppedDuringStream.running().length, 1,
    'stop must stop capture without ending the owning stream service process');
  assert.strictEqual(stoppedDuringStream.api.isActive(), false);
  await stoppedDuringStream.api.shutdown();
  assert.strictEqual(stoppedDuringStream.running().length, 0,
    'stream shutdown must terminate the service after an earlier stop');

  // A failed start must not claim ownership; stream shutdown still discovers and
  // terminates the process left by the failed AppControl operation.
  const failedStart = createEnvironment('6.0', {failStart: true});
  await assert.rejects(
    failedStart.api.start('192.168.0.100', 21324, 73, {hdr: true}),
    /simulated start failure/
  );
  assert.strictEqual(failedStart.api.isActive(), false);
  await failedStart.api.shutdown();
  assert.deepStrictEqual(failedStart.killed, ['ambilight-1']);
  assert.strictEqual(failedStart.running().length, 0,
    'failed start cleanup must not leave a service process beyond the stream');

  // A failed stop/shutdown path falls back to process termination instead of
  // retaining the native capture worker beyond the session.
  const failedStop = createEnvironment('6.0', {failStop: true, failShutdown: true});
  await failedStop.api.start('192.168.0.100', 21324, 73, {hdr: false});
  await assert.rejects(failedStop.api.stop(), /simulated stop failure/);
  await failedStop.api.shutdown();
  assert.deepStrictEqual(failedStop.killed, ['ambilight-1']);
  assert.strictEqual(failedStop.running().length, 0,
    'failed graceful stop and shutdown must fall back to process termination');

  const stopBody = serviceSource.slice(
    serviceSource.indexOf('private void StopCaptureLocked()'),
    serviceSource.indexOf('private void CaptureLoop()')
  );
  assert(stopBody.indexOf('worker.Join()') >= 0 &&
    stopBody.indexOf('worker.Join()') < stopBody.indexOf('VideoPlaneCapture.Shutdown()'),
    'native capture resources must not be released before the worker has been joined');
  assert(serviceSource.includes('try { StopCapture(); } catch { }') &&
    serviceSource.includes('try { VideoPlaneCapture.Shutdown(); } catch { }') &&
    serviceSource.includes('protected override void OnTerminate()'),
    'start/stop/initialize exceptions and application termination must all attempt idempotent cleanup');

  const noService = createEnvironment('6.5');
  assert.strictEqual(await noService.api.checkPlatformCompatibility(), true);
  assert.deepStrictEqual(noService.commands, [],
    'compatibility detection must not inspect or launch the service');
  assert.strictEqual(await noService.api.shutdown(), true,
    'shutdown must verify that no orphaned service is running even when this page instance did not start it');
  assert.deepStrictEqual(noService.killed, [],
    'shutdown must not terminate anything when no Ambilight process is running');

  const orphanedService = createEnvironment('6.5');
  orphanedService.addStaleService();
  assert.strictEqual(orphanedService.api.isActive(), false,
    'a process orphaned by a previous page instance must not be reflected in the local active flag');
  assert.strictEqual(await orphanedService.api.shutdown(), true,
    'shutdown must clean up an orphaned process even when the local active flag is false');
  assert.deepStrictEqual(orphanedService.killed, ['stale-ambilight'],
    'shutdown must terminate the stale Ambilight process discovered through Tizen');
  assert.strictEqual(orphanedService.running().length, 0,
    'orphan cleanup must verify that the Ambilight process has exited');

  const restartSource = platformSource.slice(
    platformSource.indexOf('function restartApplication()'),
    platformSource.indexOf('// Show the Restart Moonlight dialog')
  );
  assert(restartSource.includes('ambilight.shutdown()') &&
    restartSource.includes('wmp.abortPreparedStartup()') &&
    restartSource.includes('Promise.all(cleanupTasks)') &&
    restartSource.includes('window.location.reload()'),
    'the restart action must clean both native services before reloading the full application page');

  console.log('Ambilight service lifecycle tests passed.');
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
