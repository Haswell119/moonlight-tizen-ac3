'use strict';

const assert = require('assert');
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
const engineAvoc = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/engine_avoc.c'), 'utf8');
const engineApi = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/engine_api.c'), 'utf8');
const engineApiHeader = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/mlengine.h'), 'utf8');
const buildEngineScript = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/build-engine-so.sh'), 'utf8');
const esplusPlayer = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/esplus_player.c'), 'utf8');
const videoEsplus = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/video_esplus.c'), 'utf8');
const messagesJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/messages.js'), 'utf8');
const utilsJs = fs.readFileSync(path.join(__dirname, '../wasm/static/js/utils.js'), 'utf8');
const commonJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/common.js'), 'utf8');
const audioOpus = fs.readFileSync(path.join(__dirname, '../wmp/engine/mlclient/audio_opus.c'), 'utf8');
const settingsJs = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const wmpTransport = fs.readFileSync(path.join(__dirname, '../wasm/platform/wmp_transport.js'), 'utf8');
const emssMain = fs.readFileSync(path.join(__dirname, '../wasm/main.cpp'), 'utf8');
const emssPlayer = fs.readFileSync(path.join(__dirname, '../wasm/wasmplayer.cpp'), 'utf8');
const supervisor = fs.readFileSync(path.join(__dirname, '../wmp/dotnet-host/WmpSupervisor.cs'), 'utf8');

assert.ok(commonJs.includes("const canvas = document.getElementById('canvas')") &&
  commonJs.includes("typeof canvas.getContext !== 'function'") &&
  commonJs.includes('canvas: canvas,'),
  'Emscripten SDL/WebGL must receive the existing HTML canvas explicitly through Module.canvas');
const avocInvestigation = fs.readFileSync(path.join(__dirname, '../wmp/AVOC-TIZEN60-INVESTIGATION.md'), 'utf8');
// EMSS terminal notification is a teardown-complete signal, not a stop request.
const emssStopHandler = emssMain.slice(
  emssMain.indexOf('void MoonlightInstance::OnConnectionStopped'),
  emssMain.indexOf('void MoonlightInstance::StopConnection')
);
const emssStopWorker = emssMain.slice(
  emssMain.indexOf('void* MoonlightInstance::StopThreadFunc'),
  emssMain.indexOf('void MoonlightInstance::CloseMediaSource')
);

const emssStopWorkerThreadJoin = emssStopWorker.slice(
  emssStopWorker.indexOf('// We must join the connection thread first'),
  emssStopWorker.indexOf('// Force raise all modifier keys')
);
assert.ok(emssStopWorkerThreadJoin.includes('if (g_Instance->m_ConnectionThread != 0)') &&
  emssStopWorkerThreadJoin.includes('pthread_join(g_Instance->m_ConnectionThread, NULL)') &&
  emssStopWorkerThreadJoin.includes('g_Instance->m_ConnectionThread = 0'),
  'EMSS startup teardown must skip pthread_join when no connection worker was created');
const emssCloseSource = emssMain.slice(
  emssMain.indexOf('void MoonlightInstance::CloseMediaSource'),
  emssMain.indexOf('void* MoonlightInstance::InputThreadFunc')
);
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
const emssSourceClosed = emssPlayer.slice(
  emssPlayer.indexOf('void MoonlightInstance::SourceListener::OnSourceClosed'),
  emssPlayer.indexOf('MoonlightInstance::AudioTrackListener::AudioTrackListener')
);
assert.ok(emssSourceClosed.includes('m_SourceClosed.store(true') &&
  emssSourceClosed.includes('m_SourceClosedCV.notify_all()'),
  'only the actual EMSS OnSourceClosed state callback may release the teardown barrier');
const emssConnectionThread = emssMain.slice(
  emssMain.indexOf('void* MoonlightInstance::ConnectionThreadFunc'),
  emssMain.indexOf('static void HexStringToBytes')
);
const emssStartupFailure = emssConnectionThread.slice(
  emssConnectionThread.indexOf('if (err != 0) {'),
  emssConnectionThread.indexOf('// Set running state before starting connection-specific threads')
);
assert.ok(emssStartupFailure.includes('if (!me->m_ConnectionCancelled)') &&
  emssStartupFailure.indexOf('me->CloseMediaSource()') <
    emssStartupFailure.indexOf('MSG_STREAM_TERMINATED') &&
  !emssStartupFailure.includes('std::to_string(me->m_ConnectionCancelled ? 0 : err)'),
  'failed setup must close EMSS before notification, while cancellation leaves teardown to the stop worker');

assert.ok(/typedef int \(\*avoc_set_cloud_game_mode_fn\)\(int onoff\)/.test(engineAvoc) &&
  engineAvoc.includes('s_set_cloud_game_mode(enabled)') &&
  engineAvoc.includes('ml_avoc_set_cloud_game_mode_with_retry(int on, int max_retries)'),
  'Cloud Game Mode setter must use the confirmed one-argument C ABI and retry wrapper');
assert.ok(/typedef int \(\*avoc_get_cloud_game_mode_fn\)\(int \*onoff\)/.test(engineAvoc) &&
  engineAvoc.includes('s_get_cloud_game_mode(&observed_onoff)') &&
  engineAvoc.includes('phase=%s avoc_get_cloud_game_mode() rc=%d onoff=%d'),
  'trace-only Cloud Game Mode getter must log its return code and observed state');
assert.ok(!engineAvoc.includes('avoc_get_low_input_lag_status') &&
  !engineAvoc.includes('s_get_low_input_lag_status'),
  'the unhelpful AVE Low Input Lag getter must not be resolved or called');
assert.ok(engineApi.includes('ESPlus pipeline: game_mode=%d depth_ms=%d avg_decode_us=%u avg_render_us=%u') &&
  engineApi.includes('ml_avoc_cloud_game_mode_status()') &&
  engineApi.includes('out->average_decode_us') &&
  engineApi.includes('out->average_render_us') &&
  engineApi.includes('__atomic_load_n(&esplus_stats.depth_ms'),
  'Debug traces must compare ESPlus decode/render averages and queue depth against confirmed Cloud Game Mode state');
assert.ok(engineApi.includes('decoded_rendered_delta=%lld') &&
  engineApi.includes('(long long)combined_decoded - (long long)combined_rendered'),
  'persistent pipeline telemetry must expose the signed decoded/rendered interval delta');
assert.ok(esplusPlayer.includes('nudge sample active=1 video_depth_ms=%d audio_depth_ms=%d audio_depth_aligned_ms=%d') &&
  esplusPlayer.includes('esplus_stats.audio_depth_ms') &&
  esplusPlayer.includes('esplus_stats.audio_depth_aligned_ms'),
  'periodic NUDGE diagnostics must log raw and NUDGE-aligned audio queue depths alongside video depth');
assert.ok(esplusPlayer.includes('sat_consecutive_samples=%u') &&
  esplusPlayer.includes('sat_duration_ms=%llu') &&
  esplusPlayer.includes('sat_total_ms=%llu') &&
  esplusPlayer.includes('s_nudge_sat_max_consecutive_samples') &&
  esplusPlayer.includes('Count every sampler observation'),
  'NUDGE telemetry must count every sampler observation and report consecutive samples, duration, cumulative time, and maximum run');
assert.ok(esplusPlayer.includes('ESPlus close phase=adapter_stop_return status=%d raw=%d') &&
  esplusPlayer.includes('ESPlus close phase=adapter_close_return status=%d raw=%d') &&
  esplusPlayer.includes('nudge_sat_total_ms=%llu'),
  'ESPlus close diagnostics must persist stop/close results and final NUDGE saturation totals');
assert.ok(videoEsplus.includes('video transport stop phase=begin') &&
  videoEsplus.includes('video transport stop phase=consumer_join_begin') &&
  videoEsplus.includes('video transport stop phase=consumer_join_complete') &&
  videoEsplus.includes('video transport stop phase=complete'),
  'video transport shutdown diagnostics must expose each join and completion phase');
assert.ok(hostProtocol.includes('session_stop_requested reason=stop_session_command') &&
  hostProtocol.includes('PersistDiagnosticLines("NATIVE"') &&
  hostProtocol.includes('PersistDiagnosticLines("ESPLUS"'),
  'the explicit stop reason and native/ESPlus diagnostic streams must use the existing asynchronous persistent writer');
assert.ok(engineAvoc.includes('log_avoc_state(phase)') &&
  engineAvoc.includes('attempt %d/%d returned rc=%d') &&
  engineAvoc.includes('avoc_set_cloud_game_mode_locked(1, CGM_SET_MAX_RETRIES)'),
  'AVOC traces must retain setter retries and the deferred worker must use the shared locked setter');
assert.ok(engineAvoc.includes('sleep(1)') &&
  engineAvoc.indexOf('sleep(1)') < engineAvoc.indexOf('log_avoc_state("START/ENABLE")'),
  'deferred AVOC diagnostics must retain the one-second post-setter delay');
assert.ok(engineAvoc.includes('s_cgm_gen') &&
  engineAvoc.includes('s_cgm_needs_off') &&
  engineAvoc.includes('need_rollback') &&
  engineAvoc.includes('avoc_set_cloud_game_mode_locked(0, CGM_SET_MAX_RETRIES)') &&
  engineAvoc.includes('pthread_detach'),
  'generation-checked activation and rollback must run in a detached worker serialized by s_lock');
assert.ok(!avocInvestigation.includes('typedef int (*avoc_get_game_mode_fn)(int reserved, int save_type, int *mode);') &&
  !avocInvestigation.includes('typedef int (*avoc_set_game_mode_fn)(int save_type, int mode, int'),
  'AVOC investigation must not describe obsolete or three-argument prototypes');
assert.ok(engineApi.includes('ml_avoc_cloud_game_mode_session_begin(game_mode)') &&
  engineApi.includes('ml_avoc_cloud_game_mode_session_end()'),
  'WMP must initialize and end AVOC session state around the native connection lifecycle');

const transportConsumerStart = videoEsplus.indexOf('static void *video_transport_consumer');
const transportConsumerEnd = videoEsplus.indexOf('static int video_transport_start', transportConsumerStart);
const transportConsumer = videoEsplus.slice(transportConsumerStart, transportConsumerEnd);
const transportAbortHelperStart = videoEsplus.indexOf('static int video_transport_should_abort_submit(');
const transportAbortHelperEnd = videoEsplus.indexOf('\n}', transportAbortHelperStart);
const transportAbortHelper = videoEsplus.slice(transportAbortHelperStart, transportAbortHelperEnd);
const transportSubmitCall = transportConsumer.indexOf(
  'result = esplus_submit_video_with_correction(\n                &entry.packet, pacing_correction_us, &submit_diagnostic);'
);
const transportRetryAbortChecks = [];
let transportRetryAbortOffset = transportConsumer.indexOf(
  'video_transport_should_abort_submit(&transition_aborted)'
);
while (transportRetryAbortOffset >= 0) {
  transportRetryAbortChecks.push(transportRetryAbortOffset);
  transportRetryAbortOffset = transportConsumer.indexOf(
    'video_transport_should_abort_submit(&transition_aborted)',
    transportRetryAbortOffset + 1
  );
}
const transportBackpressureBranch = transportConsumer.indexOf(
  'if (result.status != WMP_ESPLUS_SUBMIT_BACKPRESSURE)',
  transportSubmitCall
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
  transportConsumer.includes('esplus_video_pts_correction_snapshot(&pacing_correction_us);') &&
  transportConsumer.includes('esplus_frame_pace(effective_packet.pts_ns, pacing_generation);') &&
  transportRetryAbortChecks.length >= 2 &&
  transportRetryAbortChecks[0] < transportSubmitCall &&
  transportBackpressureBranch > transportSubmitCall &&
  transportRetryAbortChecks[1] > transportBackpressureBranch &&
  transportRetryAbortChecks[1] < transportRetrySleep &&
  transportRetrySleep > transportRetryAbortChecks[1] &&
  transportConsumer.includes('result.status != WMP_ESPLUS_SUBMIT_BACKPRESSURE') &&
  transportTransitionOutcome > transportRetrySleep,
  'each native submit must be guarded by a transport-state check, and BACKPRESSURE must recheck the transition before sleeping/retrying');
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
const idrSuccessBlock = videoEsplus.slice(idrSuccessStart, idrSuccessEnd);
assert.ok(idrSuccessBlock.includes('entry.generation == observed_generation') &&
  idrSuccessBlock.includes('!observed_transitioning') &&
  idrSuccessBlock.includes('pthread_mutex_lock(&s_video_transport_mutex)') &&
  idrSuccessBlock.includes('esplus_take_need_idr()'),
  'only an IDR SUCCESS from the current, non-transitioning transport generation may clear recovery gates');
assert.ok(engineApi.includes('return ml_avoc_cloud_game_mode_status();'),
  'the host-visible Cloud Game Mode status must reflect the deferred session worker result');
assert.ok(hostProtocol.includes('_engine.GetCloudGameModeStatus()') &&
  hostProtocol.includes('"GameModeStatus: "') &&
  hostProtocol.includes('cloudGameModeStatus >= 0') &&
  hostProtocol.indexOf('"displayVideo"') < hostProtocol.indexOf('"GameModeStatus: "') &&
  hostProtocol.includes('int nativeVideoReady = _engine.VideoReady();'),
  'WMP must keep polling after VideoReady and publish confirmed Game Mode status asynchronously without delaying video reveal');
const videoReadyFunction = engineApi.slice(
  engineApi.indexOf('int ml_engine_video_ready(void)'),
  engineApi.indexOf('int ml_engine_get_encryption_status(void)')
);
assert.ok(videoReadyFunction.includes('esplus_video_ready()') &&
  videoReadyFunction.includes('ml_avoc_cloud_game_mode_on_video_ready_tick()') &&
  videoReadyFunction.includes('g_video_ready_latched') &&
  !videoReadyFunction.includes('ml_avoc_set_cloud_game_mode_with_retry'),
  'VideoReady polling must schedule deferred activation without performing AVOC I/O or repeatedly querying ESPlus');

const startupReadyFunction = esplusPlayer.slice(
  esplusPlayer.indexOf('int esplus_video_ready(void)'),
  esplusPlayer.indexOf('int esplus_session_active(void)')
);
const startupTick = esplusPlayer.slice(
  esplusPlayer.indexOf('void esplus_sample_tick(uint64_t now_ms)'),
  esplusPlayer.indexOf('static void on_seek_done(void *context)')
);
const startupSeekBlock = startupTick.slice(
  startupTick.indexOf('if (do_startup_seek)'),
  startupTick.indexOf('/* Consume diagnostic milestones')
);
const framePacingEnabled = esplusPlayer.slice(
  esplusPlayer.indexOf('int esplus_frame_pacing_enabled(void)'),
  esplusPlayer.indexOf('void esplus_frame_pacing_invalidate(void)')
);
const nudgePtsSnapshotStart = esplusPlayer.indexOf(
  'void esplus_video_pts_correction_snapshot(int64_t *correction_us)'
);
const nudgePtsSnapshotEnd = esplusPlayer.indexOf(
  '\nuint64_t esplus_video_pts_apply_correction',
  nudgePtsSnapshotStart
);
const nudgePtsSnapshot = esplusPlayer.slice(
  nudgePtsSnapshotStart,
  nudgePtsSnapshotEnd
);
assert.ok(startupReadyFunction.includes('s_startup_seek_done') &&
  startupReadyFunction.includes('s_startup_idr_ready') &&
  startupReadyFunction.includes('s_native_seek_in_flight') &&
  startupReadyFunction.includes('playing_ms > s_startup_clock_sample_ms') &&
  startupReadyFunction.includes('AudEsplus_EndCatchupSeek(1)'),
  'startup readiness must wait for seek completion, target-generation IDR and native clock advancement before reopening audio');
assert.ok(startupSeekBlock.includes('AudEsplus_BeginCatchupSeek()') &&
  startupSeekBlock.includes('startup_arm_seek_generation(prev_gen)') &&
  !startupSeekBlock.includes('CATCHUP_') &&
  !startupSeekBlock.includes('diag_arm_seek_generation'),
  'the preliminary seek must use the native seek primitive without consuming or changing ordinary catch-up state');
const nudgeConfigStart = esplusPlayer.indexOf('static void load_cfg(void)');
const nudgeConfigEnd = esplusPlayer.indexOf('\nint esplus_lat_mode(void)', nudgeConfigStart);
const nudgeConfig = esplusPlayer.slice(nudgeConfigStart, nudgeConfigEnd);
const startupActivationStart = esplusPlayer.indexOf('if (started.status == WMP_ESPLUS_CALL_SUCCESS)');
const startupActivationEnd = esplusPlayer.indexOf('\n            } else {\n                s_start_failed = 1;', startupActivationStart);
const startupActivation = esplusPlayer.slice(startupActivationStart, startupActivationEnd);
assert.ok(nudgeConfig.includes('esplus_cfg.latency_mode == ESPLUS_LAT_OFF') &&
  nudgeConfig.includes('esplus_cfg.catchup_ms = 0;') &&
  startupActivation.includes('esplus_cfg.latency_mode == ESPLUS_LAT_OFF') &&
  startupActivation.includes('STARTUP_SYNCED') &&
  startupActivation.includes('STARTUP_SYNC_IN_PROGRESS'),
  'disabling NUDGE must disable catch-up and bypass the initial seek/synchronization phase while preserving normal startup readiness');

assert.ok(startupTick.includes('s_session_active') &&
  startupTick.includes('nudge(lead, now_ms)') &&
  startupTick.includes('esplus_cfg.catchup_ms > 0') &&
  nudgePtsSnapshotStart >= 0 &&
  nudgePtsSnapshotEnd > nudgePtsSnapshotStart &&
  nudgePtsSnapshot.includes('*correction_us = 0;') &&
  nudgePtsSnapshot.includes('__atomic_load_n(&s_session_active, __ATOMIC_ACQUIRE) == 1') &&
  nudgePtsSnapshot.includes('esplus_lat_mode() == ESPLUS_LAT_NUDGE') &&
  nudgePtsSnapshot.includes('*correction_us = __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED);'),
  'NUDGE calculation and catch-up must wait for session activation, and the PTS correction snapshot must return zero unless the active session uses NUDGE');
const audioSyncActivation = audioOpus.slice(
  audioOpus.indexOf('void AudEsplus_ActivateSessionAudioSync(void)'),
  audioOpus.indexOf('static void audio_sync_diagnostic_begin(void)')
);
assert.ok(framePacingEnabled.includes('s_session_active') &&
  audioOpus.includes('if (esplus_session_active() &&') &&
  audioSyncActivation.includes('s_audio_pending_head') &&
  audioSyncActivation.includes('entry->packet.duration_ns') &&
  audioSyncActivation.includes('s_audio_sync_diag.estimated_end_ns'),
  'frame pacing and audio-sync policy must remain inactive during startup and rebase from any local audio FIFO backlog at activation');
assert.ok(!esplusPlayer.includes('STARTUP_FALLBACK_RELEASED') &&
  !esplusPlayer.includes('STARTUP_SYNC_FALLBACK_MS'),
  'startup must never release the transition through the old elapsed-time fallback');
assert.ok(engineApi.includes('int ml_engine_transition_hidden(void)') &&
  engineApiHeader.includes('int ml_engine_transition_hidden(void);') &&
  buildEngineScript.includes('ml_engine_transition_hidden') &&
  engineApiCs.includes('TransitionHidden = Bind<TransitionHiddenFn>(resolve, "ml_engine_transition_hidden")'),
  'the native transition-hidden activation API must be declared, exported and bound by the managed host');
assert.ok(hostProtocol.includes('case "transition_hidden":') &&
  hostProtocol.includes('_activeSessionId != sessionId') &&
  hostProtocol.includes('engine.TransitionHidden()') &&
  hostProtocol.includes('StartupSyncDegradedMsg:'),
  'the host must validate the acknowledgement against the active session and publish degraded startup status');
assert.ok(messagesJs.includes('window._wmpActiveSessionId = Number(sessionId) || 0') &&
  messagesJs.includes('StartupSyncDegradedMsg:') &&
  settingsJs.indexOf('hideStreamTransitionBackground(function()') <
    settingsJs.indexOf("request('transition_hidden'") &&
  settingsJs.includes("Number(window._wmpActiveSessionId) !== wmpSessionId") &&
  wmpTransport.includes("command === 'transition_hidden' ? 5000") &&
  wmpTransport.includes("command === 'cancel_request' || command === 'transition_hidden'"),
  'the WebApp must acknowledge the real transition-hide callback with the matching session ID and a bounded request timeout');
const engineStopFunction = engineApi.slice(
  engineApi.indexOf('void ml_engine_stop(void)'),
  engineApi.indexOf('/* Copy for the session lifetime')
);
assert.ok(engineApi.indexOf('ml_avoc_cloud_game_mode_session_begin(game_mode)') <
  engineApi.indexOf('int err = LiStartConnectionEx') &&
  engineStopFunction.indexOf('LiStopConnection();') <
    engineStopFunction.indexOf('ml_avoc_cloud_game_mode_session_end()'),
  'AVOC session state must bracket native connection startup and player teardown');
assert.ok(!engineApi.includes('g_avoc_cloud_game_mode_request_sent') &&
  !engineApi.includes('g_avoc_cloud_game_mode_requested'),
  'the old one-shot AVOC request flags must be removed');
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
const statsTransitionHandler = messagesJs.slice(
  messagesJs.indexOf('function onPerformanceStatsStreamTransitionHidden()'),
  messagesJs.indexOf('function preparePerformanceStatsFirstReveal()')
);
assert.ok(statsTransitionHandler.includes('window.setTimeout(function()') &&
  statsTransitionHandler.includes('}, 1000);') &&
  statsTransitionHandler.includes('requestPerformanceStatsOverlay();') &&
  !statsTransitionHandler.includes('performanceStatsRequestTimer') &&
  !statsTransitionHandler.includes('performanceStatsRevealNotBefore'),
  'automatic statistics collection must be requested one second after the transition is hidden');
const statsLayoutInitializer = messagesJs.slice(
  messagesJs.indexOf('function initializePerformanceStatsLayout()'),
  messagesJs.indexOf('function renderPerformanceStatsText(')
);
const statsLayoutHandler = messagesJs.slice(
  messagesJs.indexOf("msg.indexOf('StatsLayoutMsg: ') === 0"),
  messagesJs.indexOf("msg.indexOf('StatsSessionInfoMsg: ') === 0")
);
assert.ok(statsLayoutInitializer.includes('ensurePerformanceStatsOverlayElements()') &&
  !statsLayoutInitializer.includes('renderPerformanceStatsText(') &&
  !statsLayoutInitializer.includes('performanceStatsPresentationInitialized = true') &&
  statsLayoutHandler.includes('initializePerformanceStatsLayout();'),
  'the immutable layout contract must construct the DOM immediately without consuming the first real render');
const statsRenderer = messagesJs.slice(
  messagesJs.indexOf('function renderPerformanceStatsText('),
  messagesJs.indexOf('function beginPerformanceStatsStream()')
);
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
const statMessageHandler = messagesJs.slice(
  messagesJs.indexOf("} else if (msg.indexOf('StatMsg: ') === 0) {"),
  messagesJs.indexOf("} else if (msg.indexOf('HostLatencyMsg: ') === 0) {")
);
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
const captureTimingApi = engineApi.slice(captureTimingApiStart, captureTimingApiEnd);
assert.ok(captureTimingApi.includes('LiGetCaptureTimingInfo(&timing)') &&
  captureTimingApi.indexOf('LiGetCaptureTimingInfo(&timing)') <
    captureTimingApi.indexOf('if (!__atomic_load_n(&esplus_performance_stats_enabled') &&
  captureTimingApi.includes('out->supported = 1'),
  'WMP capture-timing capability must be reported independently of overlay collection');

const queueDelayMeasurementStart = videoEsplus.indexOf('Measure residence at dequeue');
const queueDelayMeasurementEnd = videoEsplus.indexOf('Snapshot the pacer cancellation epoch', queueDelayMeasurementStart);
const queueDelayMeasurement = videoEsplus.slice(queueDelayMeasurementStart, queueDelayMeasurementEnd);
assert.ok(queueDelayMeasurement.includes('entry.collect_stats') &&
  queueDelayMeasurement.includes('video_pacing_now_ns()') &&
  queueDelayMeasurement.includes('frame_queue_delay_window_total_us') &&
  videoEsplus.includes('entry.enqueue_mono_ns = video_pacing_now_ns()'),
  'WMP must measure transport-queue residence at dequeue, before frame pacing');

assert.ok(engineApiHeader.includes('uint32_t average_frame_queue_delay_us;') &&
  engineApiHeader.includes('uint32_t frame_queue_delay_sample_count;') &&
  engineApi.includes('out->average_frame_queue_delay_us') &&
  engineApi.includes('out->frame_queue_delay_sample_count') &&
  engineApiCs.includes('AverageFrameQueueDelayUs') &&
  engineApiCs.includes('FrameQueueDelaySampleCount') &&
  hostProtocol.includes('Average frame queue delay:') &&
  hostProtocol.includes('stream.FrameQueueDelaySampleCount > 0'),
  'WMP must expose the measured queue-delay average consistently through the native and managed ABI and stats text');
const statsMenuAction = streamUi.slice(
  streamUi.indexOf("id: 'streamMenuToggleStats'"),
  streamUi.indexOf("id: 'streamMenuDisconnect'")
);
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
  'gfeVer', 'rtspUrl', 'codecMode', 'framePacing', 'debugMode',
  'audioEnabled', 'audioConfig', 'opticalOutputEnabled', 'audioSyncEnabled',
  'videoCodec', 'hdr', 'fullRange', 'gameMode', 'disableWarnings',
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
  hostProtocol.includes('StatsSessionInfoMsg: v1|') &&
  emssPlayer.includes('StatsSessionInfoMsg: v1|') &&
  messagesJs.includes("sessionInfoHeader[0] === 'v1'") &&
  emssPlayer.includes("TryPublishPerformanceStatsLayout") &&
  emssPlayer.includes("m_StatsLayoutVideoReady.store(true") &&
  emssMain.includes("uint32_t statsSessionId"),
  'both native engines must publish a session-correlated immutable layout contract after setup');
assert.ok(wmpTransport.includes('requestParameters[key] = parameters[key]') &&
  wmpTransport.includes("return request('start_session', requestParameters)") &&
  wmpTransport.includes("if (key !== 'mouseEmulationStick')"),
  'the WMP transport must forward named startup properties while keeping mouseEmulationStick WebApp-local');
assert.ok(hostProtocol.includes('internal int AudioSyncEnabled;') &&
  hostProtocol.includes('internal int NudgeEnabled;') &&
  hostProtocol.includes('TryBool(Arg(bundle, "nudgeEnabled"), out value.NudgeEnabled)') &&
  hostProtocol.includes('nativeConfig.NudgeEnabled = request.NudgeEnabled;') &&
  engineApiCs.includes('public int NudgeEnabled;') &&
  engineApiHeader.includes('int32_t nudge_enabled;') &&
  engineApi.includes('setenv("MLENGINE_LATENCY_MODE",') &&
  engineApi.includes('nudge_enabled ? "nudge" : "off"') &&
  hostProtocol.includes('Arg(bundle, "audioSyncEnabled")') &&
  hostProtocol.includes('TryBool(Arg(bundle, "audioSyncEnabled"), out value.AudioSyncEnabled)') &&
  hostProtocol.includes('nativeConfig.AudioSyncEnabled = request.AudioSyncEnabled;') &&
  hostProtocol.includes('_engine.StartConfiguredSession(ref nativeConfig)') &&
  engineApi.includes('ml_engine_start_session_config(const ml_engine_session_config *config)') &&
  engineApi.includes('config->debug_mode && config->audio_enabled && config->audio_sync_enabled') &&
  engineApi.includes('setenv("MLENGINE_AUDIO_SYNC",') &&
  engineApi.includes('config->audio_enabled && config->audio_sync_enabled ? "1" : "0"') &&
  engineApi.includes('setenv("MLENGINE_AUDIO_SYNC_DIAGNOSTICS"') &&
  hostProtocol.includes('audio sync policy: ') &&
  hostProtocol.includes('audio sync diagnostics: ') &&
  !hostProtocol.includes('enabled (observe-only)'),
  'WMP must parse the named audio-sync preference and apply native policy with diagnostics separately gated');

assert.ok(settingsJs.includes("storeData('nudgeEnabled', enabled, null)") &&
  settingsJs.includes('nudgeEnabled: boolValue(values.nudgeEnabled, true) ? 1 : 0') &&
  messagesJs.includes('nudgeEnabled: args[37] == null ? true') &&
  settingsJs.includes("$('#audioSyncOption').show();") &&
  settingsJs.includes("$('#audioSyncNativeNote').show();") &&
  settingsJs.includes("backend === 'EMSS' || backend === 'ESPLUSPLAYER'"),
  'audio sync must remain visible and enabled for native WMP while staying hidden for Web Audio');

const audioSyncSubmitStart = audioOpus.indexOf('static void audio_submit_or_queue(');
const audioSyncSubmitEnd = audioOpus.indexOf('static uint64_t opus_monotonic_ns(', audioSyncSubmitStart);
const audioSyncSubmit = audioOpus.slice(audioSyncSubmitStart, audioSyncSubmitEnd);
assert.ok(audioOpus.includes('AUDIO_SYNC_MARGIN_NS 100000000ull') &&
  audioOpus.includes('hypothetical_drops=%llu') &&
  audioOpus.includes('policy_enabled=%d') &&
  audioOpus.includes('getenv("MLENGINE_AUDIO_SYNC")') &&
  audioOpus.includes('getenv("MLENGINE_AUDIO_SYNC_DIAGNOSTICS")') &&
  audioOpus.includes('s_audio_sync_diag.policy_enabled') &&
  audioOpus.includes('s_audio_sync_diag.diagnostics_enabled') &&
  audioSyncSubmit.includes('audio_sync_update_locked(packet->duration_ns') &&
  audioSyncSubmit.includes('if (sync_admit)') &&
  audioSyncSubmit.includes('esplus_submit(&candidate)') &&
  !audioSyncSubmit.includes('if (sync_report) return'),
  'WMP must enforce the 100 ms virtual-input model, keep policy and diagnostics independently configurable, and preserve FIFO draining before optional admission of the new packet');
assert.ok(hostProtocol.includes('_statsEnabled = false;') &&
  hostProtocol.includes('request.PerformanceStats != 0 ? "1" : "0"') &&
  hostProtocol.includes('_engine.SetPerformanceStatsEnabled(0);') &&
  !hostProtocol.includes('Event(appId, remotePort, "StatMsg: ", null);'),
  'WMP must announce only the saved preference at startup and keep all statistics collection disabled until JavaScript requests it');
assert.ok(!engineApi.includes('ml_avoc_force_game_mode_off') &&
  !engineAvoc.includes('avoc_set_game_mode') &&
  !engineAvoc.includes('avoc_get_game_mode'),
  'the active native integration must no longer use conventional Game Mode APIs');
assert.ok(supervisor.includes('AvocSetCloudGameMode(0)'),
  'the independent supervisor must disable Cloud Game Mode using its one-argument ABI');
assert.ok(supervisor.includes('ForceCloudGameModeOff("WMP startup watchdog termination")'),
  'the startup watchdog must disable Cloud Game Mode before force-killing WMP');
assert.ok(supervisor.includes('ForceCloudGameModeOff("unexpected WMP process termination")'),
  'unexpected WMP process death must trigger Cloud Game Mode cleanup in the supervisor');
assert.ok(supervisor.includes('cleanupThread.Join(2500)') && supervisor.includes('cleanup.Join(5000)'),
  'AVOC cleanup waits must be bounded so a stalled firmware call cannot block the WMP watchdog or supervisor exit');
assert.ok(/case "get_logs":[\s\S]{0,220}SendNewNativeDiagnosticLogs\(appId, remotePort, id\)/.test(hostProtocol),
  'legacy get_logs must use the same incremental cursor as get_new_logs');
assert.ok(!hostProtocol.includes('SendDiagnosticLogs('),
  'historical full-ring diagnostic replay must not exist');
assert.ok(hostProtocol.includes('lock (DiagnosticDispatchGate)'),
  'all diagnostic drains must serialize snapshot and event delivery to preserve order');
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

const remotePort = {
  isTrusted: true,
  sendMessage(items, replyPort) {
    assert.strictEqual(replyPort, localPort);
    const request = {};
    items.forEach(item => { request[item.key] = item.value; });
    pendingMessages.push(request);
    const payload = request.command === 'ping'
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
          return {isTrusted: true};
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
        assert.strictEqual(appId, expectedServiceAppId);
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
vm.runInNewContext(source, transportContext);

(async function() {
  runningServiceContexts = [{id: 'stale-wmp-context', appId: expectedServiceAppId}];
  remotePortNotReadyAttempts = 3;
  const connection = await window.ESPlusPlayerTransport.connect();
  assert.strictEqual(remotePortRequests, 4, 'ESPlusPlayer transport must retry while the ServiceApp registers its port');
  assert.strictEqual(connection.trusted, true);
  assert.strictEqual(launchedAppId, expectedServiceAppId);
  assert.deepStrictEqual(launchedAppIds.slice(0, 2),
    [expectedSupervisorAppId, expectedServiceAppId],
    'the independent supervisor must be started and its trusted port verified before WMP launch');
  assert.deepStrictEqual(killedServiceContexts, ['stale-wmp-context'],
    'every new connection must terminate a previous WMP service process before relaunching it');
  assert.strictEqual(runningServiceContexts.length, 2,
    'the previous WMP process and supervisor must be confirmed stopped before relaunch');

  const status = await window.ESPlusPlayerTransport.prepare();
  assert.strictEqual(status.service, 'ready');
  assert.strictEqual(status.engine, 'libmlengine');
  assert.strictEqual(status.sessionState, 'idle');
  assert.strictEqual(status.running, false);
  assert.strictEqual(status.workerActive, false);
  assert.strictEqual(status.playbackClockAvailable, true);
  assert.strictEqual(status.libraryLoaded, true);
  assert.strictEqual(status.esplus, 'symbols_detected');
  assert.strictEqual(status.streamApi, 'set');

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
    ['ping', 'get_status'],
    'preflight must verify readiness and status without sending playback/session commands');

  // Input forwarding depends on the available service channel, not on
  // stream-session state. The service is already running after preflight.
  const launchesBeforePreSessionInput = launchedAppIds.length;
  const inputMessagesBeforePreSessionInput = pendingMessages.length;
  assert.strictEqual(await window.ESPlusPlayerTransport.sendMouseMove(5, 5), true);
  assert.strictEqual(await window.ESPlusPlayerTransport.sendKey(65, 3, 0), true);
  assert.strictEqual(launchedAppIds.length, launchesBeforePreSessionInput,
    'sending controls before stream acceptance must not make a lifecycle decision or launch processes');
  assert.deepStrictEqual(pendingMessages.slice(inputMessagesBeforePreSessionInput).map(message => message.command),
    ['mouse_move', 'input_key'],
    'controls must be forwarded whenever the service channel is available, regardless of session state');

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
    framePacing: true,
    audioSyncEnabled: true,
    nudgeEnabled: false,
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
  assert.strictEqual(startMessage.arg_framePacing, 'true',
    'the saved frame-pacing preference must reach the native WMP service');
  assert.strictEqual(startMessage.arg_audioEnabled, 'false');
  assert.strictEqual(startMessage.arg_audioSyncEnabled, 'true',
    'the saved audio-sync preference must reach the native WMP service by name');
  assert.strictEqual(startMessage.arg_nudgeEnabled, 'false',
    'the saved NUDGE preference must reach the native WMP service by name');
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
  // GameModeStatus is a one-shot per-session state value, not a
  // high-frequency performance sample. It is expected to retain normal
  // transport diagnostics while being forwarded to the overlay.
  const gameModeStatusEvent = 'GameModeStatus: 1';
  messageListener([
    {key: 'protocol', value: 'moonlight-wmp/1'},
    {key: 'type', value: 'event'},
    {key: 'event', value: gameModeStatusEvent}
  ]);
  assert.ok(handledEvents.includes(gameModeStatusEvent),
    'the one-shot GameModeStatus event must reach the WebApp overlay handler');
  assert.ok(debugEntries.some(function(entry) {
    return entry[1] === 'native event received' &&
      entry[2] && entry[2].event === gameModeStatusEvent;
  }), 'the one-shot GameModeStatus event must retain normal transport diagnostics');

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
    .filter(message => !['gamepad_arrival', 'gamepad_state', 'mouse_move', 'mouse_button', 'mouse_scroll', 'input_key', 'get_new_logs'].includes(message.command))
    .map(message => message.command);
  assert.deepStrictEqual(
    foregroundCommands,
    ['ping', 'get_status', 'ping', 'get_surround_upmix_status', 'ping',
      'start_session', 'ping', 'start_session', 'stop_session', 'toggle_stats'],
    'foreground transport requests must retain their order independently of passive diagnostic polling'
  );
  assert.ok(pendingMessages.some(message => message.command === 'get_new_logs'),
    'incremental diagnostic retrieval must issue get_new_logs');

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
  await window.ESPlusPlayerTransport.connect();
  await window.ESPlusPlayerTransport.ping();
  assert.strictEqual(debugEntries.length, debugEntryCount, 'ESPlusPlayer diagnostics must be Debug-only');
  window.ESPlusPlayerTransport.close();

  // A process exit without a native streamTerminated event must be reported
  // through the shared Moonlight termination path, without a JS watchdog.
  window.DEBUG_MODE = true;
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
    window.ESPlusPlayerTransport.connect(),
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
    window.ESPlusPlayerTransport.connect(),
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
  const startRequestCalls = indexSource.split("sendMessage('startRequest', [").slice(1);
  assert.strictEqual(startRequestCalls.length, 2,
    'both resume and launch paths must issue exactly one startRequest');
  assert.ok(startRequestCalls.every(function(call) {
    var argumentsEnd = call.indexOf(']);');
    return argumentsEnd >= 0 &&
      call.slice(0, argumentsEnd).includes('streamSettings.streamingEngine,');
  }), 'both resume and launch requests must pass the selected engine so WMP can be selected');

  const startRequestStart = messagesSource.indexOf("'startRequest': (...args) => {");
  const stopRequestStart = messagesSource.indexOf("'stopRequest':", startRequestStart);
  const startRequestHandler = messagesSource.slice(startRequestStart, stopRequestStart);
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
  assert.ok(/\bframePacing\s*:/.test(messagesSource),
    'the native WMP request must provide frame pacing by its contract property name');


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
  const transitionEntryForBackground = indexSource.slice(transitionEntryStartForBackground, transitionHideStart);
  assert.ok(transitionEntryForBackground.includes('if (!showStatusImmediately && !window._directSmartHubLaunch)') &&
    transitionEntryForBackground.indexOf("$('body').css({ background: 'transparent', backgroundColor: 'transparent' })") <
      transitionEntryForBackground.indexOf("showUiLayer('stream-transition-layer'"),
    'a normal stream must make the body transparent as its startup transition begins to appear');
  assert.ok(indexSource.includes('showStreamTransitionBackground(finishFailure, false, true)') &&
    !messagesSource.includes("$('body').css('backgroundColor', 'transparent')") &&
    !indexSource.includes("$('body, .mdl-layout__container") &&
    messagesSource.includes('showStreamTransitionBackground(showDirectClosingTransition, false, true)') &&
    messagesSource.includes('showStreamTransitionBackground(beginClosingOperations, true, true)'),
    'connection and video-ready callbacks must not independently change the body background');
  const transitionHideStartForBackground = indexSource.indexOf('function hideStreamTransitionBackground(');
  const transitionHideEndForBackground = indexSource.indexOf('// Restore focus only for a confirmed EMSS', transitionHideStartForBackground);
  const transitionHideForBackground = indexSource.slice(transitionHideStartForBackground, transitionHideEndForBackground);
  assert.ok(indexSource.includes('if (!streamTransitionVisible && !streamTransitionHiding)') &&
    indexSource.includes('hideStreamTransitionBackground() owns that hand-off at the start of its fadeout'),
    'the Apps view must not restore the themed body before the closing transition fades out');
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
  const transitionEntryForWebgl = indexSource.slice(transitionEntryStartForWebgl, transitionHideStartForWebgl);
  const transitionHideForWebgl = indexSource.slice(transitionHideStartForWebgl, transitionHideEndForWebgl);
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
  const closeContextFunction = navigationSource.slice(closeContextStart, closeEngineStart);
  const closeEngineFunction = navigationSource.slice(closeEngineStart, closeEngineEnd);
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
  const selectedEngineFunction = messagesSource.slice(selectedEngineStart, selectedEngineEnd);
  const nativeStartStart = messagesSource.indexOf('function startESPlusPlayerSession(args, sessionId) {');
  const nativeStartEnd = messagesSource.indexOf('const SyncFunctions', nativeStartStart);
  const nativeStartFunction = messagesSource.slice(nativeStartStart, nativeStartEnd);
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
    hostProtocol.includes('StartupSyncRecoveredMsg:') &&
    hostProtocol.includes('StartupSyncDegradedMsg:') &&
    hostProtocol.includes('case "transition_hidden":') &&
    hostProtocol.includes('_activeSessionId != sessionId'),
    'session termination, degraded/recovered synchronization notifications and transition acknowledgements must remain session-correlated');

  const nativeHttpStart = utilsJs.indexOf('_openUrlWithTimeout: function(');
  const nativeHttpEnd = utilsJs.indexOf('// Refreshes the server info', nativeHttpStart);
  const nativeHttpMethod = utilsJs.slice(nativeHttpStart, nativeHttpEnd);
  const nativeSelectionIndex = nativeHttpMethod.indexOf('var useNativeWmpHttp = (this._useNativeWmpStreamHttp === true');
  const fetchCallbackIndex = nativeHttpMethod.indexOf('return fetch(preflightUrl, fetchOptions).then(function() {');
  assert.ok(nativeSelectionIndex >= 0 && fetchCallbackIndex > nativeSelectionIndex &&
    nativeHttpMethod.slice(fetchCallbackIndex).includes('if (useNativeWmpHttp) {') &&
    !nativeHttpMethod.slice(fetchCallbackIndex).includes('this._useNativeWmpStreamHttp'),
    'native WMP transport selection must capture the NvHTTP instance flag before entering the unbound fetch callback');

  const resumeStart = utilsJs.indexOf('resumeApp: function(');
  const resumeEnd = utilsJs.indexOf('quitApp: function(', resumeStart);
  const quitEnd = utilsJs.indexOf('updateExternalAddressIP4: function(', resumeEnd);
  const resumeAndQuit = utilsJs.slice(resumeStart, quitEnd);
  assert.ok(resumeAndQuit.includes('this._useNativeWmpStreamHttp === true') &&
    resumeAndQuit.includes('return useNativeWmpHttp') &&
    resumeAndQuit.includes('this._openUrlWithTimeout(resumeUrl, this.ppkstr)') &&
    resumeAndQuit.includes('if (useNativeWmpHttp)') &&
    resumeAndQuit.includes('this._openUrlWithTimeout(cancelUrl, this.ppkstr, onRequestDispatched)'),
    'normal ESPlusPlayer resume and cancel requests must select the native WMP HTTP path during the stream lifecycle');

  assert.ok(wmpTransport.includes('requestParameters.deferExitUntilReleased = true;') &&
    wmpTransport.includes('if (!sessionAcceptedForRelease) return Promise.resolve({'),
    'every ESPlusPlayer session must defer WMP exit, while failed pre-acceptance startup must not relaunch WMP during release');
  const closingStart = messagesJs.indexOf('var runClosingSequence = function()');
  const closingEnd = messagesJs.indexOf("      sequence.then(function() {\n        $('#loadingSpinnerMessage').text(t('Loading Apps...'));", closingStart);
  const closingSequence = messagesJs.slice(closingStart, closingEnd);
  const cancelPosition = closingSequence.indexOf('api.quitApp(null, true)');
  const releasePosition = closingSequence.indexOf('window.ESPlusPlayerTransport.releaseSession()');
  const terminationPosition = closingSequence.indexOf('window.ESPlusPlayerTransport.waitForTermination(5000)');
  assert.ok(cancelPosition >= 0 && releasePosition > cancelPosition &&
    terminationPosition > releasePosition &&
    closingSequence.includes('api._useNativeWmpStreamHttp = false'),
    'normal WMP shutdown must send native /cancel, release the session, wait for service termination, then return host UI traffic to WASM');
  assert.ok(settingsJs.includes("selectedEngineForAudioWarmup !== 'ESPLUSPLAYER'") &&
    settingsJs.includes('startAudioScheduler();'),
    'the WASM stream audio scheduler must not be initialized for native ESPlusPlayer sessions');

  console.log('ESPlusPlayer trusted MessagePort bridge tests passed.');
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
