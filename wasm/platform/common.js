// Copyright (c) 2012 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// JavaScript module pattern, see: https://en.wikipedia.org/wiki/Unobtrusive_JavaScript#Namespaces
// In essence, we define an anonymous function which is immediately called and
// returns a new object. The new object contains only the exported definitions;
// all other definitions in the anonymous function are inaccessible to external code.
var common = (function() {
  var wasmModuleStarted = false;

  // Canonical JavaScript-facing backend error contract.
  //
  // IMPORTANT: normalization is metadata enrichment, never error translation.
  // The original numeric code, descriptive message, payload, cause, stack and
  // backend-specific fields must remain available. In particular, "code" is
  // NEVER used for a category string: consumers may rely on it being numeric.
  // Symbolic native identifiers (for example payload.error) live in
  // symbolicCode/nativePayload and category is separate diagnostic metadata.
  window.MoonlightBackendErrors = window.MoonlightBackendErrors || (function() {
    var categories = {
      BACKEND_UNAVAILABLE: 'BACKEND_UNAVAILABLE',
      HTTP_IDENTITY_NOT_INITIALIZED: 'HTTP_IDENTITY_NOT_INITIALIZED',
      ENGINE_LOAD_FAILED: 'ENGINE_LOAD_FAILED',
      CERTIFICATE_INITIALIZATION_FAILED: 'CERTIFICATE_INITIALIZATION_FAILED',
      HTTP_REQUEST_FAILED: 'HTTP_REQUEST_FAILED',
      CLIENT_CERTIFICATE_REJECTED: 'CLIENT_CERTIFICATE_REJECTED',
      SERVER_CERTIFICATE_MISMATCH: 'SERVER_CERTIFICATE_MISMATCH'
    };

    function getCode(error) {
      if (typeof error === 'number' && isFinite(error)) return error;
      if (!error || typeof error !== 'object') return undefined;
      if (typeof error.code === 'number' && isFinite(error.code)) return error.code;
      if (typeof error.nativeCode === 'number' && isFinite(error.nativeCode)) return error.nativeCode;
      if (error.nativePayload && typeof error.nativePayload.code === 'number' &&
          isFinite(error.nativePayload.code)) return error.nativePayload.code;
      return undefined;
    }

    function create(category, backend, stage, message, cause, nativeCode, nativePayload) {
      var error = new Error(message === undefined || message === null ? '' : String(message));
      error.name = 'MoonlightBackendError';
      error.category = categories[category] || category || 'BACKEND_UNAVAILABLE';
      error.backend = backend || 'unknown';
      error.stage = stage || null;
      if (typeof nativeCode === 'number' && isFinite(nativeCode)) error.code = nativeCode;
      if (cause !== undefined) error.cause = cause;
      if (nativeCode !== undefined && nativeCode !== null) error.nativeCode = nativeCode;
      if (nativePayload !== undefined && nativePayload !== null) error.nativePayload = nativePayload;
      error.__moonlightBackendError = true;
      return error;
    }

    function normalize(error, fallbackCategory, backend, stage) {
      // Idempotence matters: several transport layers enrich the same failure.
      if (error && error.__moonlightBackendError === true) return error;

      var sourceObject = error && typeof error === 'object' ? error : null;
      var payload = sourceObject && sourceObject.nativePayload &&
        typeof sourceObject.nativePayload === 'object'
          ? sourceObject.nativePayload : (sourceObject || {});
      var sourceCode = getCode(error);
      var symbolicCode = sourceObject && typeof sourceObject.code === 'string'
        ? sourceObject.code
        : (payload && typeof payload.code === 'string' ? payload.code :
          (payload && typeof payload.error === 'string' ? payload.error :
          (typeof error === 'string' && /^[A-Z0-9_]+$/.test(error) ? error : undefined)));
      var nativeError = typeof payload.error === 'string' ? payload.error : '';
      var message = sourceObject && typeof sourceObject.message === 'string'
        ? sourceObject.message
        : (typeof error === 'string' ? error : String(error));
      var text = (nativeError + ' ' + (symbolicCode || '') + ' ' + message).toLowerCase();
      var category = fallbackCategory || 'BACKEND_UNAVAILABLE';

      if (/native_engine_unavailable|engine_unavailable|native engine.*unavailable|engine.*unavailable|engine load|library.*load/.test(text)) {
        category = 'ENGINE_LOAD_FAILED';
      } else if (/http_not_initialized|http_identity_not_initialized|identity.*not.*initial|client identity has not/.test(text)) {
        category = 'HTTP_IDENTITY_NOT_INITIALIZED';
      } else if ((stage === 'open_url' || stage === 'pair') && sourceCode === -101) {
        // GS_CLIENT_CERT_REJECTED: the host rejected Moonlight's client certificate.
        category = 'CLIENT_CERTIFICATE_REJECTED';
      } else if ((stage === 'open_url' || stage === 'pair') && sourceCode === -100) {
        // GS_CERT_MISMATCH: the host's public key no longer matches the saved pin.
        category = 'SERVER_CERTIFICATE_MISMATCH';
      } else if (nativeError === 'http_init_failed' && typeof payload.code === 'number' &&
                 payload.code < 0 && payload.code !== -3) {
        category = 'BACKEND_UNAVAILABLE';
      } else if (/make_cert_failed|http_init_failed/.test(text) ||
                 ((stage === 'make_cert' || stage === 'http_init') &&
                  /certificate|private key|certificat/.test(text))) {
        category = 'CERTIFICATE_INITIALIZATION_FAILED';
      } else if (/open_url_failed|http request|https request/.test(text) ||
                 sourceCode !== undefined) {
        category = 'HTTP_REQUEST_FAILED';
      } else if (/backend.*unavailable|transport.*unavailable|service.*unavailable|service.*not ready|messageport|could not send command|control port|remote port|no authorized .*lifecycle/.test(text) ||
                 (stage !== 'open_url' && /response timed out/.test(text))) {
        category = 'BACKEND_UNAVAILABLE';
      }

      // Copy every own source field before adding metadata. This retains fields
      // unknown to this layer as well as native diagnostics added in the future.
      var normalized = new Error(message);
      if (sourceObject) {
        var propertyNames = Object.getOwnPropertyNames(sourceObject);
        for (var i = 0; i < propertyNames.length; i++) {
          var property = propertyNames[i];
          if (property === 'message' || property === 'stack' || property === 'name' ||
              property === 'code') continue;
          try {
            Object.defineProperty(normalized, property, {
              value: sourceObject[property], configurable: true, enumerable: true, writable: true
            });
          } catch (copyError) {}
        }
        if (sourceObject.stack) normalized.stack = sourceObject.stack;
      }
      // Keep the source error name; the marker, not a rewritten name, identifies
      // an enriched error and makes repeated normalization idempotent.
      normalized.name = sourceObject && sourceObject.name ? sourceObject.name : 'Error';
      normalized.__moonlightBackendError = true;
      if (sourceObject && sourceObject.category !== undefined) {
        normalized.sourceCategory = sourceObject.category;
      }
      if (sourceObject && sourceObject.backend !== undefined &&
          sourceObject.backend !== backend) normalized.sourceBackend = sourceObject.backend;
      if (sourceObject && sourceObject.stage !== undefined &&
          sourceObject.stage !== stage) normalized.sourceStage = sourceObject.stage;
      normalized.category = categories[category] || category;
      normalized.backend = backend || (sourceObject && sourceObject.backend) || 'unknown';
      normalized.stage = stage || (sourceObject && sourceObject.stage) || null;
      // Preserve numeric identity exactly. Never replace it with category text.
      if (sourceCode !== undefined) {
        normalized.code = sourceCode;
        if (normalized.nativeCode === undefined) normalized.nativeCode = sourceCode;
      } else {
        try { delete normalized.code; } catch (deleteError) {}
      }
      if (symbolicCode !== undefined && normalized.symbolicCode === undefined) {
        normalized.symbolicCode = symbolicCode;
      }
      if (payload && Object.keys(payload).length) normalized.nativePayload = payload;
      if (sourceObject && sourceObject.cause !== undefined) normalized.cause = sourceObject.cause;
      if (sourceObject && sourceObject.originalError !== undefined) {
        normalized.sourceOriginalError = sourceObject.originalError;
      }
      normalized.originalError = error;
      return normalized;
    }

    function record(error) {
      window.MOONLIGHT_LAST_BACKEND_ERROR = error;
      if (window.console && typeof window.console.error === 'function') {
        window.console.error('[Moonlight backend]', {
          code: getCode(error),
          category: error && error.category,
          backend: error && error.backend,
          stage: error && error.stage,
          symbolicCode: error && error.symbolicCode,
          message: error && error.message,
          cause: error && error.cause
        });
      }
      return error;
    }

    return {categories: categories, codes: categories, create: create, normalize: normalize, getCode: getCode, record: record};
  })();

  function isNativeOnlyPlatform() {
    try {
      return !!(window.MoonlightPlatformProbe &&
        typeof window.MoonlightPlatformProbe.requiresNativeStreamingEngine === 'function' &&
        window.MoonlightPlatformProbe.requiresNativeStreamingEngine());
    } catch (error) {
      console.warn('[common.js] Could not determine whether the platform requires the native engine:', error);
      return false;
    }
  }

  // Global startup flag: true means the WASM path was blocked by the preflight check.
  window.WASM_COMPATIBILITY_FAILED = false;

  function checkWasmCompatibility() {
    // This check must run before moonlight-wasm.js is injected. At this stage,
    // only browser-level WebAssembly support can be tested without loading the module.
    return typeof WebAssembly === 'object' &&
      typeof WebAssembly.instantiate === 'function' &&
      typeof WebAssembly.validate === 'function';
  }

  function createWASMModule() {
    if (wasmModuleStarted) return;
    if (isNativeOnlyPlatform()) {
      console.info('[common.js] Skipping WebAssembly startup: Tizen 5.0 and 5.5 require the native streaming engine.');
      return;
    }
    if (!checkWasmCompatibility()) {
      window.WASM_COMPATIBILITY_FAILED = true;
      window.MOONLIGHT_LAST_BACKEND_ERROR = window.MoonlightBackendErrors.record(
        window.MoonlightBackendErrors.create('BACKEND_UNAVAILABLE', 'WASM', 'runtime-preflight',
          'WebAssembly is unavailable or incomplete.')
      );
      console.warn('[common.js, createWASMModule] WASM startup blocked: WebAssembly is unavailable or incomplete.');
      return;
    }
    // SDL2's Emscripten backend obtains its WebGL target from Module.canvas.
    // The HTML element exists before either normal or direct-launch startup can
    // create the WASM module; pass it explicitly instead of relying on the
    // generated runtime to discover it implicitly.
    const canvas = document.getElementById('canvas');
    if (!canvas || typeof canvas.getContext !== 'function') {
      window.MOONLIGHT_LAST_BACKEND_ERROR = window.MoonlightBackendErrors.record(
        window.MoonlightBackendErrors.create('ENGINE_LOAD_FAILED', 'WASM', 'canvas-preflight',
          'The SDL/WebGL canvas is missing.')
      );
      console.error('[common.js, createWASMModule] Cannot start WASM: the SDL/WebGL canvas is missing.');
      return;
    }

    wasmModuleStarted = true;

    Module = {
      canvas: canvas,
      onRuntimeInitialized: () => {
        console.log('%c[common.js, createWASMModule]', 'color: gray;', 'WASM runtime initialized.');
        updateStatus('RUNNING');

        if (typeof window.moduleDidLoad !== 'undefined') {
          window.moduleDidLoad();
        }
      },
      onAbort: (reason) => {
        window.MOONLIGHT_LAST_BACKEND_ERROR = window.MoonlightBackendErrors.record(
          window.MoonlightBackendErrors.create('ENGINE_LOAD_FAILED', 'WASM', 'runtime-abort',
            'The WebAssembly runtime aborted.', reason)
        );
        console.warn('%c[common.js, createWASMModule]', 'color: gray;', 'Warning: WASM abort called!', reason);
      },
      onExit: (status) => {
        console.log('%c[common.js, createWASMModule]', 'color: gray;', 'WASM exit called. Status: ' + status + '.');
      },
    }; // Module

    const script = document.createElement('script');
    document.body.appendChild(script);
    script.onerror = function(error) {
      window.MOONLIGHT_LAST_BACKEND_ERROR = window.MoonlightBackendErrors.record(
        window.MoonlightBackendErrors.create('ENGINE_LOAD_FAILED', 'WASM', 'script-load',
          'The WebAssembly engine script could not be loaded.', error)
      );
    };
    script.src = "moonlight-wasm.js";
  }

  /**
   * Add the default "load" and "message" event listeners to the element with
   * id "listener".
   *
   * The "load" event is sent when the module is successfully loaded. The
   * "message" event is sent when the WasmModule posts a message using
   * PPB_Messaging.PostMessage() (in C) or pp::Instance().PostMessage() (in
   * C++).
   */
  var wasmMessageBridgeAttached = false;

  function attachWasmMessageBridge() {
    if (wasmMessageBridgeAttached) return;
    var listenerDiv = document.getElementById('listener');
    if (!listenerDiv) return;
    listenerDiv.addEventListener('message', handleMessage, true);
    wasmMessageBridgeAttached = true;
  }

  function attachDefaultListeners() {
    // Direct Smart Hub launches defer the WASM message bridge until the saved
    // engine is known. Native WMP needs neither the bridge nor WASM callbacks.
    if (window._directSmartHubLaunch) return;

    // The main UI still needs its page listeners, but native-only platforms
    // must not install the WASM message bridge.
    if (!isNativeOnlyPlatform()) attachWasmMessageBridge();
    if (typeof window.attachListeners !== 'undefined') {
      window.attachListeners();
    }
  }

  /**
   * Return true when |s| starts with the string |prefix|.
   *
   * @param {string} s The string to search.
   * @param {string} prefix The prefix to search for in |s|.
   */
  function startsWith(s, prefix) {
    // indexOf would search the entire string, lastIndexOf(p, 0) only checks at
    // the first index, see: https://stackoverflow.com/a/4579228
    return s.lastIndexOf(prefix, 0) === 0;
  }

  /**
   * Called when the Wasm module sends a message to JavaScript (via
   * PPB_Messaging.PostMessage())
   *
   * This event listener is registered in createWasmModule above.
   *
   * @param {Event} message_event A message event. message_event.data contains
   *     the data sent from the Wasm module.
   */
  function handleMessage(message_event) {
    if (typeof message_event.data === 'string') {
      for (var type in defaultMessageTypes) {
        if (defaultMessageTypes.hasOwnProperty(type)) {
          if (startsWith(message_event.data, type + ':')) {
            func = defaultMessageTypes[type];
            func(message_event.data.slice(type.length + 1));
            return;
          }
        }
      }
    }

    if (typeof window.handleMessage !== 'undefined') {
      window.handleMessage(message_event);
    } else {
      console.log('%c[common.js, handleMessage]', 'color: gray;', 'Unhandled message: ' + message_event.data);
    }
  }

  /**
   * Called when the DOM content has loaded; i.e. the page's document is fully
   * parsed. At this point, we can safely query any elements in the document via
   * document.querySelector, document.getElementById, etc.
   *
   * @param {string} name The name of the example.
   * @param {string} tool The name of the toolchain, e.g. "glibc", "newlib" etc.
   * @param {string} path Directory name where .nmf file can be found.
   * @param {number} width The width to create the plugin.
   * @param {number} height The height to create the plugin.
   * @param {Object} attrs Optional dictionary of additional attributes.
   */
  function domContentLoaded(name, tool, path, width, height, attrs) {
    // If the page loads before the Native Client module loads, then set the
    // status message indicating that the module is still loading.  Otherwise,
    // do not change the status message.
    if (!window._directSmartHubLaunch) {
      updateStatus('Page loaded.');
    }
    attachDefaultListeners();

    if (window._directSmartHubLaunch) {
      // Load translations without refreshing or initializing the hidden main UI.
      window._directSmartHubLocalePromise = (window.i18n && typeof window.i18n.initForStream === 'function')
        ? window.i18n.initForStream()
        : Promise.resolve();
      window._directSmartHubLocalePromise.catch(function(error) {
        console.warn('[common.js] Could not load direct-stream translations:', error);
      });
      // The direct-launch engine is read from IndexedDB by index.js. Defer
      // both the WASM message bridge and runtime until that selection is known.
      // Native WMP must not install WASM callbacks or load the module.
      window.startDirectSmartHubWasm = function() {
        if (isNativeOnlyPlatform()) {
          console.info('[common.js] Skipping direct-launch WebAssembly startup on a native-only Tizen platform.');
          return;
        }
        attachWasmMessageBridge();
        createWASMModule();
      };
    } else {
      // Normal startup waits until the localized UI has been displayed for 500 ms.
      window.startNormalStartupWasm = function() {
        if (isNativeOnlyPlatform()) {
          console.info('[common.js] Skipping normal-startup WebAssembly: Tizen 5.0 and 5.5 require the native streaming engine.');
          return;
        }
        createWASMModule();
      };
    }
  }

  /** Saved text to display in the element with id 'statusField'. */
  var statusText = 'NO-STATUSES';

  /**
   * Set the global status message. If the element with id 'statusField'
   * exists, then set its HTML to the status message as well.
   *
   * @param {string} opt_message The message to set. If null or undefined, then
   *     set element 'statusField' to the message from the last call to
   *     updateStatus.
   */
  function updateStatus(opt_message) {
    if (opt_message) {
      statusText = opt_message;
      console.log('%c[common.js, updateStatus]', 'color: gray;', 'Update status: ' + statusText);
    }
    var statusField = document.getElementById('statusField');
    if (statusField) {
      statusField.innerHTML = statusText;
    }
  }

  // The symbols to export.
  return {
    attachDefaultListeners: attachDefaultListeners,
    domContentLoaded: domContentLoaded,
    updateStatus: updateStatus
  };
}());

// Listen for the DOM content to be loaded. This event is fired when parsing of
// the page's document has finished.
document.addEventListener('DOMContentLoaded', function() {
  // Remove the obsolete localStorage bootstrap value; IndexedDB is authoritative.
  try {
    window.localStorage.removeItem('moonlight.uiViewport');
  } catch (error) {}

  // Direct Smart Hub launches load the WebGL profile with their stream settings.
  if (window._directSmartHubLaunch) {
    common.domContentLoaded();
    return;
  }

  // Prevent window.onload from racing ahead during the asynchronous IndexedDB read.
  window._normalLaunchSplashPreparing = true;

  function startNormalInitialization() {
    var completionCalled = false;
    var started = false;
    if (typeof window.startHtmlLaunchSplash === 'function') {
      started = window.startHtmlLaunchSplash(function() {
        completionCalled = true;
        window._normalLaunchSplashPreparing = false;
        common.domContentLoaded();
        if (window._normalLaunchWindowLoadPending && typeof window.onload === 'function') {
          window._normalLaunchWindowLoadPending = false;
          window.onload();
        }
      });
    }
    if (started || completionCalled) return;

    // If the splash module is unavailable, no fadeout can trigger the background hand-off.
    document.documentElement.classList.add('normal-launch-background-ready');
    window._normalLaunchSplashPreparing = false;
    common.domContentLoaded();
    if (window._normalLaunchWindowLoadPending && typeof window.onload === 'function') {
      window._normalLaunchWindowLoadPending = false;
      window.onload();
    }
  }

  var preferencesPromise = typeof window.ensurePersistedPreferencesLoaded === 'function'
    ? window.ensurePersistedPreferencesLoaded() : Promise.resolve({});
  Promise.resolve(preferencesPromise).then(function(preferences) {
    if (typeof window.applyUiViewportPreference === 'function') {
      window.applyUiViewportPreference(preferences && preferences.uiViewport);
    }
    startNormalInitialization();
  }).catch(function(error) {
    console.warn('[common.js] Could not load the saved WebGL rendering profile before splash:', error);
    if (typeof window.applyUiViewportPreference === 'function') {
      window.applyUiViewportPreference('1920:1080');
    }
    startNormalInitialization();
  });
});
