/*
 * Moonlight ESPlusPlayer native control channel.
 *
 * Control messages use trusted Tizen MessagePorts. This channel is for small
 * commands and status replies only; encoded audio/video packets must use a
 * separate data path.
 */
(function(global) {
  'use strict';

  // Keep the legacy service application ID, MessagePort names, and protocol stable
  // so an app update can continue using the already-registered native service.
  var SERVICE_APP_ID = 'MoonLightS.WmpService';
  var SUPERVISOR_APP_ID = 'MoonLightS.WmpSupervisor';
  var SUPERVISOR_CONTROL_PORT = 'MoonlightWmpSupervisorControl';
  var CONTROL_PORT = 'MoonlightWmpControl';
  var REPLY_PORT = 'MoonlightWmpReply';
  var PROTOCOL = 'moonlight-wmp/1';

  var localPort = null;
  var remotePort = null;
  var supervisorRemotePort = null;
  var listenerId = null;
  var connectPromise = null;
  var connectionReady = false;
  var applicationLifetimeActive = false;
  var applicationBackendStarting = false;
  var applicationShutdownInProgress = false;
  var sessionLifecycleActive = false;
  var supervisorLifecycleMode = 'session-scoped';
  var supervisorEngineVariant = null;
  var supervisorConfiguredResolve = null;
  var supervisorConfiguredReject = null;
  var supervisorStatusWasActive = false;
  var supervisorRecoveryPromise = null;
  var persistentBackendRecovering = false;
  var persistentBackendReconnectPromise = null;
  var applicationBackendStartPromise = null;
  var applicationShutdownPromise = null;
  var nativeHttpQueue = Promise.resolve();
  var nativeHttpIdentity = null;
  var nativeHttpInitialized = false;
  var nativeHttpGeneration = 0;
  var queuedNativePairing = null;

  function invalidateNativeHttpInitialization(reason) {
    nativeHttpInitialized = false;
    nativeHttpGeneration++;
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) {
      debugLog('native HTTP identity initialization invalidated', {
        reason: reason || 'native service lifecycle changed',
        generation: nativeHttpGeneration
      });
    }
  }

  function storeNativeHttpIdentity(certPem, keyPem, uniqueId) {
    if (typeof certPem !== 'string' || !certPem ||
        typeof keyPem !== 'string' || !keyPem ||
        typeof uniqueId !== 'string' || !uniqueId) {
      throw makeError('a complete native HTTP client identity is required');
    }
    if (nativeHttpIdentity &&
        nativeHttpIdentity.certPem === certPem &&
        nativeHttpIdentity.keyPem === keyPem &&
        nativeHttpIdentity.uniqueId === uniqueId) {
      return false;
    }
    nativeHttpIdentity = {
      certPem: certPem,
      keyPem: keyPem,
      uniqueId: uniqueId
    };
    invalidateNativeHttpInitialization('client identity changed');
    return true;
  }

  function ensureNativeHttpInitializedInQueue() {
    if (nativeHttpInitialized) {
      return Promise.resolve({status: 'ok', payload: {code: 0, alreadyInitialized: true}});
    }
    if (!nativeHttpIdentity) {
      return Promise.reject(makeError('native HTTP client identity has not been configured'));
    }

    var identity = nativeHttpIdentity;
    var generation = nativeHttpGeneration;
    return request('http_init', {
      certPem: identity.certPem,
      keyPem: identity.keyPem,
      uniqueId: identity.uniqueId
    }).then(function(response) {
      var payload = response && response.payload ? response.payload : {};
      if (!response || response.status !== 'ok' ||
          typeof payload.code !== 'number' || payload.code !== 0) {
        throw makeError('native HTTP client identity initialization failed');
      }
      if (generation !== nativeHttpGeneration || identity !== nativeHttpIdentity) {
        throw makeError('native WMP process changed during HTTP identity initialization');
      }
      nativeHttpInitialized = true;
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) {
        debugLog('native HTTP client identity initialized', {
          generation: generation
        });
      }
      return response;
    });
  }

  function ensureNativeHttpInitialized() {
    if (!nativeHttpIdentity) return Promise.resolve(false);
    return enqueueNativeHttp(ensureNativeHttpInitializedInQueue);
  }

  function enqueueNativeHttp(operation) {
    var result = nativeHttpQueue.catch(function() {}).then(operation);
    // Keep the queue locked until a timed-out native request has actually drained.
    nativeHttpQueue = result.then(function(value) {
      if (value && value.__nativeHttpQueueBarrier) return value.__nativeHttpQueueBarrier;
    }, function() {}).then(function() {}, function() {});
    return result.then(function(value) {
      return value && value.__nativeHttpQueueResult ? value.__nativeHttpQueueResult : value;
    });
  }
  var nextRequestId = 0;
  var pending = Object.create(null);
  var startupDiagnosticPollTimer = null;
  var startupDiagnosticPollCount = 0;
  var startupDiagnosticPollStartedAt = 0;
  var startupDiagnosticPollDelayMs = 1000;
  var startupDiagnosticPollingActive = false;
  var startupDiagnosticPollInFlight = null;
  var startupDiagnosticFinalSnapshotRequested = false;
  var startupDiagnosticTerminalEventSeen = false;
  var nativeTerminationEventSeen = false;
  var appStatusListenerId = null;
  var serviceStatusWasActive = false;
  var startSessionPending = false;
  var startSessionAccepted = false;
  // Tracks whether this process accepted a session that still needs its
  // deferred-exit release, independently of the input gate closed by stopStream().
  var sessionAcceptedForRelease = false;
  var serviceExitObservedDuringStart = false;
  var unexpectedServiceExitReported = false;
  var supervisorTerminationObserved = false;
  var supervisorTerminationDetail = null;

  // Passive log retrieval only: this never changes stream state, readiness,
  // recovery, or termination. It keeps diagnostics flowing while the native
  // StartSessionV2 call is still in progress. The service owns session state.

  function debugLog(stage, details) {
    // The runtime log policy also filters console.debug, but keep this guard
    // here so ESPlusPlayer diagnostics can never leak into a non-Debug build.
    if (DEBUG_MODE !== true ||
        !global.console ||
        typeof global.console.debug !== 'function') return;
    try {
      global.console.debug('[esplusplayer]', stage, details === undefined ? '' : details);
    } catch (error) {}
  }

  function errorDetails(error) {
    if (typeof error === 'number' && isFinite(error)) {
      return {name: null, message: String(error), code: error, nativeCode: error};
    }
    if (!error) return {message: String(error)};
    return {
      name: error.name || null,
      message: error.message !== undefined ? error.message : String(error),
      code: error.code !== undefined ? error.code : null,
      symbolicCode: error.symbolicCode !== undefined ? error.symbolicCode : null,
      category: error.category !== undefined ? error.category : null,
      backend: error.backend !== undefined ? error.backend : null,
      stage: error.stage !== undefined ? error.stage : null,
      nativeCode: error.nativeCode !== undefined ? error.nativeCode : null,
      nativePayload: error.nativePayload !== undefined ? error.nativePayload : null,
      nativeRawPayload: error.nativeRawPayload !== undefined ? error.nativeRawPayload : null,
      cause: error.cause !== undefined ? error.cause : null,
      domain: error.domain !== undefined ? error.domain : null
    };
  }

  function summarizePayload(command, payload) {
    if (!payload || typeof payload !== 'object' || command !== 'start_session') return {};
    return {
      hostProvided: !!payload.host,
      resolution: payload.w && payload.h ? String(payload.w) + 'x' + String(payload.h) : null,
      fps: payload.fps,
      bitrateKbps: payload.bitrate,
      codecMode: payload.codecMode,
      audioEnabled: payload.audioEnabled === true,
      audioConfig: payload.audioConfig,
      opticalOutputEnabled: !!payload.opticalOutputEnabled,
      videoCodec: payload.videoCodec,
      hdr: !!payload.hdr,
      fullRange: !!payload.fullRange,
      gameMode: payload.gameMode === true,
      audioSync: payload.audioSync === true,
      videoSync: payload.videoSync !== false,
      debugMode: payload.debugMode === true
    };
  }

  function makeError(message) {
    return new Error('ESPlusPlayer transport: ' + message);
  }

  function requiresNativeOnlyApplicationBackend() {
    if (!global.MoonlightPlatformProbe ||
        typeof global.MoonlightPlatformProbe.getApplicationBackend !== 'function') {
      throw makeError('The immutable Moonlight application-backend decision is unavailable');
    }
    return global.MoonlightPlatformProbe.getApplicationBackend() === 'WMP';
  }

  // Every stream starts from a new ServiceApplication process. MessagePort
  // names are process-scoped, so a previous process must be fully gone before
  // the new process is launched and its ports are requested.
  var SERVICE_STOP_VERIFY_ATTEMPTS = 30;
  var SERVICE_STOP_VERIFY_DELAY_MS = 100;
  var SERVICE_LIFECYCLE_CALLBACK_TIMEOUT_MS = 5000;

  function getRunningServiceContexts(applicationId, timeoutMs) {
    applicationId = applicationId || SERVICE_APP_ID;
    return new Promise(function(resolve, reject) {
      try {
        if (!global.tizen || !tizen.application ||
            typeof tizen.application.getAppsContext !== 'function') {
          throw makeError('Tizen running-application inspection is unavailable');
        }
        var settled = false;
        var timeoutId = global.setTimeout(function() {
          if (settled) return;
          settled = true;
          reject(makeError('checking the native service state timed out'));
        }, timeoutMs || SERVICE_LIFECYCLE_CALLBACK_TIMEOUT_MS);
        tizen.application.getAppsContext(function(contexts) {
          if (settled) return;
          settled = true;
          global.clearTimeout(timeoutId);
          contexts = Array.isArray(contexts) ? contexts : [];
          resolve(contexts.filter(function(context) {
            return context && context.appId === applicationId;
          }));
        }, function(error) {
          if (settled) return;
          settled = true;
          global.clearTimeout(timeoutId);
          reject(makeError('could not inspect running native services: ' +
            (error && error.message ? error.message : String(error))));
        });
      } catch (error) {
        reject(error && error.message && error.message.indexOf('ESPlusPlayer transport:') === 0
          ? error
          : makeError('could not inspect running native services: ' +
            (error && error.message ? error.message : String(error))));
      }
    });
  }

  function waitForServiceStopped(applicationId, attempt) {
    return getRunningServiceContexts(applicationId).then(function(contexts) {
      if (contexts.length === 0) return true;
      if (attempt >= SERVICE_STOP_VERIFY_ATTEMPTS) {
        throw makeError('previous native service did not stop completely');
      }
      return new Promise(function(resolve) {
        global.setTimeout(resolve, SERVICE_STOP_VERIFY_DELAY_MS);
      }).then(function() {
        return waitForServiceStopped(applicationId, attempt + 1);
      });
    });
  }

  function stopExistingApplication(applicationId, label) {
    return getRunningServiceContexts(applicationId).then(function(contexts) {
      if (contexts.length === 0) {
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('no previous native application process is running', {
          serviceAppId: applicationId
        });
        return true;
      }
      if (!tizen.application || typeof tizen.application.kill !== 'function') {
        throw makeError('Tizen application termination is unavailable; cannot guarantee a clean service start');
      }

      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('stopping previous native application process', {
        serviceAppId: applicationId,
        runningInstances: contexts.length
      });

      return contexts.reduce(function(chain, context) {
        return chain.then(function() {
          return new Promise(function(resolve, reject) {
            var settled = false;
            var timeoutId = global.setTimeout(function() {
              if (settled) return;
              settled = true;
              reject(makeError('stopping the previous native service timed out'));
            }, SERVICE_LIFECYCLE_CALLBACK_TIMEOUT_MS);
            function finish(error) {
              if (settled) return;
              settled = true;
              global.clearTimeout(timeoutId);
              if (error) reject(error);
              else resolve();
            }
            try {
              tizen.application.kill(context.id, function() {
                if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('previous native application process termination requested', {
                  serviceAppId: applicationId,
                  contextId: context.id
                });
                finish();
              }, function(error) {
                // The process may have exited between getAppsContext and kill.
                // The mandatory verification below decides whether it is gone.
                if (error && error.name === 'NotFoundError') {
                  finish();
                  return;
                }
                finish(makeError('could not stop previous native service: ' +
                  (error && error.message ? error.message : String(error))));
              });
            } catch (error) {
              finish(makeError('could not stop previous native service: ' +
                (error && error.message ? error.message : String(error))));
            }
          });
        });
      }, Promise.resolve()).then(function() {
        return waitForServiceStopped(applicationId, 0);
      });
    });
  }

  function stopExistingService() {
    return stopExistingApplication(SERVICE_APP_ID, 'ESPlusPlayer');
  }

  function stopExistingSupervisor() {
    return stopExistingApplication(SUPERVISOR_APP_ID, 'WMP supervisor');
  }

  function sendSupervisorControl(command, values) {
    if (!supervisorRemotePort || supervisorRemotePort.isTrusted !== true || !localPort) {
      return Promise.reject(makeError('trusted WMP supervisor control channel is unavailable'));
    }
    var items = [
      {key: 'protocol', value: 'moonlight-wmp-supervisor/1'},
      {key: 'command', value: command}
    ];
    Object.keys(values || {}).forEach(function(key) {
      if (values[key] === undefined || values[key] === null) return;
      items.push({key: key, value: String(values[key])});
    });
    try {
      supervisorRemotePort.sendMessage(items, localPort);
      return Promise.resolve(true);
    } catch (error) {
      return Promise.reject(makeError('could not send supervisor command: ' +
        (error && error.message ? error.message : String(error))));
    }
  }

  function configureSupervisor(lifecycleMode, engineVariant) {
    return new Promise(function(resolve, reject) {
      if (supervisorConfiguredResolve) {
        reject(makeError('a supervisor configuration request is already pending'));
        return;
      }
      var timeoutId = global.setTimeout(function() {
        supervisorConfiguredResolve = null;
        supervisorConfiguredReject = null;
        reject(makeError('WMP supervisor did not acknowledge its lifecycle configuration'));
      }, SERVICE_LIFECYCLE_CALLBACK_TIMEOUT_MS);
      supervisorConfiguredResolve = function() {
        global.clearTimeout(timeoutId);
        supervisorConfiguredResolve = null;
        supervisorConfiguredReject = null;
        supervisorStatusWasActive = true;
        resolve(true);
      };
      supervisorConfiguredReject = function(error) {
        global.clearTimeout(timeoutId);
        supervisorConfiguredResolve = null;
        supervisorConfiguredReject = null;
        reject(error);
      };
      sendSupervisorControl('configure_mode', {
        lifecycleMode: lifecycleMode,
        engineVariant: engineVariant
      }).catch(function(error) {
        if (supervisorConfiguredReject) supervisorConfiguredReject(error);
      });
    });
  }

  function launchSupervisorAndWait(lifecycleMode, engineVariant) {
    return new Promise(function(resolve, reject) {
      if (!global.tizen || !tizen.application ||
          typeof tizen.application.launch !== 'function' ||
          !tizen.messageport ||
          typeof tizen.messageport.requestTrustedRemoteMessagePort !== 'function') {
        reject(makeError('Tizen APIs required by the independent WMP supervisor are unavailable'));
        return;
      }

      var attempt = 0;
      var maxAttempts = 30;
      function openSupervisorPort() {
        attempt++;
        try {
          var candidate = tizen.messageport.requestTrustedRemoteMessagePort(
            SUPERVISOR_APP_ID, SUPERVISOR_CONTROL_PORT
          );
          if (!candidate || candidate.isTrusted !== true) {
            throw makeError('trusted WMP supervisor control port is unavailable');
          }
          supervisorRemotePort = candidate;
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('independent WMP process supervisor is ready', {
            supervisorAppId: SUPERVISOR_APP_ID,
            controlPort: SUPERVISOR_CONTROL_PORT,
            attempts: attempt
          });
          configureSupervisor(lifecycleMode, engineVariant).then(resolve, reject);
        } catch (error) {
          var notReady = error && (error.name === 'NotFoundError' ||
            /port.{0,80}not found|not found.{0,80}port/i.test(error.message || ''));
          if (notReady && attempt < maxAttempts) {
            global.setTimeout(openSupervisorPort, 100);
            return;
          }
          reject(makeError('independent WMP supervisor did not publish its trusted control port: ' +
            (error && error.message ? error.message : String(error))));
        }
      }

      try {
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('launching independent WMP process supervisor', {
          supervisorAppId: SUPERVISOR_APP_ID
        });
        tizen.application.launch(SUPERVISOR_APP_ID, function() {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('independent WMP supervisor launch callback succeeded', {
            supervisorAppId: SUPERVISOR_APP_ID
          });
          openSupervisorPort();
        }, function(error) {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('independent WMP supervisor launch failed', {
            supervisorAppId: SUPERVISOR_APP_ID,
            error: errorDetails(error)
          });
          reject(makeError('could not launch independent WMP supervisor: ' +
            (error && error.message ? error.message : String(error))));
        });
      } catch (error) {
        reject(makeError('could not launch independent WMP supervisor: ' +
          (error && error.message ? error.message : String(error))));
      }
    });
  }

  // Tizen reports application activation/deactivation directly. This is an
  // OS lifecycle notification, not a JavaScript stream watchdog or a session
  // state inference. It lets the UI report a native process that vanished
  // without sending its streamTerminated event.
  function recoverSupervisorProcess() {
    if (supervisorRecoveryPromise || supervisorLifecycleMode !== 'application-scoped') {
      return supervisorRecoveryPromise || Promise.resolve(false);
    }
    var attempt = 0;
    function launchAndReconcile() {
      attempt++;
      supervisorRemotePort = null;
      return launchSupervisorAndWait(
        supervisorLifecycleMode, supervisorEngineVariant
      ).then(function() {
        return getRunningServiceContexts(SERVICE_APP_ID);
      }).then(function(contexts) {
        return sendSupervisorControl('ensure_backend', {
          backendPresent: contexts.length > 0
        });
      }).then(function() {
        supervisorStatusWasActive = true;
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('WMP supervisor recovered and backend state reconciled', {
          attempt: attempt
        });
        return true;
      }).catch(function(error) {
        if (attempt >= 5) throw error;
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('WMP supervisor recovery attempt failed; retrying', {
          attempt: attempt,
          error: errorDetails(error)
        });
        return delay(Math.min(8000, 500 << (attempt - 1))).then(launchAndReconcile);
      });
    }
    supervisorRecoveryPromise = launchAndReconcile().then(function(value) {
      supervisorRecoveryPromise = null;
      return value;
    }, function(error) {
      supervisorRecoveryPromise = null;
      throw error;
    });
    return supervisorRecoveryPromise;
  }

  function registerServiceStatusListener() {
    if (!global.tizen || !tizen.application ||
        typeof tizen.application.addAppStatusChangeListener !== 'function' ||
        typeof tizen.application.removeAppStatusChangeListener !== 'function') {
      throw makeError('Tizen native service status notifications are unavailable');
    }

    serviceStatusWasActive = false;
    supervisorStatusWasActive = false;
    startSessionPending = false;
    startSessionAccepted = false;
    sessionAcceptedForRelease = false;
    serviceExitObservedDuringStart = false;
    unexpectedServiceExitReported = false;
    nativeTerminationEventSeen = false;
    supervisorTerminationObserved = false;
    supervisorTerminationDetail = null;

    appStatusListenerId = tizen.application.addAppStatusChangeListener(
      function(appId, isActive) {
        if (appId === SUPERVISOR_APP_ID) {
          if (isActive) {
            supervisorStatusWasActive = true;
            return;
          }
          if (!supervisorStatusWasActive ||
              supervisorLifecycleMode !== 'application-scoped') return;
          supervisorStatusWasActive = false;
          getRunningServiceContexts(SUPERVISOR_APP_ID).then(function(contexts) {
            if (!contexts.length && supervisorLifecycleMode === 'application-scoped') {
              recoverSupervisorProcess().catch(function() {});
            } else if (contexts.length) {
              supervisorStatusWasActive = true;
            }
          }).catch(function(error) {
            if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('could not verify supervisor process after inactive notification', {
              error: errorDetails(error)
            });
          });
          return;
        }
        if (appId !== SERVICE_APP_ID) return;
        if (isActive) {
          serviceStatusWasActive = true;
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('Tizen reports the native service as active', {serviceAppId: SERVICE_APP_ID});
          return;
        }

        if (!serviceStatusWasActive) return;
        serviceStatusWasActive = false;
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('Tizen reports the native service as inactive; verifying its process context', {
          serviceAppId: SERVICE_APP_ID,
          startSessionPending: startSessionPending,
          startSessionAccepted: startSessionAccepted,
          nativeTerminationEventSeen: nativeTerminationEventSeen
        });
        if (nativeTerminationEventSeen || unexpectedServiceExitReported) return;

        try {
          tizen.application.getAppsContext(function(contexts) {
            contexts = Array.isArray(contexts) ? contexts : [];
            var stillRunning = contexts.some(function(context) {
              return context && context.appId === SERVICE_APP_ID;
            });
            if (stillRunning) {
              // An inactive application can still have a live process. Do not
              // turn an activation-state change into a stream failure.
              serviceStatusWasActive = true;
              if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native service became inactive but its process is still running', {
                serviceAppId: SERVICE_APP_ID
              });
              return;
            }

            if (supervisorLifecycleMode === 'application-scoped') {
              handlePersistentBackendLoss('Tizen confirmed that the persistent WMP process disappeared');
              return;
            }
            if (nativeTerminationEventSeen || unexpectedServiceExitReported) return;
            if (startSessionPending) {
              serviceExitObservedDuringStart = true;
              var startError = makeError('native service exited unexpectedly while starting the stream');
              Object.keys(pending).forEach(function(id) {
                var pendingRequest = pending[id];
                if (!pendingRequest || pendingRequest.command !== 'start_session') return;
                delete pending[id];
                if (pendingRequest.timeoutId !== null && pendingRequest.timeoutId !== undefined) {
                  global.clearTimeout(pendingRequest.timeoutId);
                }
                pendingRequest.reject(startError);
                if (pendingRequest.complete) pendingRequest.complete();
              });
              return;
            }
            if (startSessionAccepted) reportUnexpectedServiceExit();
          }, function(error) {
            var details = errorDetails(error);
            var reason = 'Tizen reported the ESPlusPlayer service as inactive, but its process status could not be verified: ' +
              details.message;
            if (global.console && typeof global.console.error === 'function') {
              global.console.error('[esplusplayer] Could not verify native service process after Tizen status change', {
                serviceAppId: SERVICE_APP_ID,
                error: details
              });
            }
            if (startSessionPending) {
              serviceExitObservedDuringStart = true;
              var verificationError = makeError(reason);
              Object.keys(pending).forEach(function(id) {
                var pendingRequest = pending[id];
                if (!pendingRequest || pendingRequest.command !== 'start_session') return;
                delete pending[id];
                if (pendingRequest.timeoutId !== null && pendingRequest.timeoutId !== undefined) {
                  global.clearTimeout(pendingRequest.timeoutId);
                }
                pendingRequest.reject(verificationError);
                if (pendingRequest.complete) pendingRequest.complete();
              });
            } else if (startSessionAccepted) {
              reportUnexpectedServiceExit(reason);
            }
          });
        } catch (error) {
          var details = errorDetails(error);
          var reason = 'Tizen reported the ESPlusPlayer service as inactive, but process verification failed: ' +
            details.message;
          if (global.console && typeof global.console.error === 'function') {
            global.console.error('[esplusplayer] Native service status verification failed', {
              serviceAppId: SERVICE_APP_ID,
              error: details
            });
          }
          if (startSessionPending) {
            serviceExitObservedDuringStart = true;
            var verificationError = makeError(reason);
            Object.keys(pending).forEach(function(id) {
              var pendingRequest = pending[id];
              if (!pendingRequest || pendingRequest.command !== 'start_session') return;
              delete pending[id];
              if (pendingRequest.timeoutId !== null && pendingRequest.timeoutId !== undefined) {
                global.clearTimeout(pendingRequest.timeoutId);
              }
              pendingRequest.reject(verificationError);
              if (pendingRequest.complete) pendingRequest.complete();
            });
          } else if (startSessionAccepted) {
            reportUnexpectedServiceExit(reason);
          }
        }
      }
    );
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('Tizen native service status listener registered', {
      serviceAppId: SERVICE_APP_ID,
      listenerId: appStatusListenerId
    });
  }

  function handlePersistentBackendLoss(reason) {
    if (supervisorLifecycleMode !== 'application-scoped' || persistentBackendRecovering)
      return;
    persistentBackendRecovering = true;
    invalidateNativeHttpInitialization('persistent WMP backend process lost');
    var streamWasActive = startSessionPending || startSessionAccepted;
    startSessionPending = false;
    startSessionAccepted = false;
    sessionAcceptedForRelease = false;
    serviceStatusWasActive = false;
    remotePort = null;
    connectionReady = false;
    connectPromise = null;
    Object.keys(pending).forEach(function(id) {
      var pendingRequest = pending[id];
      delete pending[id];
      if (pendingRequest.timeoutId !== null && pendingRequest.timeoutId !== undefined)
        global.clearTimeout(pendingRequest.timeoutId);
      pendingRequest.reject(makeError('persistent WMP backend is restarting'));
      if (pendingRequest.complete) pendingRequest.complete();
    });
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) stopStartupDiagnosticPolling('persistent_backend_restarting');
    if (streamWasActive && !nativeTerminationEventSeen) {
      nativeTerminationEventSeen = true;
      global.pendingStreamApiMessage = reason ||
        'The persistent native backend terminated unexpectedly and is being restarted.';
      if (typeof global.handleMessage === 'function')
        global.handleMessage('streamTerminated: -1');
    }
  }

  function recoverPersistentBackendConnection() {
    if (supervisorLifecycleMode !== 'application-scoped' || !persistentBackendRecovering)
      return Promise.resolve(false);
    if (persistentBackendReconnectPromise) return persistentBackendReconnectPromise;
    var attempt = 0;
    function openPort() {
      attempt++;
      try {
        var candidate = tizen.messageport.requestTrustedRemoteMessagePort(
          SERVICE_APP_ID, CONTROL_PORT
        );
        if (!candidate || candidate.isTrusted !== true)
          throw makeError('recovered WMP control port is not trusted');
        remotePort = candidate;
        connectionReady = true;
        connectPromise = Promise.resolve({
          serviceAppId: SERVICE_APP_ID,
          controlPort: CONTROL_PORT,
          trusted: true
        });
        return waitForServiceReady(0).then(function() {
          return request('probe_esplus');
        }).then(validatePreflightStatus).then(function(status) {
          return ensureNativeHttpInitialized().then(function() {
            return status;
          });
        }).then(function(status) {
          applicationLifetimeActive = true;
          persistentBackendRecovering = false;
          supervisorTerminationObserved = false;
          nativeTerminationEventSeen = false;
          unexpectedServiceExitReported = false;
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('persistent WMP backend is ready after recovery', {
            attempts: attempt,
            engineVariant: supervisorEngineVariant
          });
          return status;
        }).catch(function(error) {
          remotePort = null;
          connectionReady = false;
          connectPromise = null;
          if (attempt < 50) return delay(200).then(openPort);
          throw error;
        });
      } catch (error) {
        if (attempt < 50) return delay(200).then(openPort);
        return Promise.reject(error);
      }
    }
    persistentBackendReconnectPromise = delay(100).then(openPort).then(function(value) {
      persistentBackendReconnectPromise = null;
      return value;
    }, function(error) {
      persistentBackendReconnectPromise = null;
      throw error;
    });
    return persistentBackendReconnectPromise;
  }

  function reportUnexpectedServiceExit(reason) {
    if (unexpectedServiceExitReported || nativeTerminationEventSeen) return;
    unexpectedServiceExitReported = true;
    var message = reason || 'The ESPlusPlayer native service exited unexpectedly without reporting stream termination.';
    if (global.console && typeof global.console.error === 'function') {
      global.console.error('[esplusplayer] Native service process exited unexpectedly', {
        serviceAppId: SERVICE_APP_ID,
        message: message
      });
    }
    global.pendingStreamApiMessage = message;
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) stopStartupDiagnosticPolling('native_service_exited_unexpectedly');
    close();
    if (typeof global.handleMessage === 'function') {
      global.handleMessage('streamTerminated: -1');
    }
  }

  function delay(milliseconds) {
    return new Promise(function(resolve) {
      global.setTimeout(resolve, milliseconds);
    });
  }

  function readMessage(items) {
    var result = {};
    if (!Array.isArray(items)) return result;
    items.forEach(function(item) {
      if (!item || typeof item.key !== 'string') return;
      var value = item.value;
      result[item.key] = Array.isArray(value) ? value[0] : value;
    });
    return result;
  }

  function handleMessage(items) {
    var message = readMessage(items);
    if (message.protocol !== PROTOCOL) {
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('ignored MessagePort message with unexpected protocol', {
        receivedProtocol: message.protocol || null
      });
      return;
    }

    if (message.type === 'response_chunk') {
      var chunkId = String(message.id || '');
      var chunkRequest = pending[chunkId];
      if (!chunkRequest) return;

      var chunkIndex = Number(message.chunkIndex);
      var chunkCount = Number(message.chunkCount);
      if (!isFinite(chunkIndex) || Math.floor(chunkIndex) !== chunkIndex ||
          !isFinite(chunkCount) || Math.floor(chunkCount) !== chunkCount ||
          chunkCount < 1 || chunkCount > 1000000 ||
          chunkIndex < 0 || chunkIndex >= chunkCount ||
          typeof message.payloadChunk !== 'string') {
        delete pending[chunkId];
        if (chunkRequest.timeoutId !== null && chunkRequest.timeoutId !== undefined)
          global.clearTimeout(chunkRequest.timeoutId);
        if (chunkRequest.complete) chunkRequest.complete();
        var invalidChunkError = makeError('native service returned an invalid response chunk');
        invalidChunkError.nativeRawPayload = message;
        chunkRequest.reject(invalidChunkError);
        return;
      }

      var assembly = chunkRequest.responseChunks;
      if (!assembly) {
        assembly = {
          status: String(message.status || 'error'),
          count: chunkCount,
          parts: new Array(chunkCount),
          received: 0
        };
        chunkRequest.responseChunks = assembly;
      } else if (assembly.count !== chunkCount ||
                 assembly.status !== String(message.status || 'error')) {
        delete pending[chunkId];
        if (chunkRequest.timeoutId !== null && chunkRequest.timeoutId !== undefined)
          global.clearTimeout(chunkRequest.timeoutId);
        if (chunkRequest.complete) chunkRequest.complete();
        var inconsistentChunksError = makeError('native service returned inconsistent response chunks');
        inconsistentChunksError.nativeRawPayload = {
          previousStatus: assembly.status,
          previousChunkCount: assembly.count,
          previousChunks: assembly.parts,
          receivedMessage: message
        };
        chunkRequest.reject(inconsistentChunksError);
        return;
      }

      if (assembly.parts[chunkIndex] === undefined) {
        assembly.parts[chunkIndex] = message.payloadChunk;
        assembly.received++;
      }

      if (assembly.received === assembly.count) {
        var completePayload = assembly.parts.join('');
        handleMessage([
          {key: 'protocol', value: PROTOCOL},
          {key: 'id', value: chunkId},
          {key: 'type', value: 'response'},
          {key: 'status', value: assembly.status},
          {key: 'payload', value: completePayload}
        ]);
      }
      return;
    }

    if (message.type === 'event') {
      if (String(message.event || '').indexOf('networkTestProgress:') === 0) {
        var networkTestToken = String(message.event).substring('networkTestProgress:'.length);
        if (typeof global.handleNetworkTestProgress === 'function')
          global.handleNetworkTestProgress(networkTestToken, message.detail || '');
        return;
      }
      if (message.event === 'surroundUpmixFailed') {
        // This is session state, not a response to any pending request. Keep
        // its reason separate from request IDs and forward only to new UI code.
        var failureDetail = String(message.detail || '');
        var structuredFailure = /^(\d+):(\d+):(-?\d+)$/.exec(failureDetail);
        var failureReason = /^\d+$/.test(failureDetail)
          ? Number(failureDetail)
          : (structuredFailure ? Number(structuredFailure[1]) : 0);
        if (typeof global.handleSurroundUpmixFailure === 'function') {
          if (structuredFailure) {
            global.handleSurroundUpmixFailure(
              Number(structuredFailure[1]),
              Number(structuredFailure[2]),
              Number(structuredFailure[3]));
          } else {
            global.handleSurroundUpmixFailure(failureReason);
          }
        }
        return;
      }
      if (/^streamTerminated:/.test(String(message.event || ''))) {
        nativeTerminationEventSeen = true;
        if (unexpectedServiceExitReported) return;
      }
      if (message.event === 'wmpSupervisorConfigured') {
        if (supervisorConfiguredResolve) supervisorConfiguredResolve();
        return;
      }
      if (message.event === 'wmpBackendReady') {
        if (supervisorLifecycleMode === 'application-scoped') {
          recoverPersistentBackendConnection().catch(function(error) {
            if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('persistent WMP backend reconnection failed', {
              error: errorDetails(error)
            });
          });
        }
        return;
      }
      if (message.event === 'wmpSupervisorTerminated') {
        supervisorTerminationObserved = true;
        supervisorTerminationDetail = message.detail || 'Tizen ApplicationManager reported WMP termination';
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('independent Tizen supervisor reported WMP process termination', {
          detail: supervisorTerminationDetail,
          startSessionPending: startSessionPending,
          startSessionAccepted: startSessionAccepted
        });
        if (supervisorLifecycleMode === 'application-scoped') {
          handlePersistentBackendLoss('Persistent WMP backend terminated: ' +
            supervisorTerminationDetail);
          return;
        }
        if (nativeTerminationEventSeen || unexpectedServiceExitReported) return;
        if (startSessionPending) {
          serviceExitObservedDuringStart = true;
          var supervisorStartError = makeError('native service process terminated during startup: ' +
            supervisorTerminationDetail);
          Object.keys(pending).forEach(function(id) {
            var supervisorPending = pending[id];
            if (!supervisorPending || supervisorPending.command !== 'start_session') return;
            delete pending[id];
            if (supervisorPending.timeoutId !== null && supervisorPending.timeoutId !== undefined) {
              global.clearTimeout(supervisorPending.timeoutId);
            }
            supervisorPending.reject(supervisorStartError);
            if (supervisorPending.complete) supervisorPending.complete();
          });
        } else if (startSessionAccepted) {
          reportUnexpectedServiceExit('Independent Tizen supervisor confirmed native process termination: ' +
            supervisorTerminationDetail);
        }
        return;
      }
      if (message.event === 'wmpDiagnosticReady') {
        // This event marks the StartSessionV2 call boundary, not video readiness.
        // Incremental polling already retrieves the buffered startup trace; avoid
        // a full snapshot here, which would flood MessagePort during initialization.
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native StartSessionV2 call returned; incremental diagnostics remain active', {});
      } else if (message.event === 'displayVideo') {
        // The native host emits displayVideo after confirming that video output is ready.
        startupDiagnosticTerminalEventSeen = true;
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) stopStartupDiagnosticPolling('video_ready');
        startupDiagnosticFinalSnapshotRequested = false;
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) requestFinalStartupDiagnosticSnapshot('video_ready');
      } else if (/^streamTerminated:/.test(String(message.event || ''))) {
        startupDiagnosticTerminalEventSeen = true;
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) stopStartupDiagnosticPolling('stream_terminated');
        // Take a second snapshot after native teardown; StartSessionV2's
        // return snapshot may predate its final error/cleanup records.
        startupDiagnosticFinalSnapshotRequested = false;
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) requestFinalStartupDiagnosticSnapshot('stream_terminated');
      }
      if (message.event === 'Connection Established') {
        nativeGamepadMask = 0;
      }
      if (message.event === 'wmpDiagnosticReady') {
        return;
      }
      if (message.event === 'wmpNativeDiag') {
        if (DEBUG_MODE === true && global.console &&
            typeof global.console.info === 'function') {
          global.console.info('[esplusplayer/diag]', message.detail || '');
        }
        return;
      }
      if (message.event === 'wmpNativeLog') {
        if (DEBUG_MODE === true && global.console &&
            typeof global.console.info === 'function') {
          global.console.info('[esplusplayer/native]', message.detail || '');
        }
        return;
      }
      if (message.event === 'wmpHostDiagnostic') {
        if (DEBUG_MODE === true && global.console &&
            typeof global.console.info === 'function') {
          global.console.info('[esplusplayer/host]', message.detail || '');
        }
        return;
      }
      if (message.event === 'wmpDiagnostic') {
        // This snapshot is also forwarded through the host diagnostic log.
        // Keep the event for lifecycle/UI consumers without printing it twice.
        return;
      }
      // Forward performance samples to the WebApp overlay, but keep their
      // high-frequency payloads out of the transport diagnostic log.
      var isPerformanceStatsSample = /^(StatMsg: |StatsSessionInfoMsg: |StatsLayoutMsg: |GraphMsg: |HostLatencyMsg: |ProgressMsg: )/.test(String(message.event || ''));
      if (!isPerformanceStatsSample) {
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native event received', {
          event: message.event || null,
          detail: message.detail || null
        });
      }
      if (message.event && /^wmpPlayerError: /.test(String(message.event))) {
        var playerErrorCode = String(message.event).slice('wmpPlayerError: '.length);
        global.pendingStreamApiMessage = message.detail || ('ESPlus player error ' + playerErrorCode);
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native player error reported', {
          code: playerErrorCode,
          detail: message.detail || null
        });
        // A fatal player error is followed by streamTerminated from the native
        // host. Do not show the transient connection-warning overlay here:
        // the shared stream-termination path owns the closing transition and
        // the final error dialog for both ESPlusPlayer and EMSS.
        return;
      }
      var audioProcessingEvent = message.event && String(message.event).match(
        /^wmpAudioProcessing: (Hardware|Software)$/
      );
      if (audioProcessingEvent) {
        if (typeof global.updatePerformanceStatsAudioProcessingRoute === 'function') {
          global.updatePerformanceStatsAudioProcessingRoute(audioProcessingEvent[1]);
        }
        return;
      }
      var audioInputCodecEvent = message.event && String(message.event).match(
        /^wmpAudioInputCodec: (OPUS|AC-3|E-AC-3)$/
      );
      if (audioInputCodecEvent) {
        global._esplusActiveAudioInputCodec = audioInputCodecEvent[1];
        if (global._esplusActiveAudioCodec &&
            typeof global.updatePerformanceStatsAudioInputLabel === 'function') {
          global.updatePerformanceStatsAudioInputLabel(
            global._esplusActiveAudioInputCodec,
            global._esplusActiveAudioCodec
          );
        }
      }
      var audioCodecEvent = message.event && String(message.event).match(
        /^wmpAudioCodec: (PENDING|OPUS|AC-3|E-AC-3|PCM)(?:\|([01]))?$/
      );
      if (audioCodecEvent) {
        var activeCodec = audioCodecEvent[1];
        global._esplusActiveAudioCodec = activeCodec === 'PENDING' ? null : activeCodec;
        if (global._esplusActiveAudioCodec &&
            typeof global.updatePerformanceStatsPillsFromNegotiatedAudio === 'function') {
          global.updatePerformanceStatsPillsFromNegotiatedAudio(global._negotiatedAudioInfo || '');
        }
        var nativeAudioQuality = message.audioQuality != null
          ? Number(message.audioQuality)
          : (audioCodecEvent[2] != null ? Number(audioCodecEvent[2]) : null);
        global._esplusAudioQuality = nativeAudioQuality === 0 || nativeAudioQuality === 1
          ? nativeAudioQuality : null;
        if (global._esplusActiveAudioCodec &&
            typeof global.isBitrateOptimizationEnabled === 'function' &&
            global.isBitrateOptimizationEnabled() &&
            typeof global.updateOptimizedBitrateAfterNegotiation === 'function') {
          var audioPreferences = global.configSummarySnapshot && global.configSummarySnapshot.preferences;
          var audioConfig = audioPreferences && audioPreferences.audioConfig;
          var negotiatedChannels = audioConfig === '71Surround' ? 8 :
            (audioConfig === '51Surround' ? 6 : 2);
          var normalizedCodec = global._esplusActiveAudioCodec === 'AC-3' ? 'AC3' :
            (global._esplusActiveAudioCodec === 'E-AC-3' ? 'EAC3' : 'OPUS');
          // Accept an explicit quality value if a future native transport version
          // publishes it. Missing quality uses the estimator's conservative high-quality fallback.
          var negotiatedQuality = message.audioQuality != null
            ? message.audioQuality
            : audioCodecEvent[2];
          global.updateOptimizedBitrateAfterNegotiation(normalizedCodec, negotiatedChannels, negotiatedQuality);
        }
        if (typeof global.refreshPerformanceStatsEngineStatus === 'function') {
          global.refreshPerformanceStatsEngineStatus();
        }
        return;
      }
      if (message.detail) global.pendingStreamApiMessage = String(message.detail);
      if (typeof global.handleMessage === 'function' && message.event) {
        global.handleMessage(String(message.event));
      }
      if (message.event === 'Connection Established') {
        syncNativeGamepads();
      }
      return;
    }
    if (message.type !== 'response') return;

    var id = String(message.id || '');
    var pendingRequest = pending[id];
    if (!pendingRequest) {
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('ignored response without a pending request', {
        id: id,
        status: message.status || null
      });
      return;
    }

    delete pending[id];
    if (pendingRequest.timeoutId !== null && pendingRequest.timeoutId !== undefined) {
      global.clearTimeout(pendingRequest.timeoutId);
    }

    var response = {
      id: id,
      status: String(message.status || 'error'),
      payload: {}
    };

    var rawResponsePayload = String(message.payload || '{}');
    try {
      response.payload = JSON.parse(rawResponsePayload);
    } catch (error) {
      if (pendingRequest.complete) pendingRequest.complete();
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native response contained invalid JSON', {
        id: id,
        command: pendingRequest.command,
        error: errorDetails(error),
        rawPayloadLength: rawResponsePayload.length
      });
      var invalidPayloadError = makeError('native service returned invalid JSON');
      // Keep the exact wire payload: malformed responses are still diagnostics.
      invalidPayloadError.nativeRawPayload = rawResponsePayload;
      invalidPayloadError.cause = error;
      pendingRequest.reject(invalidPayloadError);
      return;
    }

    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native response received', {
      id: id,
      command: pendingRequest.command,
      status: response.status,
      elapsedMs: Date.now() - pendingRequest.startedAt,
      payload: response.payload
    });

    if (pendingRequest.complete) pendingRequest.complete();
    if (pendingRequest.timedOut) return;
    if (response.status === 'ok') {
      pendingRequest.resolve(response);
    } else {
      // The service payload is authoritative. Do not stringify/coerce its code
      // or fold fields into a replacement message; retain the complete payload.
      var errorMessage = typeof response.payload.message === 'string'
        ? response.payload.message
        : (typeof response.payload.detail === 'string'
          ? response.payload.detail
          : (typeof response.payload.error === 'string'
            ? response.payload.error : 'native command failed'));
      // Preserve the rejected argument in the human-readable diagnostic too;
      // the complete native payload remains attached below for structured use.
      if (typeof response.payload.field === 'string' && response.payload.field &&
          errorMessage.indexOf(response.payload.field) === -1) {
        errorMessage += ': ' + response.payload.field;
      }
      var error = makeError(errorMessage);
      if (typeof response.payload.code === 'number' && isFinite(response.payload.code)) {
        error.code = response.payload.code;
      } else if (typeof response.payload.code === 'string') {
        error.symbolicCode = response.payload.code;
      }
      error.nativePayload = response.payload;
      pendingRequest.reject(error);
    }
  }

  function connect(forceFreshStart, lifecycleMode) {
    if (lifecycleMode === 'application-scoped' || lifecycleMode === 'session-scoped')
      supervisorLifecycleMode = lifecycleMode;
    if (global.MoonlightPlatformProbe &&
        typeof global.MoonlightPlatformProbe.getEngineVariant === 'function') {
      supervisorEngineVariant = global.MoonlightPlatformProbe.getEngineVariant();
    }
    if (connectPromise) {
      // Concurrent callers share an in-progress launch. Once a connection is
      // established, a new start_session explicitly requests a fresh process.
      if (!forceFreshStart || !connectionReady) {
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('reusing in-progress ESPlusPlayer service connection', {
          serviceAppId: SERVICE_APP_ID
        });
        return connectPromise;
      }
      close(true);
    } else {
      // Drop all references/listeners from the previous transport before
      // touching the service process. This also rejects stale pending calls.
      close(true);
    }

    var connectStartedAt = Date.now();
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('preparing a clean ESPlusPlayer native service start', {
      serviceAppId: SERVICE_APP_ID,
      controlPort: CONTROL_PORT,
      replyPort: REPLY_PORT,
      tizenAvailable: !!global.tizen,
      messagePortApiAvailable: !!(global.tizen && global.tizen.messageport),
      applicationLaunchApiAvailable: !!(global.tizen && global.tizen.application &&
        typeof global.tizen.application.launch === 'function')
    });

    connectPromise = stopExistingSupervisor().then(stopExistingService).then(function() {
      return new Promise(function(resolve, reject) {
        try {
          registerServiceStatusListener();
          if (!global.tizen ||
              !tizen.messageport ||
              !tizen.application ||
              typeof tizen.application.launch !== 'function') {
            throw makeError('required Tizen APIs are unavailable');
          }

          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('requesting fresh trusted local reply MessagePort', {replyPort: REPLY_PORT});
          localPort = tizen.messageport.requestTrustedLocalMessagePort(REPLY_PORT);
          if (!localPort) throw makeError('trusted local reply MessagePort is unavailable');
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('trusted local reply MessagePort acquired', {
            replyPort: REPLY_PORT,
            portAvailable: true
          });
          listenerId = localPort.addMessagePortListener(handleMessage);
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('fresh local MessagePort listener registered', {listenerId: listenerId});

          launchSupervisorAndWait(supervisorLifecycleMode, supervisorEngineVariant).then(function() {
            if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('launching fresh ESPlusPlayer ServiceApp', {
              serviceAppId: SERVICE_APP_ID,
              supervisorAppId: SUPERVISOR_APP_ID
            });
            tizen.application.launch(SERVICE_APP_ID, function() {
            if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('ESPlusPlayer ServiceApp launch callback succeeded', {
              serviceAppId: SERVICE_APP_ID,
              elapsedMs: Date.now() - connectStartedAt
            });
            var remotePortAttempt = 0;
            var maxRemotePortAttempts = 30;
            var remotePortRetryDelayMs = 100;

            function openRemoteControlPort(lastError) {
              remotePortAttempt++;
              try {
                if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('requesting trusted remote control MessagePort', {
                  serviceAppId: SERVICE_APP_ID,
                  controlPort: CONTROL_PORT,
                  attempt: remotePortAttempt,
                  maxAttempts: maxRemotePortAttempts
                });
                var candidatePort = tizen.messageport.requestTrustedRemoteMessagePort(
                  SERVICE_APP_ID, CONTROL_PORT
                );
                if (!candidatePort) {
                  var unavailableError = new Error('trusted remote control port is not available yet');
                  unavailableError.portNotReady = true;
                  throw unavailableError;
                }
                if (candidatePort.isTrusted !== true) {
                  throw makeError('native control port is not trusted');
                }

                remotePort = candidatePort;
                connectionReady = true;
                if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('fresh remote control MessagePort acquired', {
                  serviceAppId: SERVICE_APP_ID,
                  controlPort: CONTROL_PORT,
                  portAvailable: true,
                  trusted: true,
                  attempts: remotePortAttempt,
                  elapsedMs: Date.now() - connectStartedAt
                });
                resolve({
                  serviceAppId: SERVICE_APP_ID,
                  controlPort: CONTROL_PORT,
                  trusted: true
                });
              } catch (error) {
                var errorMessage = error && error.message ? error.message : String(error);
                var portNotReady = !!(error && error.portNotReady) ||
                  !!(error && error.name === 'NotFoundError') ||
                  /port.{0,80}not found|not found.{0,80}port/i.test(errorMessage);

                if (portNotReady && remotePortAttempt < maxRemotePortAttempts) {
                  if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('fresh trusted remote control MessagePort is not registered yet; retrying', {
                    serviceAppId: SERVICE_APP_ID,
                    controlPort: CONTROL_PORT,
                    attempt: remotePortAttempt,
                    maxAttempts: maxRemotePortAttempts,
                    retryInMs: remotePortRetryDelayMs,
                    elapsedMs: Date.now() - connectStartedAt,
                    error: errorDetails(error)
                  });
                  global.setTimeout(function() {
                    openRemoteControlPort(error);
                  }, remotePortRetryDelayMs);
                  return;
                }

                if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('could not open fresh trusted remote control MessagePort', {
                  serviceAppId: SERVICE_APP_ID,
                  controlPort: CONTROL_PORT,
                  attempts: remotePortAttempt,
                  elapsedMs: Date.now() - connectStartedAt,
                  previousError: lastError ? errorDetails(lastError) : null,
                  error: errorDetails(error)
                });
                close();
                reject(makeError('native control port is unavailable: ' + errorMessage));
              }
            }

            openRemoteControlPort(null);
          }, function(error) {
            if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('ESPlusPlayer ServiceApp launch failed', {
              serviceAppId: SERVICE_APP_ID,
              elapsedMs: Date.now() - connectStartedAt,
              error: errorDetails(error)
            });
            close();
            reject(makeError('could not launch native service: ' +
              (error && error.message ? error.message : String(error))));
            });
          }).catch(function(error) {
            close();
            reject(error);
          });
        } catch (error) {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('ESPlusPlayer clean service startup failed synchronously', {
            serviceAppId: SERVICE_APP_ID,
            elapsedMs: Date.now() - connectStartedAt,
            error: errorDetails(error)
          });
          close();
          reject(error && error.message && error.message.indexOf('ESPlusPlayer transport:') === 0
            ? error
            : makeError(error.message || String(error)));
        }
      });
    }).catch(function(error) {
      close();
      // If launch succeeded but the reply port never appeared, do not leave
      // the half-started ServiceApplication behind for the next attempt.
      return stopExistingSupervisor().catch(function(cleanupError) {
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native supervisor cleanup after startup failure was unsuccessful', {
          serviceAppId: SUPERVISOR_APP_ID,
          error: errorDetails(cleanupError)
        });
      }).then(function() {
        return stopExistingService().catch(function(cleanupError) {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native service cleanup after startup failure was unsuccessful', {
            serviceAppId: SERVICE_APP_ID,
            error: errorDetails(cleanupError)
          });
        });
      }).then(function() {
        connectPromise = null;
        throw error;
      });
    });

    return connectPromise;
  }

  function sendConnectedRequest(command, serializedPayload, payload, timeoutMs) {
    var completeNativeOperation;
    var nativeCompletion = new Promise(function(resolve) { completeNativeOperation = resolve; });
    var requestPromise = new Promise(function(resolve, reject) {
      var id = String(++nextRequestId);
      var timeoutId = timeoutMs > 0 ? global.setTimeout(function() {
        var entry = pending[id];
        if (!entry || entry.timedOut) return;
        entry.timedOut = true;
        entry.reject(makeError(command + ' response timed out'));
        if (command === 'open_url') {
          // Bypass the queue to interrupt the operation that currently owns it.
          request('cancel_request').catch(function(error) {
            if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE)
              debugLog('native HTTP cancellation after timeout failed', errorDetails(error));
          });
        } else {
          delete pending[id];
          if (entry.complete) entry.complete();
        }
      }, timeoutMs) : null;
      pending[id] = {
        resolve: resolve, reject: reject, command: command,
        startedAt: Date.now(), timeoutId: timeoutId,
        timedOut: false, complete: completeNativeOperation, responseChunks: null
      };

      try {
        var items = [
          {key: 'protocol', value: PROTOCOL},
          {key: 'id', value: id},
          {key: 'command', value: command},
          {key: 'payload', value: serializedPayload}
        ];
        if (payload && typeof payload === 'object' && !Array.isArray(payload)) {
          Object.keys(payload).forEach(function(key) {
            if (!/^[A-Za-z][A-Za-z0-9]*$/.test(key)) return;
            var value = payload[key];
            if (value === undefined || value === null) return;
            items.push({key: 'arg_' + key, value: String(value)});
          });
        }
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('sending native command over fresh MessagePort', {
          id: id,
          command: command,
          itemCount: items.length
        });
        remotePort.sendMessage(items, localPort);
      } catch (error) {
        delete pending[id];
        if (timeoutId !== null) global.clearTimeout(timeoutId);
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native command send failed', {
          id: id,
          command: command,
          error: errorDetails(error)
        });
        reject(makeError('could not send command: ' + error.message));
        completeNativeOperation();
      }
    });
    requestPromise.nativeCompletion = nativeCompletion;
    return requestPromise;
  }

  function validatePreflightStatus(response) {
    var status = response && response.payload ? response.payload : {};
    if (status.service !== 'ready')
      throw makeError('native service is not ready');
    if (status.libraryLoaded !== true || status.engine !== 'libmlengine')
      throw makeError('native engine library is unavailable' +
        (status.loadError ? ': ' + status.loadError : ''));
    if (status.esplus !== 'symbols_detected')
      throw makeError('ESPlus Player API is unavailable (state: ' +
        String(status.esplus || 'unknown') + ')');
    if (status.playbackClockAvailable !== true)
      throw makeError('ESPlus Player playback-clock API is unavailable; video output cannot be confirmed safely');
    if (status.sessionState !== 'idle' || status.running !== false ||
        status.workerActive !== false)
      throw makeError('native service is not idle; a previous session or worker is still active');
    if (!supervisorRemotePort || supervisorRemotePort.isTrusted !== true)
      throw makeError('trusted WMP supervisor control channel is unavailable');
    return getRunningServiceContexts(SUPERVISOR_APP_ID).then(function(contexts) {
      if (!contexts.length)
        throw makeError('WMP supervisor process is not running');
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('WMP preflight completed successfully', {
        libraryLoaded: status.libraryLoaded,
        esplus: status.esplus,
        sessionState: status.sessionState,
        workerActive: status.workerActive,
        supervisorRunning: true
      });
      return status;
    });
  }

  function waitForServiceReady(attempt) {
    return sendConnectedRequest('ping', '{}', {}, SERVICE_LIFECYCLE_CALLBACK_TIMEOUT_MS).then(function(response) {
      var state = response && response.payload ? response.payload.service : null;
      if (state === 'ready') return true;
      if (state !== 'initializing') {
        throw makeError('native service returned an invalid readiness state');
      }
      if (attempt >= 100) {
        throw makeError('native service did not finish initialization');
      }
      return delay(100).then(function() {
        return waitForServiceReady(attempt + 1);
      });
    });
  }

  function stopStartupDiagnosticPolling(reason) {
    if (!startupDiagnosticPollingActive && startupDiagnosticPollTimer === null)
      return;
    if (startupDiagnosticPollTimer !== null) {
      global.clearTimeout(startupDiagnosticPollTimer);
      startupDiagnosticPollTimer = null;
    }
    startupDiagnosticPollingActive = false;
    var elapsedMs = startupDiagnosticPollStartedAt
      ? Date.now() - startupDiagnosticPollStartedAt : 0;
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('passive startup log polling stopped', {
      reason: reason || 'unspecified',
      polls: startupDiagnosticPollCount,
      elapsedMs: elapsedMs
    });
  }

  function requestFinalStartupDiagnosticSnapshot(reason) {
    if (DEBUG_MODE !== true || startupDiagnosticFinalSnapshotRequested)
      return;
    startupDiagnosticFinalSnapshotRequested = true;
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('draining final incremental native diagnostics', {reason: reason});

    // get_logs replays the complete retained ring buffer. Native log events
    // have already streamed most of those entries through wmpNativeLog, so a
    // full snapshot duplicates old lines and places them at the snapshot time.
    // Drain only entries not yet consumed by the incremental get_new_logs API.
    var pendingPoll = startupDiagnosticPollInFlight || Promise.resolve();
    pendingPoll.then(function() {
      return sendConnectedRequest('get_new_logs', '{}', {}, 5000);
    }).then(function(response) {
      var payload = response && response.payload ? response.payload : {};
      if (global.console && typeof global.console.info === 'function') {
        global.console.info('[esplusplayer] final incremental native diagnostic drain: ' +
          Number(payload.sent || 0) + ' native lines, sequence=' +
          Number(payload.sequence || 0) + ', buffered=' +
          Number(payload.buffered || 0) + ', dropped=' +
          Number(payload.dropped || 0) + ', independent markers=' +
          Number(payload.markerSent || 0) + ', marker sequence=' +
          Number(payload.markerSequence || 0) + ', marker buffered=' +
          Number(payload.markerBuffered || 0) + ', marker dropped=' +
          Number(payload.markerDropped || 0) + ', Gate busy=' +
          (payload.gateBusy === true));
      }
    }).catch(function(error) {
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('could not drain final incremental native diagnostics', errorDetails(error));
    });
  }

  function pollStartupDiagnosticLogs() {
    if (DEBUG_MODE !== true || !startupDiagnosticPollingActive)
      return;
    startupDiagnosticPollTimer = global.setTimeout(function() {
      startupDiagnosticPollTimer = null;
      if (!startupDiagnosticPollingActive) return;
      startupDiagnosticPollCount++;
      var pollRequest = sendConnectedRequest('get_new_logs', '{}', {}, 5000).then(function(response) {
        var payload = response && response.payload ? response.payload : {};
        if (startupDiagnosticPollCount === 1 || startupDiagnosticPollCount % 10 === 0) {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('passive startup log poll completed', {
            poll: startupDiagnosticPollCount,
            sent: Number(payload.sent || 0),
            sequence: Number(payload.sequence || 0),
            buffered: Number(payload.buffered || 0),
            dropped: Number(payload.dropped || 0),
            gateBusy: payload.gateBusy === true,
            markerSent: Number(payload.markerSent || 0),
            markerSequence: Number(payload.markerSequence || 0),
            markerBuffered: Number(payload.markerBuffered || 0),
            markerDropped: Number(payload.markerDropped || 0),
            elapsedMs: Date.now() - startupDiagnosticPollStartedAt
          });
        }
        startupDiagnosticPollDelayMs = 1000;
      }).catch(function(error) {
        var details = errorDetails(error);
        startupDiagnosticPollDelayMs = 2000;
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('startup diagnostic log poll failed; will retry', {
          poll: startupDiagnosticPollCount,
          errorName: details.name,
          errorMessage: details.message,
          errorCode: details.code,
          errorDomain: details.domain
        });
      });
      var trackedPollRequest = pollRequest.then(function() {
        if (startupDiagnosticPollInFlight === trackedPollRequest) {
          startupDiagnosticPollInFlight = null;
        }
        pollStartupDiagnosticLogs();
      });
      startupDiagnosticPollInFlight = trackedPollRequest;
    }, startupDiagnosticPollDelayMs);
  }

  function startStartupDiagnosticPolling() {
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) stopStartupDiagnosticPolling('restarted');
    if (DEBUG_MODE !== true || startupDiagnosticTerminalEventSeen) return;
    startupDiagnosticPollCount = 0;
    startupDiagnosticPollDelayMs = 1000;
    startupDiagnosticPollStartedAt = Date.now();
    startupDiagnosticPollingActive = true;
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('passive startup log polling started; continues until video is ready or the session terminates', {});
    pollStartupDiagnosticLogs();
  }

  function getCommandAuthorization(command) {
    if (command === 'pair' || command === 'stun' ||
        command === 'wake_on_lan' || command === 'probe_host') return 'persistent';
    if (command === 'make_cert' || command === 'http_init' || command === 'open_url')
      return 'persistent-or-session';
    if (command === 'start_session' || command === 'stop_session' ||
        command === 'toggle_stats' || command === 'get_surround_upmix_status' ||
        command === 'set_surround_upmix_enabled') return 'session';
    if (command === 'release_session' || command === 'cancel_request' ||
        command === 'cancel_network_test') return 'cleanup';
    if (command === 'network_test') return 'persistent-or-session';
    if (command === 'ping' || command === 'get_status' ||
        command === 'get_new_logs' || command === 'probe_esplus') return 'diagnostic';
    if (command === 'set_app_lifetime') return 'application-startup';
    if (command === 'shutdown_app') return 'application-shutdown';
    return null;
  }

  function authorizeCommand(command) {
    var authorization = getCommandAuthorization(command);
    if (!authorization) throw makeError('command is not exposed by the authorized transport contract: ' + command);
    var connected = connectionReady && !!remotePort && !!localPort;
    if (!connected) throw makeError(command + ' rejected: WMP is not already connected; implicit service startup is disabled');
    if (authorization === 'persistent' && !applicationLifetimeActive && !applicationBackendStarting)
      throw makeError(command + ' rejected: persistent-backend operations require an explicitly started application-lifetime WMP backend');
    if (authorization === 'persistent-or-session' && !applicationLifetimeActive &&
        !applicationBackendStarting && !sessionLifecycleActive)
      throw makeError(command + ' rejected: HTTP is available only through the persistent backend or an authorized WMP session');
    if (authorization === 'session' && !sessionLifecycleActive)
      throw makeError(command + ' rejected: no authorized WMP session lifecycle is active');
    if (authorization === 'diagnostic' && !applicationLifetimeActive && !applicationBackendStarting &&
        !sessionLifecycleActive && !applicationShutdownInProgress)
      throw makeError(command + ' rejected: no authorized WMP lifecycle is active');
    if (authorization === 'application-startup' && !applicationBackendStarting)
      throw makeError(command + ' rejected: application backend startup was not explicitly requested');
    if (authorization === 'application-shutdown' && (!applicationShutdownInProgress || !applicationLifetimeActive))
      throw makeError(command + ' rejected: application backend shutdown was not explicitly requested');
    if (command === 'release_session' && !sessionAcceptedForRelease)
      throw makeError(command + ' rejected: there is no accepted WMP session to release');
    if (command === 'cancel_request' && !applicationLifetimeActive && !sessionLifecycleActive)
      throw makeError(command + ' rejected: cancellation requires an authorized WMP lifecycle');
  }

  // Check command authorization before any queued preparation can mutate
  // HTTP identity state or report a secondary initialization error. request()
  // repeats the check immediately before dispatch to cover lifecycle changes
  // while an operation waits in the queue.
  // One WMP error boundary for both authorization/pre-dispatch failures and
  // responses returned by the native service. It adds classification metadata
  // but never changes the original numeric code, message or diagnostic payload.
  function normalizeWmpCommandError(error, command) {
    var fallbackCategory = command === 'open_url' || command === 'pair'
      ? 'HTTP_REQUEST_FAILED'
      : (command === 'make_cert' || command === 'http_init'
        ? 'CERTIFICATE_INITIALIZATION_FAILED' : 'BACKEND_UNAVAILABLE');
    var backendErrors = global.MoonlightBackendErrors;
    return backendErrors && typeof backendErrors.normalize === 'function'
      ? backendErrors.normalize(error, fallbackCategory, 'WMP', command)
      : error;
  }

  function rejectUnauthorizedCommand(command) {
    try {
      authorizeCommand(command);
      return null;
    } catch (error) {
      return Promise.reject(normalizeWmpCommandError(error, command));
    }
  }

  function request(command, payload) {
    if (typeof command !== 'string' || !command) {
      return Promise.reject(makeError('command must be a non-empty string'));
    }
    try {
      authorizeCommand(command);
    } catch (authorizationError) {
      return Promise.reject(normalizeWmpCommandError(authorizationError, command));
    }

    var engineCommands = command === 'start_session' ||
      command === 'make_cert' || command === 'http_init' ||
      command === 'open_url' || command === 'network_test' ||
      command === 'cancel_network_test' || command === 'pair' ||
      command === 'cancel_request' || command === 'probe_esplus' ||
      command === 'stun' || command === 'wake_on_lan' || command === 'probe_host' ||
      command === 'get_surround_upmix_status' ||
      command === 'set_surround_upmix_enabled';
    var requestPayload = payload && typeof payload === 'object' ? Object.assign({}, payload) : {};
    if (engineCommands) {
      try {
        if (!global.MoonlightPlatformProbe ||
            typeof global.MoonlightPlatformProbe.getEngineVariant !== 'function') {
          throw new Error('The Tizen native engine platform probe is unavailable.');
        }
        requestPayload.engineVariant = global.MoonlightPlatformProbe.getEngineVariant();
      } catch (platformProbeError) {
        return Promise.reject(normalizeWmpCommandError(platformProbeError, command));
      }
    }

    var serializedPayload;
    try {
      // http_init carries PEM credentials in dedicated arg_* MessagePort
      // fields. Keep the generic payload envelope small while retaining the
      // selected engine backend needed by the lazy native loader.
      serializedPayload = command === 'http_init'
        ? JSON.stringify({engineVariant: requestPayload.engineVariant})
        : JSON.stringify(requestPayload);
    } catch (error) {
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('request payload serialization failed', {
        command: command,
        error: errorDetails(error)
      });
      var serializationError = makeError('payload is not JSON serializable');
      serializationError.cause = error;
      serializationError.originalError = error;
      return Promise.reject(normalizeWmpCommandError(serializationError, command));
    }

    if (serializedPayload.length > 2048) {
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('request rejected because payload is too large', {
        command: command,
        payloadLength: serializedPayload.length,
        maximumLength: 2048
      });
      return Promise.reject(normalizeWmpCommandError(
        makeError('control payload exceeds 2048 characters'), command));
    }

    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native command queued', {
      command: command,
      payloadLength: serializedPayload.length,
      parameters: summarizePayload(command, requestPayload)
    });

    // Network-backed native operations need bounded reply waits. Existing
    // commands retain their previous timeout behavior.
    var commandTimeoutMs = command === 'open_url' ? Number(requestPayload.timeoutMs) :
      (command === 'network_test' ? Math.min(600000, Math.max(120000, Number(requestPayload.durationMs) + 300000)) :
      (command === 'pair' || command === 'release_session' ? 60000 :
      (command === 'make_cert' || command === 'http_init' ||
       command === 'cancel_request' || command === 'cancel_network_test' ? 10000 : undefined)));

    var completeCommand;
    var nativeRequestDispatched = false;
    var nativeCompletion = new Promise(function(resolve) { completeCommand = resolve; });
    var commandPromise = Promise.resolve().then(function() {
      if (command === 'start_session') {
        startSessionPending = true;
        startSessionAccepted = false;
        sessionAcceptedForRelease = false;
        serviceExitObservedDuringStart = supervisorTerminationObserved;
      }
      // The service publishes its control port before loading the selected
      // backend. The command carries the platform probe result; the host loads
      // that exact image before executing the native operation.
      if (command === 'start_session' && serviceExitObservedDuringStart) {
        throw makeError('native service process terminated during startup: ' +
          (supervisorTerminationDetail || 'supervisor notification received'));
      }
      return engineCommands ? waitForServiceReady(0) : true;
    }).then(function() {
      if (command === 'start_session' && supervisorTerminationObserved) {
        throw makeError('native service process terminated during startup: ' +
          (supervisorTerminationDetail || 'supervisor notification received'));
      }
      nativeRequestDispatched = true;
      var sentRequest = sendConnectedRequest(command, serializedPayload, requestPayload, commandTimeoutMs);
      sentRequest.nativeCompletion.then(completeCommand, completeCommand);
      return sentRequest;
    }).then(function(response) {
      if (command === 'start_session' && response.status === 'ok' &&
          response.payload && response.payload.accepted === true) {
        startSessionPending = false;
        startSessionAccepted = true;
        sessionAcceptedForRelease = true;
        if (serviceExitObservedDuringStart) {
          reportUnexpectedServiceExit();
        } else {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) startStartupDiagnosticPolling();
        }
      }
      return response;
    }).catch(function(error) {
      if (command === 'start_session') {
        startSessionPending = false;
        sessionAcceptedForRelease = false;
        if (serviceExitObservedDuringStart || supervisorTerminationObserved) {
          var originalStartError = error;
          var serviceExitError = makeError('native service exited unexpectedly while starting the stream: ' +
            (supervisorTerminationDetail || 'Tizen process termination notification received'));
          // Preserve the command's original error intact when adding the
          // higher-level process-termination diagnosis.
          serviceExitError.cause = originalStartError;
          serviceExitError.originalError = originalStartError;
          error = serviceExitError;
          serviceExitObservedDuringStart = false;
        }
        if (global.console && typeof global.console.error === 'function') {
          global.console.error('[esplusplayer] Native stream startup failed', {
            serviceAppId: SERVICE_APP_ID,
            error: errorDetails(error)
          });
        }
      }
      if (!nativeRequestDispatched) completeCommand();
      error = normalizeWmpCommandError(error, command);
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native command failed before receiving a response', {
        command: command,
        error: errorDetails(error)
      });
      if (command !== 'start_session') throw error;

      // A failed session start must not tear down the persistent Tizen 5.x
      // application backend. Only a stream-scoped WMP process is disposable.
      if (applicationLifetimeActive) {
        // Keep the persistent application backend and its trusted channel
        // intact; only this session attempt has failed.
        sessionLifecycleActive = false;
        throw error;
      }

      sessionLifecycleActive = false;
      // A failed readiness check or rejected start request must not leave the
      // just-launched service process behind as a partial startup.
      close();
      return stopExistingSupervisor().catch(function(cleanupError) {
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native supervisor cleanup after rejected stream startup was unsuccessful', {
          serviceAppId: SUPERVISOR_APP_ID,
          error: errorDetails(cleanupError)
        });
      }).then(function() {
        return stopExistingService().catch(function(cleanupError) {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native service cleanup after rejected stream startup was unsuccessful', {
            serviceAppId: SERVICE_APP_ID,
            error: errorDetails(cleanupError)
          });
        });
      }).then(function() {
        throw error;
      });
    });
    Object.defineProperty(commandPromise, 'nativeCompletion', {
      get: function() { return nativeCompletion; }
    });
    return commandPromise;
  }

  // Input is high-frequency and does not need a response. Keep it on the
  // trusted control port without creating one pending request per sample.
  function sendInputNow(command, payload) {
    if (!remotePort || !localPort) return false;
    var items = [
      {key: 'protocol', value: PROTOCOL},
      {key: 'id', value: ''},
      {key: 'command', value: command},
      {key: 'payload', value: '{}'}
    ];
    Object.keys(payload).forEach(function(key) {
      if (/^[A-Za-z][A-Za-z0-9]*$/.test(key) &&
          payload[key] !== undefined && payload[key] !== null) {
        items.push({key: 'arg_' + key, value: String(payload[key])});
      }
    });
    remotePort.sendMessage(items, localPort);
    return true;
  }

  function sendInput(command, payload) {
    if (!command || !payload || typeof payload !== 'object') return Promise.resolve(false);

    // Input forwarding is permitted only after the native service has accepted
    // the current stream. It never calls connect() or starts a process.
    // If the session or trusted port is unavailable, input simply fails.
    if (!remotePort || !localPort || !startSessionAccepted) return Promise.resolve(false);

    try {
      return sendInputNow(command, payload);
    } catch (error) {
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('native input forwarding failed', {
        command: command,
        error: errorDetails(error)
      });
      return false;
    }
  }

  function sendKey(keyCode, keyAction, modifiers) {
    return sendInput('input_key', {
      keyCode: keyCode,
      keyAction: keyAction,
      modifiers: modifiers || 0
    });
  }

  function sendMouseMove(deltaX, deltaY) {
    if (!deltaX && !deltaY) return Promise.resolve(false);
    return sendInput('mouse_move', {deltaX: deltaX, deltaY: deltaY});
  }

  function sendMouseButton(button, pressed) {
    return sendInput('mouse_button', {button: button, pressed: pressed ? 1 : 0});
  }

  function sendMouseScroll(amount) {
    if (!amount) return Promise.resolve(false);
    return sendInput('mouse_scroll', {amount: amount});
  }

  function sendGamepadArrival(index, activeMask, type, supportedButtons, capabilities) {
    return sendInput('gamepad_arrival', {
      index: index, activeMask: activeMask, type: type,
      supportedButtons: supportedButtons, capabilities: capabilities || 0
    });
  }

  function sendGamepadState(index, activeMask, buttons, leftTrigger, rightTrigger,
                            lsX, lsY, rsX, rsY) {
    return sendInput('gamepad_state', {
      index: index, activeMask: activeMask, buttons: buttons,
      leftTrigger: leftTrigger, rightTrigger: rightTrigger,
      lsX: lsX, lsY: lsY, rsX: rsX, rsY: rsY
    });
  }

  function close(forceFull) {
    if (forceFull) invalidateNativeHttpInitialization('transport closed with full process teardown');
    var preserveApplicationSupervisor = !forceFull &&
      supervisorLifecycleMode === 'application-scoped';
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) stopStartupDiagnosticPolling('transport_closed');
    if (!preserveApplicationSupervisor && appStatusListenerId !== null && global.tizen && tizen.application &&
        typeof tizen.application.removeAppStatusChangeListener === 'function') {
      try {
        tizen.application.removeAppStatusChangeListener(appStatusListenerId);
      } catch (error) {
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('failed to remove Tizen native service status listener', {
          listenerId: appStatusListenerId,
          error: errorDetails(error)
        });
      }
    }
    if (!preserveApplicationSupervisor) appStatusListenerId = null;
    serviceStatusWasActive = false;
    startSessionPending = false;
    startSessionAccepted = false;
    sessionAcceptedForRelease = false;
    serviceExitObservedDuringStart = false;
    Object.keys(gamepadSendTimers).forEach(function(index) {
      global.clearTimeout(gamepadSendTimers[index]);
      delete gamepadSendTimers[index];
    });
    pendingGamepadStates = Object.create(null);
    lastSentGamepadAxes = Object.create(null);
    lastSentGamepadTriggers = Object.create(null);
    lastSentGamepadFlags = Object.create(null);
    nativeGamepadMask = 0;
    var pendingCount = Object.keys(pending).length;
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('closing ESPlusPlayer transport', {
      localPortAvailable: !!localPort,
      remotePortAvailable: !!remotePort,
      listenerRegistered: listenerId !== null,
      pendingRequests: pendingCount
    });
    if (!preserveApplicationSupervisor && localPort && listenerId !== null) {
      try {
        localPort.removeMessagePortListener(listenerId);
      } catch (error) {
        if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('failed to remove local MessagePort listener', {
          listenerId: listenerId,
          error: errorDetails(error)
        });
      }
    }
    if (!preserveApplicationSupervisor) {
      localPort = null;
      supervisorRemotePort = null;
      listenerId = null;
      persistentBackendRecovering = false;
      persistentBackendReconnectPromise = null;
    }
    remotePort = null;
    connectionReady = false;
    connectPromise = null;

    Object.keys(pending).forEach(function(id) {
      if (pending[id].timeoutId !== null && pending[id].timeoutId !== undefined) {
        global.clearTimeout(pending[id].timeoutId);
      }
      pending[id].reject(makeError('reply channel closed'));
      if (pending[id].complete) pending[id].complete();
      delete pending[id];
    });
  }

  var nativeGamepadMask = 0;
  var fallbackStatsSessionId = 0;
  // The browser gamepad API is polled every 5 ms. Forwarding every tiny axis
  // fluctuation through Tizen MessagePort can build a queue in the ServiceApp.
  // Keep button transitions immediate, but coalesce analog state to 60 Hz.
  var GAMEPAD_SEND_INTERVAL_MS = 16;
  var pendingGamepadStates = Object.create(null);
  var gamepadSendTimers = Object.create(null);
  var lastSentGamepadAxes = Object.create(null);
  var lastSentGamepadTriggers = Object.create(null);
  var lastSentGamepadFlags = Object.create(null);
  var streamMenuInputBlocked = false;
  var gamepadNeutralRequired = Object.create(null);
  var mouseEmulationEnabled = false;
  var mouseEmulationStick = 'right';
  var selectHoldStreamMenuEnabled = false;
  var mouseEmulationActive = false;
  var mouseEmulationOwner = null;
  var mouseEmulationTimer = null;
  var mouseEmulationLastState = null;
  var selectHoldTimers = Object.create(null);
  var selectHoldTriggered = Object.create(null);
  var startHoldTimers = Object.create(null);
  var startHoldTriggered = Object.create(null);
  var startHoldSuppress = Object.create(null);
  var mouseButtonsState = {left: false, middle: false, right: false};


  function isNeutralGamepadState(flags, buttons, axes) {
    if (flags !== 0) return false;
    for (var i = 0; i < buttons.length; i++) {
      if (Number(buttons[i]) > 0.05) return false;
    }
    var dz=typeof global.getGamepadDeadzoneSettings==='function'?global.getGamepadDeadzoneSettings():{left:0,right:0};
    var lx=Number(axes[0])||0,ly=Number(axes[1])||0,rx=Number(axes[2])||0,ry=Number(axes[3])||0;
    if((Math.abs(lx)>0.15||Math.abs(ly)>0.15)&&Math.sqrt(lx*lx+ly*ly)>Math.max(0,Number(dz.left)||0)/100)return false;
    if((Math.abs(rx)>0.15||Math.abs(ry)>0.15)&&Math.sqrt(rx*rx+ry*ry)>Math.max(0,Number(dz.right)||0)/100)return false;
    for(var j=4;j<axes.length;j++)if(Math.abs(Number(axes[j]||0))>0.15)return false;
    return true;
  }

  function setStreamMenuInputBlocked(blocked) {
    var nextState = blocked === true;
    if (streamMenuInputBlocked === nextState) return;
    streamMenuInputBlocked = nextState;

    if (nextState) {
      for (var shortcutIndex = 0; shortcutIndex < 16; shortcutIndex++) clearGamepadShortcutTimers(shortcutIndex);
      if (mouseEmulationActive) setMouseEmulationActive(false);
      // Release every browser-forwarded input before the menu takes ownership.
      releasePressedKeys();
      lastMouseX = null;
      lastMouseY = null;
      wheelRemainder = 0;

      for (var index = 0; index < 16; index++) {
        if (!(nativeGamepadMask & (1 << index))) continue;
        gamepadNeutralRequired[index] = true;
        if (gamepadSendTimers[index] !== undefined) {
          global.clearTimeout(gamepadSendTimers[index]);
          delete gamepadSendTimers[index];
        }
        delete pendingGamepadStates[index];
        if (browserGamepadInputActive()) {
          sendGamepadState(index, nativeGamepadMask, 0, 0, 0, 0, 0, 0, 0);
        }
        lastSentGamepadFlags[index] = 0;
        lastSentGamepadAxes[index] = [0, 0, 0, 0];
        lastSentGamepadTriggers[index] = [0, 0];
      }
    } else {
      // Do not replay controls that were held while the menu was visible.
      // Each controller must first return to neutral before host input resumes.
      for (var gamepadIndex = 0; gamepadIndex < 16; gamepadIndex++) {
        if (nativeGamepadMask & (1 << gamepadIndex)) {
          gamepadNeutralRequired[gamepadIndex] = true;
        }
      }
    }
  }

  function transmitGamepadState(index, state) {
    sendGamepadState(index, nativeGamepadMask, state.flags,
      state.leftTrigger, state.rightTrigger,
      state.lsX, state.lsY, state.rsX, state.rsY);
    lastSentGamepadFlags[index] = state.flags;
    lastSentGamepadAxes[index] = [state.lsX, state.lsY, state.rsX, state.rsY];
    lastSentGamepadTriggers[index] = [state.leftTrigger, state.rightTrigger];
  }

  function queueGamepadState(index, state, immediate) {
    if (streamMenuInputBlocked || !browserGamepadInputActive()) return;
    var previousAxes = lastSentGamepadAxes[index];
    var previousTriggers = lastSentGamepadTriggers[index];
    var axesChanged = !previousAxes;
    var triggersChanged = !previousTriggers;
    if (previousAxes) {
      var axes = [state.lsX, state.lsY, state.rsX, state.rsY];
      for (var i = 0; i < axes.length; i++) {
        // Ignore sub-0.1% quantization noise from resting analog sticks.
        if (Math.abs(axes[i] - previousAxes[i]) >= 32) axesChanged = true;
      }
    }
    if (previousTriggers) {
      triggersChanged = Math.abs(state.leftTrigger - previousTriggers[0]) >= 2 ||
        Math.abs(state.rightTrigger - previousTriggers[1]) >= 2;
    }

    var buttonsChanged = lastSentGamepadFlags[index] !== state.flags;
    if (immediate || buttonsChanged) {
      if (gamepadSendTimers[index] !== undefined) {
        global.clearTimeout(gamepadSendTimers[index]);
        delete gamepadSendTimers[index];
      }
      delete pendingGamepadStates[index];
      transmitGamepadState(index, state);
      return;
    }

    if (!axesChanged && !triggersChanged) {
      // If the stick returns to its last transmitted position before the
      // coalescing timer fires, discard the stale intermediate sample.
      if (gamepadSendTimers[index] !== undefined) {
        global.clearTimeout(gamepadSendTimers[index]);
        delete gamepadSendTimers[index];
        delete pendingGamepadStates[index];
      }
      return;
    }
    pendingGamepadStates[index] = state;
    if (gamepadSendTimers[index] !== undefined) return;

    gamepadSendTimers[index] = global.setTimeout(function() {
      delete gamepadSendTimers[index];
      var latest = pendingGamepadStates[index];
      delete pendingGamepadStates[index];
      if (latest && !streamMenuInputBlocked && browserGamepadInputActive() && (nativeGamepadMask & (1 << index))) {
        transmitGamepadState(index, latest);
      }
    }, GAMEPAD_SEND_INTERVAL_MS);
  }

  function clearGamepadShortcutTimers(index) {
    if (selectHoldTimers[index] !== undefined) {
      global.clearTimeout(selectHoldTimers[index]);
      delete selectHoldTimers[index];
    }
    if (startHoldTimers[index] !== undefined) {
      global.clearTimeout(startHoldTimers[index]);
      delete startHoldTimers[index];
    }
    delete selectHoldTriggered[index];
    delete startHoldTriggered[index];
    delete startHoldSuppress[index];
  }

  function resetGamepadShortcutState() {
    for (var index = 0; index < 16; index++) clearGamepadShortcutTimers(index);
    if (mouseEmulationActive) setMouseEmulationActive(false);
  }

  function releaseMouseEmulationButtons() {
    if (mouseButtonsState.left) sendMouseButton(0, false);
    if (mouseButtonsState.middle) sendMouseButton(1, false);
    if (mouseButtonsState.right) sendMouseButton(2, false);
    mouseButtonsState = {left: false, middle: false, right: false};
  }

  function setMouseEmulationActive(active, owner) {
    if (active === mouseEmulationActive) return;
    if (active) {
      if (!mouseEmulationEnabled || streamMenuInputBlocked ||
          typeof global.isGamepadMouseEmulationReady !== 'function' ||
          !global.isGamepadMouseEmulationReady()) return false;
      mouseEmulationActive = true;
      mouseEmulationOwner = owner;
      if (browserGamepadInputActive() && owner !== null &&
          (nativeGamepadMask & (1 << owner))) {
        if (gamepadSendTimers[owner] !== undefined) {
          global.clearTimeout(gamepadSendTimers[owner]);
          delete gamepadSendTimers[owner];
        }
        delete pendingGamepadStates[owner];
        sendGamepadState(owner, nativeGamepadMask, 0, 0, 0, 0, 0, 0, 0);
        lastSentGamepadFlags[owner] = 0;
        lastSentGamepadAxes[owner] = [0, 0, 0, 0];
        lastSentGamepadTriggers[owner] = [0, 0];
      }
      scheduleMouseEmulationTick();
      if (global.handleMessage) global.handleMessage('mouseEmulationOn');
      return true;
    } else {
      mouseEmulationActive = false;
      mouseEmulationOwner = null;
      if (mouseEmulationTimer !== null) {
        global.clearTimeout(mouseEmulationTimer);
        mouseEmulationTimer = null;
      }
      mouseEmulationLastState = null;
      releaseMouseEmulationButtons();
      if (global.handleMessage) global.handleMessage('mouseEmulationOff');
      return true;
    }
  }

  function scheduleMouseEmulationTick() {
    if (!mouseEmulationActive || streamMenuInputBlocked || mouseEmulationTimer !== null) return;
    mouseEmulationTimer = global.setTimeout(function() {
      mouseEmulationTimer = null;
      if (!mouseEmulationActive || streamMenuInputBlocked) return;
      if (!nativeInputActive() ||
          typeof global.isGamepadMouseEmulationReady !== 'function' ||
          !global.isGamepadMouseEmulationReady()) {
        setMouseEmulationActive(false);
        return;
      }
      if (mouseEmulationLastState) updateMouseEmulation(mouseEmulationLastState);
      scheduleMouseEmulationTick();
    }, 16);
  }

  function updateMouseEmulation(state) {
    // The selected physical stick controls the pointer; the other stick controls scrolling.
    var pointerX = (mouseEmulationStick === 'left' ? state.lsX : state.rsX) / 32767;
    var pointerY = (mouseEmulationStick === 'left' ? state.lsY : state.rsY) / 32767;
    var pointerMagnitude = Math.min(1, Math.sqrt(pointerX * pointerX + pointerY * pointerY));
    var mouseSpeed = 10 * pointerMagnitude;
    var deltaX = Math.round(pointerX * mouseSpeed);
    var deltaY = Math.round(-pointerY * mouseSpeed);
    if (deltaX || deltaY) sendMouseMove(deltaX, deltaY);

    var scrollX = (mouseEmulationStick === 'left' ? state.rsX : state.lsX) / 32767;
    var scrollY = (mouseEmulationStick === 'left' ? state.rsY : state.lsY) / 32767;
    var scrollMagnitude = Math.min(1, Math.sqrt(scrollX * scrollX + scrollY * scrollY));
    var scroll = Math.round(-scrollY * scrollMagnitude);
    if (scroll) sendMouseScroll(scroll);

    var nextButtons = {
      left: !!(state.flags & (0x1000 | 0x0100)),
      middle: !!(state.flags & (0x4000 | 0x8000)),
      right: !!(state.flags & (0x2000 | 0x0200))
    };
    if (nextButtons.left !== mouseButtonsState.left) sendMouseButton(0, nextButtons.left);
    if (nextButtons.middle !== mouseButtonsState.middle) sendMouseButton(1, nextButtons.middle);
    if (nextButtons.right !== mouseButtonsState.right) sendMouseButton(2, nextButtons.right);
    mouseButtonsState = nextButtons;
  }

  function handleGamepadShortcuts(index, buttons, state) {
    var selectPressed = Number(buttons[8] || 0) > 0.5;
    var startPressed = Number(buttons[9] || 0) > 0.5;

    if (selectHoldStreamMenuEnabled) {
      if (selectPressed && selectHoldTimers[index] === undefined &&
          !selectHoldTriggered[index]) {
        selectHoldTimers[index] = global.setTimeout(function() {
          delete selectHoldTimers[index];
          selectHoldTriggered[index] = true;
          if (!streamMenuInputBlocked && typeof global.openStreamMenuFromGamepad === 'function') {
            global.openStreamMenuFromGamepad();
          }
        }, 1000);
      } else if (!selectPressed && selectHoldTimers[index] !== undefined) {
        global.clearTimeout(selectHoldTimers[index]);
        delete selectHoldTimers[index];
        if (!selectHoldTriggered[index] && browserGamepadInputActive()) {
          var pulseState = Object.assign({}, state, {flags: state.flags | 0x0020});
          queueGamepadState(index, pulseState, true);
          global.setTimeout(function() {
            if (!streamMenuInputBlocked && browserGamepadInputActive()) {
              queueGamepadState(index, state, true);
            }
          }, 50);
        }
      } else if (!selectPressed && selectHoldTriggered[index]) {
        delete selectHoldTriggered[index];
      }
      if (selectPressed) state.flags &= ~0x0020;
    }

    if (mouseEmulationEnabled) {
      if (startPressed && startHoldTimers[index] === undefined &&
          !startHoldTriggered[index]) {
        startHoldTimers[index] = global.setTimeout(function() {
          delete startHoldTimers[index];
          startHoldTriggered[index] = true;
          startHoldSuppress[index] = setMouseEmulationActive(!mouseEmulationActive, index);
        }, 1000);
      } else if (!startPressed && startHoldTimers[index] !== undefined) {
        global.clearTimeout(startHoldTimers[index]);
        delete startHoldTimers[index];
      } else if (!startPressed && startHoldTriggered[index]) {
        delete startHoldTriggered[index];
        delete startHoldSuppress[index];
      }
      if (startPressed && startHoldSuppress[index]) state.flags &= ~0x0010;
    }
  }

  function nativeInputActive() {
    var state = global.getStreamingEngineState && global.getStreamingEngineState();
    return !!state && state.active === 'ESPLUSPLAYER' && state.confirmed === true;
  }

  function browserKeyboardInputActive() {
    return nativeInputActive();
  }

  function browserMouseInputActive() {
    return nativeInputActive();
  }

  function browserGamepadInputActive() {
    return nativeInputActive();
  }

  function controllerType(id) {
    id = String(id || '').toLowerCase();
    if (id.indexOf('054c') !== -1 || /dualsense|dualshock|playstation|sony/.test(id)) return 2;
    if (id.indexOf('045e') !== -1 || id.indexOf('xbox') !== -1) return 1;
    if (id.indexOf('057e') !== -1 || /nintendo|joy-con/.test(id)) return 3;
    return 0;
  }

  function supportedButtons(count) {
    var flags = [0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200,
      0, 0, 0x0020, 0x0010, 0x0040, 0x0080, 0x0001, 0x0002,
      0x0004, 0x0008, 0x0400, 0x200000];
    var result = 0;
    for (var i = 0; i < count && i < flags.length; i++) result |= flags[i];
    return result;
  }

  function onGamepadConnected(event) {
    if (!nativeInputActive()) return;
    var detail = event.detail || {};
    var index = Number(detail.gamepadIndex);
    if (!Number.isInteger(index) || index < 0 || index > 15) return;
    nativeGamepadMask |= (1 << index);
    lastSentGamepadFlags[index] = undefined;
    lastSentGamepadAxes[index] = undefined;
    lastSentGamepadTriggers[index] = undefined;
    if (browserGamepadInputActive() && !streamMenuInputBlocked) {
      sendGamepadArrival(index, nativeGamepadMask, controllerType(detail.id),
        supportedButtons(Number(detail.buttonCount) || 0),
        Number(detail.buttonCount) > 7 ? 1 : 0);
    }
  }

  function onGamepadDisconnected(event) {
    if (!nativeInputActive()) return;
    var detail = event.detail || {};
    var index = Number(detail.gamepadIndex);
    if (!Number.isInteger(index) || index < 0 || index > 15) return;
    nativeGamepadMask &= ~(1 << index);
    clearGamepadShortcutTimers(index);
    if (mouseEmulationActive) setMouseEmulationActive(false);
    if (gamepadSendTimers[index] !== undefined) {
      global.clearTimeout(gamepadSendTimers[index]);
      delete gamepadSendTimers[index];
    }
    delete pendingGamepadStates[index];
    delete lastSentGamepadFlags[index];
    delete lastSentGamepadAxes[index];
    delete lastSentGamepadTriggers[index];
    if (browserGamepadInputActive()) {
      sendGamepadState(index, nativeGamepadMask, 0, 0, 0, 0, 0, 0, 0);
    }
  }

  function onGamepadState(event) {
    if (!nativeInputActive()) return;
    var detail = event.detail || {};
    var index = Number(detail.gamepadIndex);
    if (!Number.isInteger(index) || index < 0 || index > 15 ||
        !(nativeGamepadMask & (1 << index))) return;
    var buttons = Array.isArray(detail.buttons) ? detail.buttons : [];
    var axes = Array.isArray(detail.axes) ? detail.axes : [];
    var map = [0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200,
      0, 0, 0x0020, 0x0010, 0x0040, 0x0080, 0x0001, 0x0002,
      0x0004, 0x0008, 0x0400, 0x200000];
    var flags = 0;
    for (var i = 0; i < buttons.length && i < map.length; i++) {
      if (Number(buttons[i]) > 0.5) flags |= map[i];
    }
    var normalizedAxes = Array.isArray(axes) ? axes : [];
    if (streamMenuInputBlocked) {
      if (isNeutralGamepadState(flags, buttons, normalizedAxes)) {
        delete gamepadNeutralRequired[index];
      }
      return;
    }

    if (flags === (0x0020 | 0x0010 | 0x0100 | 0x0200)) {
      if (typeof global.requestManualStreamStop === 'function') {
        global.requestManualStreamStop();
      }
      return;
    }
    if (gamepadNeutralRequired[index]) {
      if (!isNeutralGamepadState(flags, buttons, normalizedAxes)) return;
      delete gamepadNeutralRequired[index];
    }

    var dz=typeof global.getGamepadDeadzoneSettings==='function'?global.getGamepadDeadzoneSettings():{left:0,right:0};
    var ls=global.GamepadDeadzone?global.GamepadDeadzone.applyVector(Number(axes[0])||0,Number(axes[1])||0,dz.left):{x:Number(axes[0])||0,y:Number(axes[1])||0};
    var rs=global.GamepadDeadzone?global.GamepadDeadzone.applyVector(Number(axes[2])||0,Number(axes[3])||0,dz.right):{x:Number(axes[2])||0,y:Number(axes[3])||0};
    function axis(v){return Math.max(-32768,Math.min(32767,Math.round(v*32767)));}
    var gamepadState = {
      flags: flags,
      leftTrigger: Math.round(Math.max(0, Math.min(1, Number(buttons[6] || 0))) * 255),
      rightTrigger: Math.round(Math.max(0, Math.min(1, Number(buttons[7] || 0))) * 255),
      lsX: axis(ls.x),
      lsY: -axis(ls.y),
      rsX: axis(rs.x),
      rsY: -axis(rs.y)
    };
    mouseEmulationLastState = gamepadState;
    handleGamepadShortcuts(index, buttons, gamepadState);
    if (mouseEmulationActive) {
      updateMouseEmulation(gamepadState);
      return;
    }
    if (!streamMenuInputBlocked && browserGamepadInputActive()) {
      queueGamepadState(index, gamepadState, false);
    }
  }

  function syncNativeGamepads() {
    if (!nativeInputActive() || !global.navigator) return;
    var pads = [];
    var list = null;
    if (global.navigator.getGamepads) {
      try { list = global.navigator.getGamepads(); } catch (error) {}
    }
    if (!list && global.navigator.webkitGetGamepads) {
      try { list = global.navigator.webkitGetGamepads(); } catch (error) {}
    }
    try {
      pads = Array.prototype.slice.call(list || []);
    } catch (error) {
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('could not enumerate gamepads for native synchronization', errorDetails(error));
      return;
    }
    for (var i = 0; i < pads.length && i < 16; i++) {
      var pad = pads[i];
      if (!pad || !pad.connected) continue;
      onGamepadConnected({detail: {
        gamepadIndex: pad.index, id: pad.id, buttonCount: pad.buttons.length
      }});
      onGamepadState({detail: {
        gamepadIndex: pad.index, id: pad.id,
        buttons: pad.buttons.map(function(button) { return button.value; }),
        axes: Array.prototype.slice.call(pad.axes)
      }});
    }
  }

  var pressedKeys = Object.create(null);
  var wheelRemainder = 0;
  var lastMouseX = null;
  var lastMouseY = null;

  function inputUiBlocked() {
    return global.isDialogOpen === true ||
      global.isPairingInProgress === true ||
      global.isGamepadTestDialogOpen === true;
  }

  function keyboardInputUiBlocked() {
    // Ordinary keyboard input belongs to the local menu while it is visible.
    // Explicit Stream Menu shortcuts call sendKey() directly and remain allowed.
    var streamMenuOpen = !!(global.document &&
      global.document.getElementById('streamMenuDialogOverlay'));
    return streamMenuInputBlocked || streamMenuOpen ||
      global.isDialogOpen === true ||
      global.isPairingInProgress === true ||
      global.isGamepadTestDialogOpen === true;
  }

  function inputModifiers(event) {
    return (event.shiftKey ? 0x01 : 0) |
      (event.ctrlKey ? 0x02 : 0) |
      (event.altKey ? 0x04 : 0) |
      (event.metaKey ? 0x08 : 0);
  }

  function isEditableTarget(target) {
    if (!target) return false;
    var tag = String(target.tagName || '').toLowerCase();
    return tag === 'input' || tag === 'textarea' || tag === 'select' ||
      target.isContentEditable === true;
  }

  function onPhysicalKeyboard(event) {
    if (!nativeInputActive()) return;
    var code = Number(event.keyCode || event.which || 0);
    if (!code || code > 0xFFFF) return;
    // Samsung remote keys are already translated by remote_controller.js.
    var isSamsungRemoteKey = global.tvKey && (
      code === global.tvKey.KEY_UP || code === global.tvKey.KEY_DOWN ||
      code === global.tvKey.KEY_LEFT || code === global.tvKey.KEY_RIGHT ||
      code === global.tvKey.KEY_ENTER || code === global.tvKey.KEY_REMOTE_ENTER ||
      code === global.tvKey.KEY_RETURN
    );
    // DOM keyboard events carry a physical KeyboardEvent.code; Samsung's
    // platform remote callback is handled separately by remote_controller.js.
    if (isSamsungRemoteKey && (!event.code || event.code === 'Unidentified')) return;

    // The visible Stream Menu owns physical keyboard input. Its explicit
    // host-shortcut buttons use sendKey() directly and bypass this event gate.
    if (keyboardInputUiBlocked()) return;

    // Reserve Ctrl+Alt+Shift+Q for Moonlight while WMP owns the stream.
    // It must never be forwarded as a host keyboard shortcut.
    if (event.type === 'keydown' && code === 81 &&
        event.ctrlKey && event.altKey && event.shiftKey) {
      if (event.cancelable) event.preventDefault();
      if (typeof event.stopImmediatePropagation === 'function') event.stopImmediatePropagation();
      [16, 17, 18, 160, 161, 162, 163, 164, 165].forEach(function(modifierCode) {
        var modifierKey = String(modifierCode);
        if (pressedKeys[modifierKey]) {
          delete pressedKeys[modifierKey];
          sendKey(modifierCode, 4, 0);
        }
      });
      if (typeof global.requestManualStreamStop === 'function') {
        global.requestManualStreamStop();
      }
      return;
    }

    if (keyboardInputUiBlocked() || isEditableTarget(event.target)) return;
    if (!browserKeyboardInputActive()) return;

    var key = String(code);
    if (event.type === 'keydown') {
      if (pressedKeys[key]) {
        if (event.cancelable) event.preventDefault();
        return;
      }
      pressedKeys[key] = true;
      sendKey(code, 3, inputModifiers(event));
    } else {
      if (!pressedKeys[key]) return;
      delete pressedKeys[key];
      sendKey(code, 4, inputModifiers(event));
    }
    if (event.cancelable) event.preventDefault();
  }

  function releasePressedKeys() {
    lastMouseX = null;
    lastMouseY = null;
    Object.keys(pressedKeys).forEach(function(key) {
      sendKey(Number(key), 4, 0);
      delete pressedKeys[key];
    });
  }

  function onMouseMove(event) {
    if (!nativeInputActive()) return;
    if (inputUiBlocked()) {
      lastMouseX = null;
      lastMouseY = null;
      return;
    }
    var locked = global.document &&
      (global.document.pointerLockElement || global.document.webkitPointerLockElement);
    var dx = 0;
    var dy = 0;
    if (locked) {
      dx = Number(event.movementX || event.webkitMovementX || 0);
      dy = Number(event.movementY || event.webkitMovementY || 0);
    } else {
      var x = Number(event.clientX);
      var y = Number(event.clientY);
      if (lastMouseX !== null && lastMouseY !== null) {
        dx = x - lastMouseX;
        dy = y - lastMouseY;
      }
      lastMouseX = x;
      lastMouseY = y;
    }
    if ((dx || dy) && browserMouseInputActive())
      sendMouseMove(Math.round(dx), Math.round(dy));
  }

  function acquireStreamPointerLock() {
    var doc = global.document;
    if (!doc || doc.pointerLockElement || doc.webkitPointerLockElement) return;
    var video = doc.getElementById('wasm_module');
    if (!video) return;
    var request = video.requestPointerLock || video.webkitRequestPointerLock;
    if (typeof request !== 'function') return;
    try {
      request.call(video);
    } catch (error) {
      // Pointer lock is best-effort on older Tizen Chromium builds. Mouse
      // forwarding remains available even if the browser rejects the lock.
    }
  }

  function onMouseButton(event) {
    if (!nativeInputActive() || inputUiBlocked()) return;
    if (event.button < 0 || event.button > 2) return;
    if (event.type === 'mousedown') {
      // Pointer Lock hides Tizen's local cursor and enables relative mouse movement.
      acquireStreamPointerLock();
    }
    if (browserMouseInputActive())
      sendMouseButton(event.button, event.type === 'mousedown');
    // Do not cancel mousedown: the video surface still needs the user gesture
    // to acquire pointer lock for relative mouse movement.
  }

  function onMouseContextMenu(event) {
    if (!nativeInputActive() || inputUiBlocked()) return;
    if (event.cancelable) event.preventDefault();
  }

  function onMouseWheel(event) {
    if (!nativeInputActive() || inputUiBlocked()) return;
    var wheelDelta = Number(event.deltaY || 0);
    if (event.deltaMode === 1) wheelDelta *= 33;
    else if (event.deltaMode === 2) wheelDelta *= 100;
    wheelRemainder += -wheelDelta / 100;
    var amount = wheelRemainder < 0 ? Math.ceil(wheelRemainder) : Math.floor(wheelRemainder);
    if (amount !== 0) {
      wheelRemainder -= amount;
      if (browserMouseInputActive()) sendMouseScroll(amount);
      if (event.cancelable) event.preventDefault();
    }
  }

  // These handlers are installed once for this page-lifetime transport singleton.
  // They deliberately survive close()/stopStream(): the same transport object is
  // reused by later ESPlusPlayer sessions, and every input path is gated by
  // nativeInputActive() (or only clears local pointer/key state). Removing and
  // re-adding them per stream would risk duplicate or missing input handlers.
  if (global.document && global.document.addEventListener) {
    global.document.addEventListener('keydown', onPhysicalKeyboard, true);
    global.document.addEventListener('keyup', onPhysicalKeyboard, true);
    global.document.addEventListener('mousemove', onMouseMove, true);
    global.document.addEventListener('mousedown', onMouseButton, true);
    global.document.addEventListener('mouseup', onMouseButton, true);
    global.document.addEventListener('contextmenu', onMouseContextMenu, true);
    global.document.addEventListener('wheel', onMouseWheel, {capture: true, passive: false});
  }
  global.addEventListener('blur', releasePressedKeys);
  global.addEventListener('pagehide', releasePressedKeys);
  if (global.document) {
    global.document.addEventListener('pointerlockchange', function() {
      lastMouseX = null;
      lastMouseY = null;
    });
    global.document.addEventListener('webkitpointerlockchange', function() {
      lastMouseX = null;
      lastMouseY = null;
    });
    global.document.addEventListener('mouseleave', function() {
      lastMouseX = null;
      lastMouseY = null;
    });
  }

  global.addEventListener('esplusgamepadconnected', onGamepadConnected);
  global.addEventListener('esplusgamepaddisconnected', onGamepadDisconnected);
  global.addEventListener('esplusgamepadstate', onGamepadState);

  global.ESPlusPlayerTransport = {
    // Public connect is observational: only explicit lifecycle methods launch WMP.
    connect: function() {
      if (connectionReady && connectPromise) return connectPromise;
      return Promise.reject(makeError('connect rejected: use prepare() or startApplicationBackend() to authorize WMP startup'));
    },
    startApplicationBackend: function() {
      try {
        if (!requiresNativeOnlyApplicationBackend()) {
          return Promise.reject(makeError('application-lifetime WMP is reserved for Tizen 5.0 and 5.5'));
        }
      } catch (platformError) {
        return Promise.reject(platformError);
      }
      if (applicationLifetimeActive) {
        return connect(false).then(function() {
          return request('probe_esplus');
        }).then(validatePreflightStatus);
      }
      if (applicationBackendStartPromise) return applicationBackendStartPromise;

      applicationBackendStarting = true;
      var startOperation = connect(true, 'application-scoped').then(function() {
        return request('set_app_lifetime', {persistent: true});
      }).then(function() {
        applicationLifetimeActive = true;
        return request('probe_esplus');
      }).then(validatePreflightStatus).then(function(status) {
        applicationBackendStarting = false;
        return status;
      }).catch(function(error) {
        applicationBackendStarting = false;
        var cleanup = applicationLifetimeActive
          ? global.ESPlusPlayerTransport.shutdownApplicationBackend()
          : global.ESPlusPlayerTransport.abortPreparedStartup();
        return cleanup.catch(function(cleanupError) {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog('application backend cleanup after failed initialization was incomplete', {
            error: errorDetails(cleanupError)
          });
        }).then(function() {
          throw error;
        });
      });

      applicationBackendStartPromise = startOperation.then(function(value) {
        return value;
      }, function(error) {
        applicationBackendStartPromise = null;
        throw error;
      });
      return applicationBackendStartPromise;
    },
    prepare: function() {
      // This explicit lifecycle entry point is the only way to authorize a
      // stream-scoped WMP process. It never grants application-backend rights.
      try {
        if (requiresNativeOnlyApplicationBackend() && !applicationLifetimeActive) {
          return Promise.reject(makeError('Tizen 5.0 and 5.5 require startApplicationBackend() before stream preparation'));
        }
      } catch (platformError) {
        return Promise.reject(platformError);
      }
      sessionLifecycleActive = true;
      var connection = applicationLifetimeActive
        ? connect(false, 'application-scoped')
        : connect(true, 'session-scoped');
      return connection.then(function() {
        return request('probe_esplus');
      }).then(validatePreflightStatus).catch(function(error) {
        if (!applicationLifetimeActive) sessionLifecycleActive = false;
        throw error;
      });
    },
    shutdownApplicationBackend: function() {
      if (applicationShutdownPromise) return applicationShutdownPromise;
      if (applicationBackendStartPromise && !applicationLifetimeActive) {
        return applicationBackendStartPromise.then(function() {
          return global.ESPlusPlayerTransport.shutdownApplicationBackend();
        }, function() {
          return global.ESPlusPlayerTransport.abortPreparedStartup();
        });
      }
      if (!applicationLifetimeActive) {
        return global.ESPlusPlayerTransport.abortPreparedStartup();
      }

      applicationShutdownInProgress = true;
      applicationShutdownPromise = request('shutdown_app').then(function() {
        applicationShutdownInProgress = false;
        applicationLifetimeActive = false;
        sessionLifecycleActive = false;
        applicationBackendStartPromise = null;
        supervisorLifecycleMode = 'session-scoped';
        close(true);
        return global.ESPlusPlayerTransport.waitForTermination(5000);
      }).then(function() {
        applicationShutdownPromise = null;
        return true;
      }, function(error) {
        applicationShutdownInProgress = false;
        applicationLifetimeActive = false;
        sessionLifecycleActive = false;
        applicationBackendStartPromise = null;
        supervisorLifecycleMode = 'session-scoped';
        close(true);
        applicationShutdownPromise = null;
        throw error;
      });
      return applicationShutdownPromise;
    },
    isApplicationBackendActive: function() {
      return applicationLifetimeActive;
    },
    abortPreparedStartup: function() {
      // Cleanup never grants permission to start or recover WMP.
      if (!applicationLifetimeActive) sessionLifecycleActive = false;
      // A failed stream startup must release only its session when WMP belongs
      // to the whole app. The process and native engine remain available.
      if (applicationLifetimeActive) {
        return global.ESPlusPlayerTransport.releaseSession().then(function() {
          return true;
        });
      }

      // Stop the watchdog first so killing a stream-scoped WMP cannot cause it to be relaunched.
      applicationShutdownPromise = null;
      close();
      function stopQuietly(stop, label) {
        return stop().catch(function(error) {
          if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) debugLog(label + ' did not stop on the first attempt; cleanup will verify again', {
            error: errorDetails(error)
          });
        });
      }
      return stopQuietly(stopExistingSupervisor, 'WMP supervisor').then(function() {
        return stopQuietly(stopExistingService, 'WMP service');
      }).then(function() {
        return stopQuietly(stopExistingSupervisor, 'WMP supervisor');
      }).then(function() {
        return stopQuietly(stopExistingService, 'WMP service');
      }).then(function() {
        return Promise.all([
          getRunningServiceContexts(SUPERVISOR_APP_ID),
          getRunningServiceContexts(SERVICE_APP_ID)
        ]);
      }).then(function(contextGroups) {
        var supervisorRunning = contextGroups[0].length > 0;
        var serviceRunning = contextGroups[1].length > 0;
        connectPromise = null;
        connectionReady = false;
        if (supervisorRunning || serviceRunning) {
          throw makeError('native WMP cleanup incomplete: ' +
            (supervisorRunning ? 'supervisor is still running; ' : '') +
            (serviceRunning ? 'WMP service is still running' : ''));
        }
        return true;
      }).catch(function(error) {
        connectPromise = null;
        connectionReady = false;
        var cleanupError = makeError('native WMP cleanup was incomplete: ' +
          (error && error.message ? error.message : String(error)));
        cleanupError.cause = error;
        throw cleanupError;
      });
    },
    request: request,
    makeCert: function() { return request('make_cert'); },
    setHttpIdentity: function(certPem, keyPem, uniqueId) {
      if (!applicationLifetimeActive && !sessionLifecycleActive) {
        return Promise.reject(makeError('HTTP identity rejected: no authorized WMP lifecycle is active'));
      }
      return enqueueNativeHttp(function() {
        storeNativeHttpIdentity(certPem, keyPem, uniqueId);
        return true;
      });
    },
    httpInit: function(certPem, keyPem, uniqueId) {
      var authorization = rejectUnauthorizedCommand('http_init');
      if (authorization) return authorization;
      return enqueueNativeHttp(function() {
        var queuedAuthorization = rejectUnauthorizedCommand('http_init');
        if (queuedAuthorization) return queuedAuthorization;
        storeNativeHttpIdentity(certPem, keyPem, uniqueId);
        return ensureNativeHttpInitializedInQueue();
      });
    },
    networkTest: function(token, baseUrlHttps, uniqueId, ppk, durationMs) {
      var authorization = rejectUnauthorizedCommand('network_test');
      if (authorization) return authorization;
      return ensureNativeHttpInitialized().then(function() {
        return request('network_test', {
          token: String(token), baseUrlHttps: baseUrlHttps,
          uniqueId: uniqueId, ppk: ppk, durationMs: durationMs
        });
      });
    },
    cancelNetworkTest: function(token) {
      return request('cancel_network_test', {token: String(token || '')});
    },
    openUrl: function(url, ppk, connectTimeoutMs, requestTimeoutMs) {
      var authorization = rejectUnauthorizedCommand('open_url');
      if (authorization) return authorization;
      connectTimeoutMs = Number(connectTimeoutMs);
      requestTimeoutMs = Number(requestTimeoutMs);
      if (!isFinite(connectTimeoutMs) || !isFinite(requestTimeoutMs) ||
          connectTimeoutMs <= 0 || requestTimeoutMs <= 0 ||
          connectTimeoutMs > requestTimeoutMs || requestTimeoutMs > 60000) {
        return Promise.reject(makeError('invalid centralized native HTTP timeout profile'));
      }
      connectTimeoutMs = Math.floor(connectTimeoutMs);
      requestTimeoutMs = Math.floor(requestTimeoutMs);
      return enqueueNativeHttp(function() {
        var queuedAuthorization = rejectUnauthorizedCommand('open_url');
        if (queuedAuthorization) return queuedAuthorization;
        return ensureNativeHttpInitializedInQueue().then(function() {
          var openRequest = request('open_url', {
            url: url, ppk: ppk,
            connectTimeoutMs: connectTimeoutMs, timeoutMs: requestTimeoutMs
          });
          return {
            __nativeHttpQueueResult: openRequest,
            __nativeHttpQueueBarrier: openRequest.nativeCompletion
          };
        });
      });
    },
    pair: function(serverMajor, address, httpPort, pin) {
      var authorization = rejectUnauthorizedCommand('pair');
      if (authorization) return authorization;
      var pairing = {cancelled: false};
      queuedNativePairing = pairing;
      return enqueueNativeHttp(function() {
        if (queuedNativePairing === pairing) queuedNativePairing = null;
        if (pairing.cancelled) {
          return Promise.reject(new Error('Native host pairing was cancelled before it started.'));
        }
        var queuedAuthorization = rejectUnauthorizedCommand('pair');
        if (queuedAuthorization) return queuedAuthorization;
        return ensureNativeHttpInitializedInQueue().then(function() {
          if (pairing.cancelled) {
            return Promise.reject(new Error('Native host pairing was cancelled before it started.'));
          }
          return request('pair', {
            serverMajor: serverMajor, address: address, httpPort: httpPort, pin: pin
          });
        });
      });
    },
    stun: function() { return request('stun'); },
    wakeOnLan: function(macAddress) {
      return request('wake_on_lan', {macAddress: macAddress});
    },
    probeHost: function(address, port, timeoutMs) {
      return request('probe_host', {
        address: address, port: port || 47989, timeoutMs: timeoutMs || 1000
      });
    },
    cancelRequest: function() {
      if (queuedNativePairing) queuedNativePairing.cancelled = true;
      return request('cancel_request');
    },
    ping: function() { return request('ping'); },
    getStatus: function() { return request('get_status'); },
    getLogs: function() { return request('get_new_logs'); },
    toggleStats: function() { return request('toggle_stats'); },
    getSurroundUpmixStatus: function() { return request('get_surround_upmix_status'); },
    setSurroundUpmixEnabled: function(enabled) {
      return request('set_surround_upmix_enabled', {enabled: enabled ? 1 : 0});
    },
    probeEsplus: function() { return request('probe_esplus'); },
    startStream: function(parameters) {
      if (typeof global.resetSurroundUpmixFailureState === 'function') {
        global.resetSurroundUpmixFailureState();
      }
      // A new stream request must not inherit input permission from an older
      // session while native startup is still in progress.
      startSessionAccepted = false;
      nativeTerminationEventSeen = false;
      var requestParameters = {};
      if (mouseEmulationActive) setMouseEmulationActive(false);
      if (mouseEmulationTimer !== null) {
        global.clearTimeout(mouseEmulationTimer);
        mouseEmulationTimer = null;
      }
      mouseEmulationLastState = null;
      nativeGamepadMask = 0;
      mouseEmulationEnabled = parameters && parameters.mouseEmulation === true;
      mouseEmulationStick = parameters && parameters.mouseEmulationStick === 'left' ? 'left' : 'right';
      selectHoldStreamMenuEnabled = parameters && parameters.selectHoldStreamMenu === true;
      mouseEmulationActive = false;
      mouseEmulationOwner = null;
      mouseButtonsState = {left: false, middle: false, right: false};
      for (var shortcutIndex = 0; shortcutIndex < 16; shortcutIndex++) clearGamepadShortcutTimers(shortcutIndex);
      if (parameters && typeof parameters === 'object') {
        Object.keys(parameters).forEach(function(key) {
          if (key !== 'mouseEmulationStick') requestParameters[key] = parameters[key];
        });
      }
      requestParameters.debugMode = global.DEBUG_MODE === true;
      requestParameters.sessionId = Number(parameters && parameters.sessionId) || (fallbackStatsSessionId = fallbackStatsSessionId >= 2147483646 ? 1 : fallbackStatsSessionId + 1);
      // Every WMP stream must remain alive after its worker terminates so the
      // web client can send /cancel and release the native session explicitly.
      requestParameters.deferExitUntilReleased = true;
      try {
        if (!global.MoonlightPlatformProbe ||
            typeof global.MoonlightPlatformProbe.getEngineVariant !== 'function') {
          throw new Error('The Tizen native engine platform probe is unavailable.');
        }
        requestParameters.engineVariant = global.MoonlightPlatformProbe.getEngineVariant();
        if (typeof global.DEBUG_MODE !== 'undefined' && global.DEBUG_MODE) {
          debugLog('selected native WMP engine backend', {
            engineVariant: requestParameters.engineVariant
          });
        }
      } catch (platformProbeError) {
        return Promise.reject(platformProbeError);
      }
      startupDiagnosticTerminalEventSeen = false;
      startupDiagnosticFinalSnapshotRequested = false;
      return request('start_session', requestParameters);
    },
    stopStream: function() {
      // Close the input gate before the asynchronous native stop request.
      startSessionAccepted = false;
      resetGamepadShortcutState();
      return request('stop_session');
    },
    releaseSession: function() {
      // A released session must never accept further control input. Do not
      // reconnect or launch WMP when startup failed before a session was accepted.
      startSessionAccepted = false;
      if (!sessionAcceptedForRelease) {
        sessionLifecycleActive = false;
        return Promise.resolve({
          status: 'ok',
          payload: {released: false}
        });
      }
      return request('release_session').then(function(response) {
        if (response && response.status === 'ok') {
          sessionAcceptedForRelease = false;
          sessionLifecycleActive = false;
        }
        return response;
      });
    },
    waitForTermination: function(timeoutMs) {
      var timeout = Number(timeoutMs) > 0 ? Number(timeoutMs) : 5000;
      var deadline = Date.now() + timeout;
      function check() {
        var remaining = deadline - Date.now();
        if (remaining <= 0) return Promise.reject(makeError('native WMP service termination timed out'));
        var inspectionTimeout = Math.min(1000, remaining);
        return Promise.all([
          getRunningServiceContexts(SERVICE_APP_ID, inspectionTimeout),
          getRunningServiceContexts(SUPERVISOR_APP_ID, inspectionTimeout)
        ]).then(function(contextGroups) {
          if (contextGroups[0].length === 0 && contextGroups[1].length === 0) return true;
          remaining = deadline - Date.now();
          if (remaining <= 0) throw makeError('native WMP service or supervisor termination timed out');
          return new Promise(function(resolve) {
            global.setTimeout(resolve, Math.min(100, remaining));
          }).then(check);
        });
      }
      return check();
    },
    sendKey: sendKey,
    setStreamMenuInputBlocked: setStreamMenuInputBlocked,
    sendMouseMove: sendMouseMove,
    sendMouseButton: sendMouseButton,
    sendMouseScroll: sendMouseScroll,
    sendGamepadArrival: sendGamepadArrival,
    sendGamepadState: sendGamepadState,
    syncGamepads: syncNativeGamepads,
    close: function() {
      resetGamepadShortcutState();
      sessionLifecycleActive = false;
      close();
    }
  };
})(window);
