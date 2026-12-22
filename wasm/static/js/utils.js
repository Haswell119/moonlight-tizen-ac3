// Safely wraps IPv6 addresses in brackets for URL construction.
// IPv4 addresses and DNS hostnames do not contain colons, so they are untouched.
// Stable, host-scoped filenames prevent two hosts with the same app ID from
// overwriting one another's Smart Hub Preview artwork.
function getSmartHubPreviewFileName(serverUid, appId) {
  var hostKey = String(serverUid == null ? 'host' : serverUid).replace(/[^A-Za-z0-9_-]/g, '_');
  var appKey = String(appId == null ? 'app' : appId).replace(/[^A-Za-z0-9_-]/g, '_');
  return 'preview-v2-' + hostKey + '-' + appKey + '.jpg';
}

function formatAddressForUrl(address) {
  if (address && address.indexOf(':') !== -1 && address.indexOf('[') === -1) {
    return '[' + address + ']';
  }
  return address;
}

/**
 * Checks if a MAC address is locally administered (likely randomized).
 * Per IEEE 802, the second-least-significant bit (U/L bit) of the first octet
 * indicates a locally administered address when set to 1.
 * This means the second hex character of the MAC is one of: 2, 6, A, E.
 */
function isRandomMacAddress(macAddress) {
  if (!macAddress || macAddress === '00:00:00:00:00:00') {
    console.error('%c[utils.js, refreshServerInfo]', 'color: gray;', 'Error: Invalid MAC address: empty or all zeros');
    return false;
  }
  var firstOctet = parseInt(macAddress.split(':')[0], 16);
  if (isNaN(firstOctet)) {
    console.error('%c[utils.js, refreshServerInfo]', 'color: gray;', 'Error: Invalid MAC address format: ' + macAddress);
    return false;
  }
  // Check the U/L bit (bit 1) — if set, address is locally administered
  return (firstOctet & 0x02) !== 0;
}

function guuid() {
  return 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, function(c) {
    var r = cryptoRand(16),
      v = c == 'x' ? r : (r & 0x3 | 0x8);
    return v.toString(16);
  });
}

function uniqueid() {
  return 'xxxxxxxxxxxxxxxx'.replace(/[x]/g, function() {
    return cryptoRand(16).toString(16);
  });
}

// Keep the in-memory Smart Hub Preview status cache bounded. Reinsert on
// access/update so the oldest, least recently used filename is evicted first.
var PREVIEW_IMAGE_STATUS_MAX_ENTRIES = 256;
function getPreviewImageStatus(fileName) {
  var status = window.previewImageStatus;
  if (!status || !Object.prototype.hasOwnProperty.call(status, fileName)) return undefined;
  var value = status[fileName];
  delete status[fileName];
  status[fileName] = value;
  return value;
}
function setPreviewImageStatus(fileName, saved) {
  if (!window.previewImageStatus) window.previewImageStatus = Object.create(null);
  var status = window.previewImageStatus;
  if (Object.prototype.hasOwnProperty.call(status, fileName)) delete status[fileName];
  status[fileName] = saved === true;
  while (Object.keys(status).length > PREVIEW_IMAGE_STATUS_MAX_ENTRIES) {
    var oldestFileName = Object.keys(status)[0];
    delete status[oldestFileName];
  }
}

function generateRemoteInputKey() {
  var array = new Uint8Array(16);
  window.crypto.getRandomValues(array);
  return Array.from(array, function(byte) {
    return ('0' + (byte & 0xFF).toString(16)).slice(-2);
  }).join('');
}

function generateRemoteInputKeyId() {
  // Value must be signed 32-bit int for correct behavior
  var array = new Int32Array(1);
  window.crypto.getRandomValues(array);
  return array[0];
}

// Based on OpenBSD arc4random_uniform()
function cryptoRand(upper_bound) {
  var min = (Math.pow(2, 32) - upper_bound) % upper_bound;
  var array = new Uint32Array(1);

  do {
    window.crypto.getRandomValues(array);
  } while (array[0] < min);

  return array[0] % upper_bound;
}

var _realGamepads = new Map();
function getConnectedGamepadMask() {
  var count = 0;
  var mask = 0;
  var gamepads = navigator.getGamepads ? navigator.getGamepads() : [];

  for (var i = 0; i < 16; i++) {
    var gamepad = gamepads[i];
    if (!gamepad || !gamepad.connected) {
      _realGamepads.delete(i);
      continue;
    }
    if (gamepad) {
      // See logic in gamepad.cpp
      // These must stay in sync!

      if (_realGamepads.get(i) !== gamepad.id) {
        _realGamepads.delete(i);
      }

      if (gamepad.timestamp !== 0) {
        _realGamepads.set(i, gamepad.id);
      }

      if (gamepad.timestamp === 0 && !_realGamepads.has(i)) {
        // On some platforms, Tizen returns "connected" gamepads that really 
        // aren't, so timestamp stays at zero. To work around this, we'll only
        // count gamepads that have a non-zero timestamp in our controller index.
        continue;
      }

      mask |= 1 << i;
      count++;
    }
  }

  console.log('%c[utils.js, getConnectedGamepadMask]', 'color: gray;', 'Detected: ' + count + ' gamepads.');
  return mask;
}

String.prototype.toHex = function() {
  var hex = '';
  for (var i = 0; i < this.length; i++) {
    hex += '' + this.charCodeAt(i).toString(16);
  }
  return hex;
}

function NvHTTP(address, clientUid, userEnteredAddress = '', macAddress) {
  // Constructor start
  this.hostname = address;
  this.address = address;
  this.userEnteredAddress = userEnteredAddress; // if the user entered an address, we keep it on hand to try when polling
  this.localAddress = '';
  this.externalIP = '';
  this.macAddress = macAddress;
  this.httpsPort = 0;
  this.httpPort = 0;
  this.externalPort = 0;
  this.clientUid = clientUid;
  this.serverUid = '';
  this.ppkstr = null;
  // Pairing invalidates the previous server pin immediately. Keep its
  // lifecycle flags non-enumerable so saveHosts() never persists an
  // in-progress operation across application restarts.
  Object.defineProperty(this, '_pairingInProgress', {
    value: false, writable: true, configurable: true, enumerable: false
  });
  Object.defineProperty(this, '_pairingGeneration', {
    value: 0, writable: true, configurable: true, enumerable: false
  });
  this._pollCount = 0;
  this._consecutivePollFailures = 0;
  this._pollCompletionCallbacks = [];
  this.paired = false;
  this.online = false;
  this.numofapps = 0;
  this.currentGame = 0;
  this.appVersion = '';
  this.gfeVersion = '';
  this.serverMajorVersion = 0;
  this.hardwareMetricsVersion = 0;
  this.serverState = '';
  this.isNvidiaServerSoftware = false;
  this.gputype = '';
  this.supportedDisplayModes = {}; // key: y-resolution:x-resolution, value: array of supported frame rates
  this.autoWolEnabled = false; // Per-host Auto Wake-on-LAN setting

  _self = this;
  console.log('%c[utils.js, NvHTTP]', 'color: gray;', 'NvHTTP Object: \n' + this);
};

function _arrayBufferToBase64(buffer) {
  var binary = '';
  var bytes = new Uint8Array(buffer);
  var len = bytes.byteLength;

  for (var i = 0; i < len; i++) {
    binary += String.fromCharCode(bytes[i]);
  }

  return window.btoa(binary);
}

// Every backend error crosses this boundary without losing its original
// code, message, payload, cause or backend-specific diagnostic fields.
function normalizeNativeHttpError(error) {
  var classifier = window.MoonlightBackendErrors;
  return Promise.reject(classifier && typeof classifier.normalize === 'function'
    ? classifier.normalize(error, 'HTTP_REQUEST_FAILED', 'WMP', 'open_url')
    : error);
}

// Read the original numeric GS_* identity without depending on the concrete
// representation (number, Error, or enriched MoonlightBackendError).
function getMoonlightBackendErrorCode(error) {
  var classifier = window.MoonlightBackendErrors;
  if (classifier && typeof classifier.getCode === 'function') {
    return classifier.getCode(error);
  }
  if (typeof error === 'number' && isFinite(error)) return error;
  if (error && typeof error.code === 'number' && isFinite(error.code)) return error.code;
  return undefined;
}

function _base64ToArrayBuffer(base64) {
  var binary_string = window.atob(base64);
  var len = binary_string.length;
  var bytes = new Uint8Array(len);

  for (var i = 0; i < len; i++) {
    bytes[i] = binary_string.charCodeAt(i);
  }

  return bytes.buffer;
}

var MAX_BINARY_HTTP_RESPONSE_BYTES = 4 * 1024 * 1024;

// Apply the same image-response limit after either HTTP backend has delivered
// its bytes, before JavaScript decodes, stores, or measures the image.
function validateBinaryHttpResponse(buffer) {
  var byteLength = buffer && typeof buffer.byteLength === 'number'
    ? buffer.byteLength
    : (buffer && typeof buffer.length === 'number' ? buffer.length : -1);
  if (!isFinite(byteLength) || Math.floor(byteLength) !== byteLength || byteLength < 0) {
    throw new Error('Invalid binary HTTP response length.');
  }
  if (byteLength > MAX_BINARY_HTTP_RESPONSE_BYTES) {
    throw new Error('Binary HTTP response exceeds the 4 MiB limit.');
  }
  return buffer;
}

function requiresNativeWmpApplicationBackend() {
  if (!window.MoonlightPlatformProbe ||
      typeof window.MoonlightPlatformProbe.getApplicationBackend !== 'function') {
    throw new Error('The immutable Moonlight application-backend decision is unavailable.');
  }
  return window.MoonlightPlatformProbe.getApplicationBackend() === 'WMP';
}


NvHTTP.prototype = {
  getUid: function() {
    return this.isNvidiaServerSoftware ? '0123456789ABCDEF' : this.clientUid;
  },

  _openUrlWithTimeout: function(url, ppkstr, onRequestDispatched, binaryResponse) {
    // Pre-flight check using native JS fetch to reject unreachable hosts before spending
    // the full shared HTTP request budget in the native transport.
    var httpProfile = window.MoonlightHttpTimeouts.profileForUrl(url);
    var nativeTimeoutMs = httpProfile.requestTimeoutMs;
    var nativeConnectTimeoutMs = httpProfile.connectTimeoutMs;
    var abortCtrl = (typeof AbortController !== 'undefined') ? new AbortController() : null;
    var timeoutId = setTimeout(function() {
      if (abortCtrl) abortCtrl.abort();
    }, nativeConnectTimeoutMs); // bounded reachability preflight

    // Use HTTP /serverinfo for the preflight to guarantee a 200 OK response and eliminate ALL console spam (like 404s).
    // We only rewrite the URL if it targets the Sunshine HTTPS port, preserving this function for generic use.
    var preflightUrl = url;
    var portIndex = url.indexOf(':' + this.httpsPort);
    if (portIndex !== -1) {
      // Extract the protocol and IP (e.g. 'https://192.168.1.5') and swap to HTTP
      var baseUrl = url.substring(0, portIndex).replace('https://', 'http://');
      preflightUrl = baseUrl + ':' + this.httpPort + '/serverinfo';
    }

    // This is only a reachability probe. no-cors allows an opaque response, so
    // cross-origin policy cannot turn a reachable host into a false negative.
    // DNS, connection-refused and other network failures still reject fetch().
    var fetchOptions = { mode: 'no-cors' };
    if (abortCtrl) fetchOptions.signal = abortCtrl.signal;

    // Capture the transport decision while this still refers to the NvHTTP
    // instance. The fetch callback below is not bound to that instance.
    var nativeApplicationBackend = requiresNativeWmpApplicationBackend();
    var useNativeWmpHttp = (nativeApplicationBackend ||
      this._useNativeWmpStreamHttp === true ||
      (window._directSmartHubLaunch &&
       typeof window.getSelectedStreamingEngine === 'function' &&
       window.getSelectedStreamingEngine() === 'ESPLUSPLAYER')) &&
      window.ESPlusPlayerTransport &&
      typeof window.ESPlusPlayerTransport.openUrl === 'function';

    function decodeNativeResponse(response) {
      var payload = response && response.payload ? response.payload : {};
      if (!response || response.status !== 'ok' ||
          typeof payload.dataBase64 !== 'string') {
        var nativeError = new Error(
          payload && typeof payload.message === 'string' ? payload.message :
          (payload && typeof payload.detail === 'string' ? payload.detail :
          (payload && typeof payload.error === 'string' ? payload.error : 'Native HTTP request failed.')));
        nativeError.nativePayload = payload;
        if (payload && typeof payload.code === 'number' && isFinite(payload.code)) {
          nativeError.code = payload.code;
        } else if (payload && typeof payload.code === 'string') {
          nativeError.symbolicCode = payload.code;
        }
        return normalizeNativeHttpError(nativeError);
      }
      if (typeof payload.length !== 'number' || !isFinite(payload.length) ||
          Math.floor(payload.length) !== payload.length || payload.length < 0) {
        var invalidLengthError = new Error(
          typeof payload.message === 'string' ? payload.message :
          'Native HTTP response declared an invalid byte length.');
        invalidLengthError.nativePayload = payload;
        if (typeof payload.code === 'number' && isFinite(payload.code)) invalidLengthError.code = payload.code;
        return normalizeNativeHttpError(invalidLengthError);
      }
      var responseBuffer = _base64ToArrayBuffer(payload.dataBase64);
      if (responseBuffer.byteLength !== payload.length) {
        var mismatchLengthError = new Error(
          typeof payload.message === 'string' ? payload.message :
          'Native HTTP response byte length does not match its declaration.');
        mismatchLengthError.nativePayload = payload;
        if (typeof payload.code === 'number' && isFinite(payload.code)) mismatchLengthError.code = payload.code;
        return normalizeNativeHttpError(mismatchLengthError);
      }
      if (binaryResponse === true) return new Uint8Array(responseBuffer);
      var responseBytes = new Uint8Array(responseBuffer);
      var binary = '';
      for (var i = 0; i < responseBytes.length; i++) {
        binary += String.fromCharCode(responseBytes[i]);
      }
      try {
        return decodeURIComponent(escape(binary));
      } catch (decodeError) {
        return binary;
      }
    }

    // On Tizen 5.x even the reachability check belongs to WMP. Do not issue
    // browser fetch requests alongside the native application's HTTP backend.
    if (nativeApplicationBackend) {
      clearTimeout(timeoutId);
      if (!window.ESPlusPlayerTransport ||
          typeof window.ESPlusPlayerTransport.openUrl !== 'function') {
        return Promise.reject(new Error('The required native WMP HTTP backend is unavailable.'));
      }
      var directNativeRequest = window.ESPlusPlayerTransport.openUrl(url, ppkstr, nativeConnectTimeoutMs, nativeTimeoutMs);
      if (typeof onRequestDispatched === 'function') {
        try { onRequestDispatched(); } catch (dispatchCallbackError) {
          console.warn('%c[utils.js, _openUrlWithTimeout]', 'color: gray;', 'Request-dispatched callback failed:', dispatchCallbackError);
        }
      }
      return directNativeRequest.then(decodeNativeResponse).catch(normalizeNativeHttpError);
    }

    return fetch(preflightUrl, fetchOptions).then(function() {
      clearTimeout(timeoutId);
      // Use the captured decision: this callback has no NvHTTP receiver.
      if (useNativeWmpHttp) {
        var nativeRequest = window.ESPlusPlayerTransport.openUrl(url, ppkstr, nativeConnectTimeoutMs, nativeTimeoutMs);
        if (typeof onRequestDispatched === 'function') {
          try {
            onRequestDispatched();
          } catch (dispatchCallbackError) {
            console.warn('%c[utils.js, _openUrlWithTimeout]', 'color: gray;', 'Request-dispatched callback failed:', dispatchCallbackError);
          }
        }
        return nativeRequest.then(decodeNativeResponse).catch(normalizeNativeHttpError);
      }

      // EMSS and ordinary UI requests use the original authenticated WASM
      // HTTP bridge. Normal ESPlusPlayer stream requests were routed natively above.
      var wasmRequest = sendMessage('openUrl', [url, ppkstr, binaryResponse === true]);
      if (typeof onRequestDispatched === 'function') {
        try {
          onRequestDispatched();
        } catch (dispatchCallbackError) {
          console.warn('%c[utils.js, _openUrlWithTimeout]', 'color: gray;', 'Request-dispatched callback failed:', dispatchCallbackError);
        }
      }
      return wasmRequest;
    }, function(e) {
      clearTimeout(timeoutId);
      // A timeout or network-level failure (including DNS and connection refused)
      // means the C++ request cannot succeed. Do not block its HTTP queue.
      console.warn('%c[utils.js, _openUrlWithTimeout]', 'color: orange;', 'Skipping unreachable URL after HTTP preflight failure: ' + url, e);
      // Preserve the browser's original network diagnostic while retaining
      // GS_FAILED as a numeric code for the host-state decision logic.
      var preflightError = new Error(
        e && typeof e.message === 'string' ? e.message : String(e));
      preflightError.code = -1;
      preflightError.cause = e;
      preflightError.originalError = e;
      var classifier = window.MoonlightBackendErrors;
      return Promise.reject(classifier && typeof classifier.normalize === 'function'
        ? classifier.normalize(preflightError, 'HTTP_REQUEST_FAILED', 'WASM', 'http-preflight')
        : preflightError);
    });
  },

  // Refreshes the server info using the base URL. This is useful for testing whether we can successfully ping a host at the base URL
  refreshServerInfo: function() {
    return this.refreshServerInfoAtAddress(this.address);
  },

  // Refreshes the server info using a given address. This is useful for testing whether we can successfully ping a host at a given address
  refreshServerInfoAtAddress: function(givenAddress) {
    if (this._pairingInProgress) {
      return Promise.reject(new Error('Host status refresh is suspended during pairing.'));
    }
    var pairingGeneration = this._pairingGeneration;
    var urlAddr = formatAddressForUrl(givenAddress);
    // Unpaired hosts have no established certificate trust, so HTTP is allowed.
    if (this.ppkstr == null) { // No pinned cert
      // Use HTTP if we have no pinned cert
      return this._openUrlWithTimeout('http://' + urlAddr + ':' + this.httpPort + '/serverinfo?' + this._buildUidStr(), this.ppkstr).then(function(retHttp) {
        if (this._pairingInProgress || pairingGeneration !== this._pairingGeneration) {
          return Promise.reject(new Error('Host status refresh was superseded by pairing.'));
        }
        var parsed = this._parseServerInfo(retHttp);
        if (!parsed) { // If that fails
          return Promise.reject("Failed to parse server info from HTTP");
        }
        return parsed;
      }.bind(this));
    }
    // Paired hosts must use HTTPS with the pinned certificate. Do not fall back to unauthenticated HTTP for server metadata.
    return this._openUrlWithTimeout('https://' + urlAddr + ':' + this.httpsPort + '/serverinfo?' + this._buildUidStr(), this.ppkstr).then(function(ret) {
      if (this._pairingInProgress || pairingGeneration !== this._pairingGeneration) {
        return Promise.reject(new Error('Host status refresh was superseded by pairing.'));
      }
      var parsed = this._parseServerInfo(ret);
      if (!parsed) { // If that fails
        console.warn('%c[utils.js, refreshServerInfoAtAddress]', 'color: gray;', 'Warning: Failed to parse server info from HTTPS. Please verify the host is reachable and re-pair the host if necessary!');
        return Promise.reject("Failed to parse server info from HTTPS");
      }
      return parsed;
    }.bind(this), function(error) {
      if (getMoonlightBackendErrorCode(error) === -101) { // GS_CLIENT_CERT_REJECTED
        // The host explicitly rejected this client's certificate. This is an
        // authorization result, not a connectivity failure.
        var pairingStateChanged = this.paired !== false;
        this.paired = false;
        this.online = true;
        this._statusVerified = true;
        if (pairingStateChanged && typeof saveHosts === 'function') {
          saveHosts();
        }
        console.error('%c[utils.js, refreshServerInfoAtAddress]', 'color: gray;', 'Error: The host rejected this client certificate. Re-pairing is required!', this);
      } else if (getMoonlightBackendErrorCode(error) === -100) { // GS_CERT_MISMATCH
        // The server public-key pin changed. This proves reachability, but does
        // not prove that the server revoked this client's pairing credentials.
        this.online = true;
        this._statusVerified = true;
        console.error('%c[utils.js, refreshServerInfoAtAddress]', 'color: gray;', 'Error: The host certificate no longer matches the pinned server key.', this);
      }
      return Promise.reject(error);
    }.bind(this));
  },

  // Called every few seconds to poll the server for updated info
  pollServer: function(onComplete) {
    this._pollCompletionCallbacks.push(onComplete);
    if (this._pairingInProgress) {
      this._pollInProgress = false;
      var pairingCompletion;
      while ((pairingCompletion = this._pollCompletionCallbacks.pop())) pairingCompletion(this);
      return;
    }
    if (this._pollCompletionCallbacks.length > 1) return;
    var pollPairingGeneration = this._pairingGeneration;

    if (typeof hostPollingPausedForNetworkTest !== 'undefined' && hostPollingPausedForNetworkTest === true) {
      this._pollInProgress = false;
      var pausedCompletion;
      while ((pausedCompletion = this._pollCompletionCallbacks.pop())) pausedCompletion(this);
      return;
    }

    if (isInGame === true) {
      this._pollInProgress = false;
      var completion;
      while ((completion = this._pollCompletionCallbacks.pop())) completion(this);
      return;
    }

    this._pollInProgress = true;
    var finishPoll = function() {
      this._pollInProgress = false;
      var completion;
      while ((completion = this._pollCompletionCallbacks.pop())) completion(this);
    }.bind(this);

    this.selectServerAddress(function(successfulAddress) {
      if (this._pairingInProgress || pollPairingGeneration !== this._pairingGeneration) {
        finishPoll();
        return;
      }
      var urlAddr = formatAddressForUrl(successfulAddress);
      this.address = successfulAddress;
      this._baseUrlHttps = 'https://' + urlAddr + ':' + this.httpsPort;
      this._baseUrlHttp = 'http://' + urlAddr + ':' + this.httpPort;

      if (this.paired) {
        if (this._pollCount === 0) updateMacAddress(this);

        // Refresh the selected host's app list periodically only while the Apps
        // grid is actually visible. Host polling must not enumerate apps in Hosts mode.
        if (this._pollCount++ % 10 === 1 &&
            window.api === this && $('#game-grid').is(':visible') &&
            !this._backgroundAppListRefreshInProgress) {
          this._backgroundAppListRefreshInProgress = true;
          this.getAppListWithCacheFlush(true).then(function(appList) {
            if (window.api === this && $('#game-grid').is(':visible') &&
                typeof window.reconcileVisibleAppGrid === 'function') {
              return window.reconcileVisibleAppGrid(this, appList);
            }
          }.bind(this)).catch(function(error) {
            console.warn('%c[utils.js, pollServer]', 'color: gray;', 'Background app-list refresh failed:', error);
          }).finally(function() {
            this._backgroundAppListRefreshInProgress = false;
          }.bind(this));
        }
      }

      this._consecutivePollFailures = 0;
      this.online = true;
      finishPoll();
    }.bind(this), function(error, reachableAddress, candidateFailures) {
      if (this._pairingInProgress || pollPairingGeneration !== this._pairingGeneration) {
        finishPoll();
        return;
      }
      if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) {
        console.warn('%c[utils.js, pollServer]', 'color: orange;',
          'Host address selection failed; original per-address errors are retained:', candidateFailures);
      }
      if (getMoonlightBackendErrorCode(error) === -101 || getMoonlightBackendErrorCode(error) === -100) {
        // refreshServerInfoAtAddress() already updated the shared reachability
        // state. Only -101 changes paired=false; -100 is a server-key pin
        // mismatch and must not be mistaken for client-certificate revocation.
        this._consecutivePollFailures = 0;
        if (reachableAddress) {
          var reachableUrlAddress = formatAddressForUrl(reachableAddress);
          this.address = reachableAddress;
          this._baseUrlHttps = 'https://' + reachableUrlAddress + ':' + this.httpsPort;
          this._baseUrlHttp = 'http://' + reachableUrlAddress + ':' + this.httpPort;
        }
      } else {
        // A single failed connectivity check is enough to mark this host offline.
        // Keep its app-list cache: a transient outage does not make that data stale.
        this._consecutivePollFailures++;
        this.online = false;
      }
      finishPoll();
    }.bind(this));
  },

  // Initially pings the server to try and figure out if it's routable by any means
  selectServerAddress: function(onSuccess, onFailure) {
    // Build a deduplicated, validated list of candidate addresses to try in order.
    var seen = {};
    var candidates = [];

    var addCandidate = function(addr) {
      if (addr && !seen[addr]) { // skip empty strings AND duplicates
        // Skip localhost addresses (127.0.0.1, ::1, etc.) as they're not routable from the client
        if (addr === '127.0.0.1' || addr === '::1' || addr.startsWith('127.') || addr === 'localhost') {
          return;
        }
        seen[addr] = true;
        candidates.push(addr);
      }
    };

    addCandidate(this.address);

    // DNS hostnames are case-insensitive. Try both common local DNS suffixes.
    var normalizedHostname = (this.hostname || '').trim().toLowerCase();
    if (normalizedHostname) {
      var lanHostname = normalizedHostname.endsWith('.lan')
        ? normalizedHostname
        : normalizedHostname.replace(/\.local$/i, '') + '.lan';
      var localHostname = normalizedHostname.endsWith('.local')
        ? normalizedHostname
        : normalizedHostname.replace(/\.lan$/i, '') + '.local';
      addCandidate(lanHostname);
      addCandidate(localHostname);
    }

    addCandidate(this.localAddress);
    addCandidate(this.externalIP);
    addCandidate(this.userEnteredAddress);

    // Preserve every candidate failure intact. Authorization and pin-mismatch
    // failures prove reachability and take precedence for host-state decisions,
    // but the callback also receives the complete per-address failure list.
    var rejectedClientCertificate = null;
    var serverCertificateMismatch = null;
    var candidateFailures = [];
    var tryNext = function(index) {
      if (index >= candidates.length) {
        var selectedFailure = rejectedClientCertificate || serverCertificateMismatch ||
          (candidateFailures.length ? candidateFailures[candidateFailures.length - 1] : null);
        if (selectedFailure) {
          onFailure(selectedFailure.error, selectedFailure.address, candidateFailures);
        } else {
          console.error('%c[utils.js, selectServerAddress]', 'color: gray;', 'Error: Failed to contact the ' + this.hostname + '!', this);
          onFailure(undefined, undefined, candidateFailures);
        }
        return;
      }
      var addr = candidates[index];
      this.refreshServerInfoAtAddress(addr).then(function() {
        onSuccess(addr);
      }.bind(this), function(error) {
        var failure = {address: addr, error: error};
        candidateFailures.push(failure);
        var code = getMoonlightBackendErrorCode(error);
        if (code === -101) rejectedClientCertificate = failure;
        else if (code === -100) serverCertificateMismatch = failure;
        tryNext.call(this, index + 1);
      }.bind(this));
    }.bind(this);

    tryNext(0);
  },

  toString: function() {
    var string = '';
    var privateValue = function(value, key) {
      if (typeof LOG_SHOW_PRIVATE_DATA !== 'undefined' && LOG_SHOW_PRIVATE_DATA) return value;
      return /^(?:externalIP|macAddress)$/i.test(key) ? '--- HIDDEN ---' : value;
    };
    string += 'host name: ' + privateValue(this.hostname, 'hostname') + '\r\n';
    string += 'host address: ' + privateValue(this.address, 'address') + '\r\n';
    string += 'local address: ' + privateValue(this.localAddress, 'localAddress') + '\r\n';
    string += 'external IP: ' + privateValue(this.externalIP, 'externalIP') + '\r\n';
    string += 'mac address: ' + privateValue(this.macAddress, 'macAddress') + '\r\n';
    string += 'https port: ' + this.httpsPort + '\r\n';
    string += 'http port: ' + this.httpPort + '\r\n';
    string += 'external port: ' + this.externalPort + '\r\n';
    string += 'client UID: ' + privateValue(this.clientUid) + '\r\n';
    string += 'server UID: ' + privateValue(this.serverUid) + '\r\n';
    string += 'is paired: ' + this.paired + '\r\n';
    string += 'is online: ' + this.online + '\r\n';
    string += 'number of apps: ' + this.numofapps + '\r\n';
    string += 'current game: ' + this.currentGame + '\r\n';
    string += 'app version: ' + this.appVersion + '\r\n';
    string += 'gfe version: ' + this.gfeVersion + '\r\n';
    string += 'server major version: ' + this.serverMajorVersion + '\r\n';
    string += 'server state: ' + this.serverState + '\r\n';
    string += 'nvidia server software: ' + this.isNvidiaServerSoftware + '\r\n';
    string += 'gpu type: ' + this.gputype + '\r\n';
    string += 'supported display modes: ' + '\r\n';

    for (var displayMode in this.supportedDisplayModes) {
      string += '\t' + displayMode + ': ' + this.supportedDisplayModes[displayMode] + '\r\n';
    }

    return string;
  },

  _parseServerInfo: function(xmlStr) {
    $xml = this._parseXML(xmlStr);
    $root = $xml.find('root');

    if ($root.attr('status_code') != 200) {
      return false;
    }

    if (this.serverUid != $root.find('uniqueid').text().trim() && this.serverUid != '') {
      // If we received a UUID that isn't the one we expected, fail
      return false;
    }

    // Retrieve the hostname and handle name validation
    var serverName = $root.find('hostname').text().trim();
    if (serverName != '') {
      // DNS names are case-insensitive; keep the hostname normalized for lookups and logs.
      this.hostname = serverName;
    } else {
      this.hostname = 'UNKNOWN';
    }

    // UUID is mandatory to determine which machine is responding
    this.serverUid = $root.find('uniqueid').text().trim();

    // Retrieve the local IP address and MAC address of the host
    this.localAddress = $root.find('LocalIP').text().trim();

    // Retrieve the MAC address of the host (required for Wake-on-LAN)
    var macAddr = $root.find('mac').text().trim();
    if (macAddr) {
      this.macAddress = macAddr;
    }

    // This is an extension which is not present in GFE. It is present for Sunshine to be able
    // to support dynamic HTTP WAN ports without requiring the user to manually enter the port.
    this.externalPort = parseInt($root.find('ExternalPort').text().trim(), 10);
    this.httpsPort = parseInt($root.find('HttpsPort').text().trim(), 10);

    // This is not present in newer GFE versions
    var externIP = $root.find('ExternalIP').text().trim();
    if (externIP) {
      // Don't overwrite the external IP we found via STUN
      this.externalIP = externIP;
    }

    // These are present in all supported GFE versions
    // Pairing itself is authoritative while a fresh pairing transaction is
    // running. Do not let a concurrent/stale serverinfo response restore the
    // previous paired state before the new HTTPS challenge succeeds.
    if (!this._pairingInProgress) {
      this.paired = $root.find('PairStatus').text().trim() == 1;
    }
    this.appVersion = $root.find('appversion').text().trim();
    this.serverMajorVersion = parseInt(this.appVersion.substring(0, 1), 10);

    // This wasn't present on old GFE versions
    this.serverCodecModeSupport = parseInt($root.find('ServerCodecModeSupport').text().trim(), 10);

    // Optional paired-client hardware metrics extension (Vibeshine-compatible hosts).
    // Missing or malformed values mean the host does not advertise the capability.
    var hardwareMetricsVersion = parseInt($root.find('HardwareMetricsVersion').text().trim(), 10);
    this.hardwareMetricsVersion = Number.isFinite(hardwareMetricsVersion) && hardwareMetricsVersion > 0
      ? hardwareMetricsVersion : 0;

    try {
      // These aren't critical for functionality, and don't necessarily exist in older GFE versions
      this.gfeVersion = $root.find('GfeVersion').text().trim();
      this.gputype = $root.find('gputype').text().trim();
      this.numofapps = $root.find('numofapps').text().trim();
      // Now for the hard part: parsing the supported streaming
      $root.find('DisplayMode').each(function(index, value) { // For each resolution: FPS object
        var yres = parseInt($(value).find('Height').text());
        var xres = parseInt($(value).find('Width').text());
        var fps = parseInt($(value).find('RefreshRate').text());
        if (!this.supportedDisplayModes[yres + ':' + xres]) {
          this.supportedDisplayModes[yres + ':' + xres] = [];
        }
        if (!this.supportedDisplayModes[yres + ':' + xres].includes(fps)) {
          this.supportedDisplayModes[yres + ':' + xres].push(fps);
        }
      }.bind(this));
    } catch (err) {
      // We don't need this data, so no error handling necessary
    }

    var serverStatus = $root.find('state').text().trim();
    if (serverStatus) {
      this.serverState = serverStatus;
      // Detect GFE by its historical "MJOLNIR" codename, which was never used by any third-party server
      this.isNvidiaServerSoftware = serverStatus.includes('MJOLNIR');
    }

    // GFE 2.8 started keeping current game set to the last game played. As a result, it no longer
    // has the semantics that its name would indicate. To contain the effects of this change as much
    // as possible, we'll force the current game to zero if the server isn't in a streaming session.
    if (serverStatus.endsWith('_SERVER_BUSY')) {
      this.currentGame = parseInt($root.find('currentgame').text().trim(), 10);
    } else {
      this.currentGame = 0;
    }

    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) {
      var displayModeCount = Object.keys(this.supportedDisplayModes).length;
      var serverType = this.isNvidiaServerSoftware ? 'NVIDIA GameStream' : 'Sunshine-compatible';
      var serverSummary = 'Host response parsed: ' + this.hostname +
        ' | ' + serverType +
        ' | app version: ' + (this.appVersion || 'unknown') +
        (this.gfeVersion ? ' | GFE version: ' + this.gfeVersion : '') +
        ' | paired: ' + (this.paired ? 'yes' : 'no') +
        ' | state: ' + (this.serverState || 'unknown') +
        ' | apps: ' + (this.numofapps || 'unknown') +
        ' | display modes: ' + displayModeCount;
      console.log('%c[utils.js, _parseServerInfo]', 'color: gray;', serverSummary);
    }

    return true;
  },

  getAppById: function(appId) {
    return this.getAppList().then(function(list) {
      var retApp = null;

      list.some(function(app) {
        if (app.id == appId) {
          retApp = app;
          return true;
        }
        return false;
      });

      return retApp;
    });
  },

  getAppByName: function(appName) {
    return this.getAppList().then(function(list) {
      var retApp = null;

      list.some(function(app) {
        if (app.title == appName) {
          retApp = app;
          return true;
        }
        return false;
      });

      return retApp;
    });
  },

  // Runs an indicative host-to-client download test using the host's existing app assets.
  // The first complete pass establishes the asset set; only subsequent downloads are measured.
  runNetworkTest: function(durationMs, onProgress, shouldCancel) {
    var self = this;
    var duration = Math.max(1000, Number(durationMs) || 30000);
    var appIds = [];
    var baselineIds = [];
    var totalBytes = 0;
    var successfulRequests = 0;
    var failedRequests = 0;
    var passRates = [];
    var passStartedAt = 0;
    var passBytes = 0;
    var passCount = 0;
    var responseTimeTotalMs = 0;
    var responseTimeSamples = 0;
    var startedAt = 0;
    var deadline = 0;
    var baselineBytes = 0;
    var baselineErrors = 0;

    var isCancelled = function() {
      return typeof shouldCancel === 'function' && shouldCancel();
    };

    var report = function(extra) {
      var elapsedMs = startedAt ? Math.max(1, performance.now() - startedAt) : 0;
      var result = {
        elapsedMs: elapsedMs,
        bytes: totalBytes,
        successfulRequests: successfulRequests,
        failedRequests: failedRequests,
        averageMbps: elapsedMs > 0 ? totalBytes * 8 / (elapsedMs * 1000) : 0,
        averageLatencyMs: responseTimeSamples > 0 ? responseTimeTotalMs / responseTimeSamples : null,
        minPassMbps: passRates.length ? Math.min.apply(Math, passRates) : 0,
        maxPassMbps: passRates.length ? Math.max.apply(Math, passRates) : 0,
        passCount: passCount
      };
      if (extra) Object.keys(extra).forEach(function(key) { result[key] = extra[key]; });
      if (typeof onProgress === 'function') onProgress(result);
      return result;
    };

    // Use the same one-shot HTTP request path as the rest of the application.
    var requestAsset = function(appId) {
      var url = self._baseUrlHttps + '/appasset?' + self._buildUidStr() +
        '&appid=' + encodeURIComponent(appId) + '&AssetType=2&AssetIdx=0';
      var requestStartedAt = performance.now();
      var assetRequest = requiresNativeWmpApplicationBackend()
        ? self._openUrlWithTimeout(url, self.ppkstr, null, true)
        : sendMessage('openUrl', [url, self.ppkstr, true]);
      return assetRequest.then(function(buffer) {
        validateBinaryHttpResponse(buffer);
        var elapsedMs = Math.max(0, performance.now() - requestStartedAt);
        var byteLength = buffer && typeof buffer.byteLength === 'number'
          ? buffer.byteLength
          : (buffer && typeof buffer.length === 'number' ? buffer.length : 0);
        if (byteLength <= 0) throw new Error('Empty app asset response');
        return { byteLength: byteLength, elapsedMs: elapsedMs };
      }).catch(function(error) {
        if (!error || typeof error !== 'object') error = new Error(String(error));
        error.elapsedMs = Math.max(0, performance.now() - requestStartedAt);
        throw error;
      });
    };

    if (!self._baseUrlHttps || !self.ppkstr) {
      return Promise.reject(new Error('The host must be online and paired before running the network test.'));
    }

    return self.getAppListWithCacheFlush(true).then(function(apps) {
      appIds = (Array.isArray(apps) ? apps : []).map(function(app) {
        return Number(app && app.id);
      }).filter(function(id, index, ids) {
        return Number.isInteger(id) && id > 0 && ids.indexOf(id) === index;
      });
      // The temporary app-list objects are no longer needed. The shared app-list
      // cache is deliberately not populated by this request.
      if (Array.isArray(apps)) apps.length = 0;

      if (!appIds.length) throw new Error('The host did not return any applications to test.');

      var baselineIndex = 0;
      var downloadBaselineNext = function() {
        if (isCancelled() || baselineIndex >= appIds.length) return Promise.resolve();
        var appId = appIds[baselineIndex++];
        return requestAsset(appId).then(function(response) {
          baselineIds.push(appId);
          baselineBytes += response.byteLength;
        }, function(error) {
          baselineErrors++;
          console.warn('%c[utils.js, runNetworkTest]', 'color: gray;', 'Initial app asset download failed for app ID ' + appId + ':', error);
        }).then(downloadBaselineNext);
      };

      return downloadBaselineNext().then(function() {
        if (isCancelled()) {
          return report({
            completed: true,
            cancelled: true,
            measurementStarted: false,
            baselineBytes: baselineBytes,
            baselineAssetCount: baselineIds.length,
            baselineErrors: baselineErrors
          });
        }
        if (baselineErrors > 0 || !baselineIds.length) {
          throw new Error('The required data could not be retrieved from the host. The test has been aborted.');
        }

        // Start the timed measurement only after every baseline asset is available.
        startedAt = performance.now();
        deadline = startedAt + duration;
        passStartedAt = startedAt;
        report({
          started: true,
          measurementStarted: true,
          baselineBytes: baselineBytes,
          baselineAssetCount: baselineIds.length,
          baselineErrors: baselineErrors
        });

        var assetIndex = 0;
        var downloadMeasuredNext = function() {
          if (isCancelled() || performance.now() >= deadline) return Promise.resolve();
          var appId = baselineIds[assetIndex++];

          return requestAsset(appId).then(function(response) {
            totalBytes += response.byteLength;
            passBytes += response.byteLength;
            successfulRequests++;
            responseTimeTotalMs += response.elapsedMs;
            responseTimeSamples++;
          }, function(error) {
            failedRequests++;
            if (Number.isFinite(error.elapsedMs)) {
              responseTimeTotalMs += error.elapsedMs;
              responseTimeSamples++;
            }
            console.warn('%c[utils.js, runNetworkTest]', 'color: gray;', 'Measured app asset download failed for app ID ' + appId + ':', error);
          }).then(function() {
            if (assetIndex >= baselineIds.length) {
              var passNow = performance.now();
              var passElapsed = Math.max(1, passNow - passStartedAt);
              passRates.push(passBytes * 8 / (passElapsed * 1000));
              passCount++;
              passBytes = 0;
              passStartedAt = passNow;
              assetIndex = 0;
            }
            report({
              currentAsset: assetIndex,
              totalAssets: baselineIds.length,
              baselineBytes: baselineBytes,
              baselineAssetCount: baselineIds.length,
              baselineErrors: baselineErrors
            });
            return downloadMeasuredNext();
          });
        };

        return downloadMeasuredNext().then(function() {
          return report({
            completed: true,
            cancelled: isCancelled(),
            measurementStarted: true,
            baselineBytes: baselineBytes,
            baselineAssetCount: baselineIds.length,
            baselineErrors: baselineErrors
          });
        });
      });
    }).finally(function() {
        // Release all test-only collections and counters on success, cancellation,
        // or failure. No app-list or image data is persisted by this test.
        appIds.length = 0;
        baselineIds.length = 0;
        passRates.length = 0;
        totalBytes = 0;
        successfulRequests = 0;
        failedRequests = 0;
        responseTimeTotalMs = 0;
        responseTimeSamples = 0;
        passBytes = 0;
      });
  },

  getAppListWithCacheFlush: function(skipMemoryCache) {
    var appListUrl = this._baseUrlHttps + '/applist?' + this._buildUidStr();
    var appListRequest = (requiresNativeWmpApplicationBackend() || this._useNativeWmpStreamHttp === true)
      ? this._openUrlWithTimeout(appListUrl, this.ppkstr, null, false)
      : sendMessage('openUrl', [appListUrl, this.ppkstr, false]);
    return appListRequest.catch(error => {
      throw error;
    }).then(function(ret) {
      var $xml = this._parseXML(ret);
      var $root = $xml.find('root');

      if ($root.attr('status_code') != 200) {
        var statusCode = $root.attr('status_code');
        console.error('%c[utils.js, getAppListWithCacheFlush]', 'color: gray;', 'Error: Failed to request app list: ', statusCode);
        throw new Error('The host rejected the app-list request (status ' + statusCode + ').');
      }

      var rootElement = $xml.find('root')[0];
      var appElements = rootElement.getElementsByTagName('App');
      var appList = [];

      for (var i = 0, len = appElements.length; i < len; i++) {
        appList.push({
          id: parseInt(appElements[i].getElementsByTagName('ID')[0].textContent.trim(), 10),
          title: appElements[i].getElementsByTagName('AppTitle')[0].textContent.trim(),
        });
      }

      if (skipMemoryCache !== true) this._memCachedApplist = appList;
      console.log('%c[utils.js, getAppListWithCacheFlush]', 'color: gray;', 'App list requested successfully.');

      return appList;
    }.bind(this));
  },

  getAppList: function() {
    if (this._memCachedApplist) {
      return new Promise(function(resolve, reject) {
        console.log('%c[utils.js, getAppList]', 'color: gray;', 'Returning memory-cached apps list.');
        resolve(this._memCachedApplist);
        return;
      }.bind(this));
    }

    return this.getAppListWithCacheFlush();
  },

  // Returns original PNG box art for the main app grid and generates a neutral,
  // age-appropriate 16:9 JPEG thumbnail for Smart Hub Preview. The thumbnail is
  // saved in Documents so the background service can serve it over local HTTP.
  getBoxArt: function(appId, forceRefresh) {
    return new Promise(function(resolve, reject) {
      // Store the original PNG box art in the private directory
      var boxArtDir = 'wgt-private/' + this.hostname;
      var boxArtFileName = 'boxart-' + appId + '.png';

      var self = this;
      
      var fetchBoxArt = function() {
        // Fetch the new box art from the network
        var boxArtUrl = self._baseUrlHttps + '/appasset?' + self._buildUidStr() + '&appid=' + appId + '&AssetType=2&AssetIdx=0';
        var boxArtRequest = requiresNativeWmpApplicationBackend()
          ? self._openUrlWithTimeout(boxArtUrl, self.ppkstr, null, true)
          : sendMessage('openUrl', [boxArtUrl, self.ppkstr, true]);
        boxArtRequest.then(function(boxArtBuffer) {
          try {
            boxArtBuffer = validateBinaryHttpResponse(boxArtBuffer);
          } catch (validationError) {
            reject(validationError);
            return;
          }
          // Convert the binary response into a Blob so it can be converted to a data URL
          var blob = new Blob([boxArtBuffer], { type: 'image/png' });
          var reader = new FileReader();

          // Convert the fetched PNG into a data URL for display and caching
          reader.onloadend = function() {
            var dataUrl = reader.result;
            console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Caching network-fetched box art: ', appId);

            // The original PNG must be cached successfully before this card is considered ready.
            try {
              tizen.filesystem.createDirectory(boxArtDir, true);
              var fileHandleWrite = tizen.filesystem.openFile(boxArtDir + '/' + boxArtFileName, 'w');
              try {
                fileHandleWrite.writeData(boxArtBuffer);
              } finally {
                fileHandleWrite.close();
              }
              console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Saved original PNG box art: ' + boxArtFileName);
            } catch (error) {
              console.error('%c[utils.js, getBoxArt]', 'color: gray;', 'Error: Failed to cache original box art in ' + boxArtDir + ' for app ID ' + appId + ': ' + error.message);
              reject(error);
              return;
            }

            // Generate and save the optimized JPEG preview box art asynchronously from network.
            // The original PNG box art can be returned immediately without waiting for preview generation.
            var previewPromise = self.generatePreviewImage(dataUrl, appId).then(function(previewDataUrl) {
              var saved = previewDataUrl ? self.savePreviewImage(appId, previewDataUrl) : false;
              setPreviewImageStatus(getSmartHubPreviewFileName(self.serverUid, appId), saved === true);
              return saved === true;
            }, function(error) {
              setPreviewImageStatus(getSmartHubPreviewFileName(self.serverUid, appId), false);
              console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Failed to generate Smart Hub Preview thumbnail from network for app ID ' + appId + ': ' + error);
              return false;
            });

            if (!window.previewPromises) {
              window.previewPromises = [];
            }
            window.previewPromises.push(previewPromise);

            resolve(dataUrl);
          };

          reader.readAsDataURL(blob);
        }, function(error) {
          console.error('%c[utils.js, getBoxArt]', 'color: gray;', 'Error: Failed to retrieve original box art from network: ', error);
          reject(error);
        });
      };

      // Manual regeneration bypasses both local artwork caches for this host/app.
      // Normal calls retain the existing cache-first behavior.
      if (forceRefresh === true) {
        self.invalidateBoxArt(appId);
        fetchBoxArt();
        return;
      }

      // Try to load the cached original box art from private storage
      try {
        // Open the cached original PNG box art for reading
        var fileHandleRead = tizen.filesystem.openFile(boxArtDir + '/' + boxArtFileName, 'r');
        // Read the binary PNG data from the file (returns Blob)
        var fileContentInBlob = fileHandleRead.readBlob();
        // Close the file after the binary data has been read
        fileHandleRead.close();
        
        // Guard against empty/corrupt cached files
        if (!fileContentInBlob || fileContentInBlob.size === 0) {
          throw new Error('Cached original box art file is empty.');
        }

        var processBoxArt = function() {
          var reader = new FileReader();
          reader.onloadend = function() {
            var dataUrl = reader.result;
            console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Returning storage-cached box art: ', appId);

            // Check whether an optimized Smart Hub Preview has already been cached
            var previewFileName = getSmartHubPreviewFileName(self.serverUid, appId);
            var previewFilePath = 'documents/' + previewFileName;

            // Try to open the cached preview box art to determine whether it already exists
            try {
              // Open the cached preview file to check whether it already exists
              var previewFileHandle = tizen.filesystem.openFile(previewFilePath, 'r');
              previewFileHandle.close();
              setPreviewImageStatus(previewFileName, true);

              console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Smart Hub Preview box art file already cached: ' + previewFileName);
              // The preview already exists, so no additional processing is required
              resolve(dataUrl);
              return;
            } catch (previewReadError) {
              // The preview box art file does not exist, so generate it from the original box art
              console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Smart Hub Preview box art file not found, generating: ' + previewFileName);
            }

            // Generate and save the optimized JPEG preview box art asynchronously from storage.
            // The original PNG box art can be returned immediately without waiting for preview generation.
            var previewPromise = self.generatePreviewImage(dataUrl, appId).then(function(previewDataUrl) {
              var saved = previewDataUrl ? self.savePreviewImage(appId, previewDataUrl) : false;
              setPreviewImageStatus(getSmartHubPreviewFileName(self.serverUid, appId), saved === true);
              return saved === true;
            }, function(error) {
              setPreviewImageStatus(getSmartHubPreviewFileName(self.serverUid, appId), false);
              console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Failed to generate Smart Hub Preview thumbnail from storage for app ID ' + appId + ': ' + error);
              return false;
            });

            if (!window.previewPromises) {
              window.previewPromises = [];
            }
            window.previewPromises.push(previewPromise);

            resolve(dataUrl);
          };
          
          // Ensure proper MIME type so the data URL is recognized as an image
          var typedBlob = new Blob([fileContentInBlob], { type: 'image/png' });
          reader.readAsDataURL(typedBlob);
        };

        // Sunshine's default box.png hash
        var sunshineDefaultBoxArtHash = 'd9164ebd069b5f735eb8efc557801778498da37f572ef70e3d35604739e6c613';
        
        if (window.crypto && window.crypto.subtle && window.crypto.subtle.digest) {
          var hashReader = new FileReader();
          hashReader.onloadend = function() {
            var buffer = hashReader.result;
            window.crypto.subtle.digest('SHA-256', buffer).then(function(hashBuffer) {
              var hashArray = Array.from(new Uint8Array(hashBuffer));
              var hashHex = hashArray.map(function(b) { 
                var hex = b.toString(16);
                return hex.length === 1 ? '0' + hex : hex;
              }).join('');
              
              if (hashHex === sunshineDefaultBoxArtHash) {
                console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Detected Sunshine default box art. Forcing redownload for app ID ' + appId);
                try {
                  tizen.filesystem.deleteFile(boxArtDir + '/' + boxArtFileName);
                } catch(error) {
                  console.error('%c[utils.js, getBoxArt]', 'color: gray;', 'Error: Failed to delete original box art file ' + boxArtFileName + ': ' + error.message);
                }
                var previewFileName = getSmartHubPreviewFileName(self.serverUid, appId);
                try {
                  tizen.filesystem.deleteFile('documents/' + previewFileName);
                } catch(error) {
                  console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Failed to delete cached preview box art file ' + previewFileName + ': ' + error.message);
                }
                fetchBoxArt();
              } else {
                processBoxArt();
              }
            }).catch(function(err) {
              console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Hash computation failed, proceeding with cached file', err);
              processBoxArt();
            });
          };
          hashReader.readAsArrayBuffer(fileContentInBlob);
        } else {
          // If crypto.subtle is not available, just process the cached file
          processBoxArt();
        }

      } catch (readError) {
        // The original PNG box art is not available locally, so fetch it from the host
        console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Could not read cached box art from internal storage!', readError.message);
        fetchBoxArt();
      }
    }.bind(this));
  },

  // Remove one app's original and Smart Hub Preview artwork when validation fails.
  // The next app-list load will fetch the original image again from the host.
  invalidateBoxArt: function(appId) {
    var boxArtPath = 'wgt-private/' + this.hostname + '/boxart-' + appId + '.png';
    var previewFileName = getSmartHubPreviewFileName(this.serverUid, appId);
    var previewPath = 'documents/' + previewFileName;

    try {
      tizen.filesystem.deleteFile(boxArtPath);
      console.log('%c[utils.js, invalidateBoxArt]', 'color: gray;', 'Removed invalid cached box art: ' + boxArtPath);
    } catch (error) {
      console.warn('%c[utils.js, invalidateBoxArt]', 'color: gray;', 'Could not remove cached box art ' + boxArtPath + ': ' + error.message);
    }

    try {
      tizen.filesystem.deleteFile(previewPath);
      console.log('%c[utils.js, invalidateBoxArt]', 'color: gray;', 'Removed associated Preview image: ' + previewPath);
    } catch (error) {
      // The Preview file may not exist or may already have been removed.
    }

    if (window.previewImageStatus) {
      setPreviewImageStatus(previewFileName, false);
    }
  },

  // Clears cached box art and preview images from local storage.
  // Removes the private box art directory and preview files from the public documents directory.
  clearBoxArt: function() {
    return new Promise(function(resolve, reject) {
      var boxArtDir = 'wgt-private/' + this.hostname; // Private storage directory for original box art
      var previewBoxArtDir = 'documents'; // Public storage directory so the background service can read it

      // Delete the original box art directory from private storage
      try {
        tizen.filesystem.deleteDirectory(boxArtDir, true);
        console.log('%c[utils.js, clearBoxArt]', 'color: gray;', 'Cleared original box art files from ' + boxArtDir);
      } catch (error) {
        // The directory may not exist if no original box art has been cached
        console.error('%c[utils.js, clearBoxArt]', 'color: gray;', 'Error: Failed to clear original box art files from ' + boxArtDir + ': ' + error.message);
      }

      // Delete the preview box art images from public storage
      try {
        // List the contents of the public documents directory before removing cached preview files.
        // Tizen 5.0+ listDirectory() returns an array of DOMString filenames.
        tizen.filesystem.listDirectory(previewBoxArtDir, function(files) {
          var deleteCount = 0;

          // Check each entry for a cached preview box art image
          if (files && files.length > 0) {
            // Iterate through all files in the public documents directory
            for (var i = 0; i < files.length; i++) {
              // Safely check if the directory entry is a valid string
              if (files[i] && typeof files[i] === 'string') {
                var filename = files[i];
                // Check if the filename matches the patterns for cached preview box art images
                if ((filename.startsWith('boxart-') && filename.endsWith('.png')) || (filename.startsWith('preview-') && filename.endsWith('.jpg'))) {
                  try {
                    // Delete the matching cached preview box art files from public storage
                    tizen.filesystem.deleteFile(previewBoxArtDir + '/' + filename);
                    deleteCount++;
                  } catch(error) {
                    console.warn('%c[utils.js, clearBoxArt]', 'color: gray;', 'Warning: Failed to delete cached preview box art file ' + filename + ': ' + error.message);
                  }
                }
              }
            }
          }
          console.log('%c[utils.js, clearBoxArt]', 'color: gray;', 'Cleared ' + deleteCount + ' cached preview box art files from ' + previewBoxArtDir);
          resolve();
        }.bind(this), function(error) {
          console.warn('%c[utils.js, clearBoxArt]', 'color: gray;', 'Warning: Could not list documents directory to clear cached preview box art files: ' + error.message);
          resolve();
        });
      } catch (error) {
        console.error('%c[utils.js, clearBoxArt]', 'color: gray;', 'Error: Failed to clear cached preview box art files: ' + error.message);
        reject(error);
      }
    }.bind(this));
  },

  // Generates a 2:3 JPEG preview image from the original box art.
  // The image is progressively compressed and resized until it fits within the
  // maximum file size allowed for Smart Hub Preview, while preserving a minimum
  // image size for small source images.
  generatePreviewImage: function(dataUrl, appId) {
    return new Promise(function(resolve) {
      var MAX_FILE_SIZE = 350 * 1024;
      var MIN_QUALITY = 0.25;
      var QUALITY_STEP = 0.05;
      var SCALE_STEP = 0.9;
      var MIN_SCALE_WIDTH = 100;
      var MIN_SCALE_HEIGHT = 100;
      var TARGET_ASPECT_RATIO = 2 / 3;

      // Create an image element to decode the original box art
      var image = new Image();

      // Process the decoded image once it has finished loading
      image.onload = function() {
        var processingStartedAt = window.performance && typeof window.performance.now === 'function'
          ? window.performance.now() : Date.now();
        var getProcessingDuration = function() {
          var now = window.performance && typeof window.performance.now === 'function'
            ? window.performance.now() : Date.now();
          return Number((now - processingStartedAt).toFixed(2));
        };
        try {
          // Get the source image dimensions
          var sourceWidth = image.naturalWidth || image.width;
          var sourceHeight = image.naturalHeight || image.height;

          // Ensure the image has valid dimensions before processing
          if (!sourceWidth || !sourceHeight) {
            console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Invalid image dimensions for app ID ' + appId + ' (processingMs=' + getProcessingDuration() + ').');
            resolve(null);
            return;
          }

          // Center-crop the original box art to the required 2:3 tile ratio.
          var sourceX = 0;
          var sourceY = 0;
          var sourceCropWidth = sourceWidth;
          var sourceCropHeight = sourceHeight;
          var sourceAspectRatio = sourceWidth / sourceHeight;

          if (sourceAspectRatio > TARGET_ASPECT_RATIO) {
            sourceCropWidth = Math.round(sourceHeight * TARGET_ASPECT_RATIO);
            sourceX = Math.floor((sourceWidth - sourceCropWidth) / 2);
          } else if (sourceAspectRatio < TARGET_ASPECT_RATIO) {
            sourceCropHeight = Math.round(sourceWidth / TARGET_ASPECT_RATIO);
            sourceY = Math.floor((sourceHeight - sourceCropHeight) / 2);
          }

          var width = sourceCropWidth;
          var height = sourceCropHeight;

          // Create a canvas used to resize and convert the box art to JPEG
          var canvas = document.createElement('canvas');
          var context = canvas.getContext('2d');

          if (!context) {
            console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Unable to create canvas context for app ID ' + appId + ' (processingMs=' + getProcessingDuration() + ').');
            resolve(null);
            return;
          }

          // Try progressively smaller images until the file size limit is met
          while (true) {
            canvas.width = width;
            canvas.height = height;

            // Draw the centered 2:3 source crop at the current output dimensions
            context.drawImage(image, sourceX, sourceY, sourceCropWidth, sourceCropHeight, 0, 0, width, height);

            // Try reducing JPEG quality before reducing the image dimensions
            var quality = 0.85;

            // Try progressively lower quality levels until the file size limit is met
            while (quality >= MIN_QUALITY) {
              var jpegDataUrl = canvas.toDataURL('image/jpeg', quality);
              var base64Data = jpegDataUrl.split(',')[1];
              var fileSize = Math.floor(base64Data.length * 3 / 4); // Base64 represents 3 bytes per 4 characters

              // Return the first image that meets the file size limit
              if (fileSize <= MAX_FILE_SIZE) {
                console.log('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Created preview image for app ID ' +
                appId + ': ' + Math.round(fileSize / 1024) + ' KB (' + width + 'x' + height + ', 2:3, quality ' + quality.toFixed(2) + ', processingMs=' + getProcessingDuration() + ')');
                resolve(jpegDataUrl);
                return;
              }

              // Lower the JPEG quality before attempting to reduce the image dimensions
              quality -= QUALITY_STEP;
            }

            // Stop shrinking once the minimum scaling dimensions have been reached.
            // The current dimensions have already been tested at all supported
            // quality levels before exiting.
            if (width <= MIN_SCALE_WIDTH || height <= MIN_SCALE_HEIGHT) {
              break;
            }

            // Quality reduction was not enough, so reduce the dimensions and try again
            width = Math.round(width * SCALE_STEP);
            height = Math.round(height * SCALE_STEP);
          }

          console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Error: Unable to create preview image within the size limit for app ID ' + appId + ' (processingMs=' + getProcessingDuration() + ').');
          resolve(null);
        } catch (error) {
          console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Error: Failed to generate preview image for app ID ' + appId + ' after ' + getProcessingDuration() + ' ms: ' + error.message);
          resolve(null);
        }
      };

      // Handle failures when the original box art cannot be decoded
      image.onerror = function() {
        console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Error: Failed to decode box art for app ID ' + appId);
        resolve(null);
      };

      // Start loading the original box art from the provided data URL
      image.src = dataUrl;
    });
  },

  // Saves the generated JPEG preview image to the public documents directory.
  // The data URL is converted to binary data before being written to local storage.
  savePreviewImage: function(appId, previewDataUrl) {
    var saveStartedAt = window.performance && typeof window.performance.now === 'function'
      ? window.performance.now() : Date.now();
    var getSaveDuration = function() {
      var now = window.performance && typeof window.performance.now === 'function'
        ? window.performance.now() : Date.now();
      return Number((now - saveStartedAt).toFixed(2));
    };
    try {
      // Build the filename and path used by the local HTTP server
      var filename = getSmartHubPreviewFileName(this.serverUid, appId);
      var filePath = 'documents/' + filename;

      // Extract the Base64 payload from the data URL and convert it to binary data
      var base64Payload = previewDataUrl.split(',')[1];
      var binaryStr = atob(base64Payload);
      var bytes = new Uint8Array(binaryStr.length);

      // Convert the binary string into a byte array for the Tizen file API
      for (var i = 0; i < binaryStr.length; i++) {
        bytes[i] = binaryStr.charCodeAt(i);
      }

      // Open the preview file for writing
      var fileHandle = tizen.filesystem.openFile(filePath, 'w');

      try {
        // Write the JPEG data to local storage
        fileHandle.writeData(bytes);
      } finally {
        // Always close the file handle, even if writing fails
        fileHandle.close();
      }

      console.log('%c[utils.js, savePreviewImage]', 'color: gray;', 'Saved preview image: ' + filePath + ' (' + Math.round(bytes.length / 1024) + ' KB, saveMs=' + getSaveDuration() + ')');
      return true;
    } catch (error) {
      console.warn('%c[utils.js, savePreviewImage]', 'color: gray;', 'Warning: Failed to save preview image after ' + getSaveDuration() + ' ms: ' + error.message);
      return false;
    }
  },

  launchApp: function(appId, mode, sops, rikey, rikeyid, enableHdr, localAudio, surroundAudioInfo, gamepadMask, continuousAudio) {
    var launchUrl = this._baseUrlHttps + '/launch?' + this._buildUidStr() + '&appid=' + appId + '&mode=' + mode +
      '&additionalStates=1&sops=' + sops + '&rikey=' + rikey + '&rikeyid=' + rikeyid + '&hdrMode=' + enableHdr +
      '&localAudioPlayMode=' + localAudio + '&surroundAudioInfo=' + surroundAudioInfo +
      '&remoteControllersBitmap=' + gamepadMask + '&gcmap=' + gamepadMask + (continuousAudio ? '&continuousAudio=1' : '');

    // An ESPlusPlayer stream uses the native HTTP client for /launch after its
    // TLS identity has been initialized by WMP httpInit().
    var nativeOnly = requiresNativeWmpApplicationBackend();
    var useNativeWmpHttp = nativeOnly || (
      (this._useNativeWmpStreamHttp === true ||
       (window._directSmartHubLaunch &&
        typeof window.getSelectedStreamingEngine === 'function' &&
        window.getSelectedStreamingEngine() === 'ESPLUSPLAYER')) &&
      window.ESPlusPlayerTransport &&
      typeof window.ESPlusPlayerTransport.openUrl === 'function'
    );

    return useNativeWmpHttp
      ? this._openUrlWithTimeout(launchUrl, this.ppkstr)
      : sendMessage('openUrl', [launchUrl, this.ppkstr, false]);
  },

  resumeApp: function(mode, sops, rikey, rikeyid, enableHdr, localAudio, surroundAudioInfo, gamepadMask, continuousAudio) {
    var resumeUrl = this._baseUrlHttps + '/resume?' + this._buildUidStr() + '&mode=' + mode +
      '&additionalStates=1&sops=' + sops + '&rikey=' + rikey + '&rikeyid=' + rikeyid + '&hdrMode=' + enableHdr +
      '&localAudioPlayMode=' + localAudio + '&surroundAudioInfo=' + surroundAudioInfo +
      '&remoteControllersBitmap=' + gamepadMask + '&gcmap=' + gamepadMask + (continuousAudio ? '&continuousAudio=1' : '');

    // An active normal ESPlusPlayer stream and a cold Smart Hub launch both
    // use the authenticated native WMP HTTP client for /resume.
    var nativeOnly = requiresNativeWmpApplicationBackend();
    var useNativeWmpHttp = nativeOnly || (
      (this._useNativeWmpStreamHttp === true ||
       (window._directSmartHubLaunch &&
        typeof window.getSelectedStreamingEngine === 'function' &&
        window.getSelectedStreamingEngine() === 'ESPLUSPLAYER')) &&
      window.ESPlusPlayerTransport &&
      typeof window.ESPlusPlayerTransport.openUrl === 'function'
    );

    return useNativeWmpHttp
      ? this._openUrlWithTimeout(resumeUrl, this.ppkstr)
      : sendMessage('openUrl', [resumeUrl, this.ppkstr, false]);
  },

  quitApp: function(onRequestDispatched, skipServerInfoRefresh) {
    var cancelUrl = this._baseUrlHttps + '/cancel?' + this._buildUidStr();

    // An active normal ESPlusPlayer stream and a cold Smart Hub launch both
    // use native WMP HTTP for /cancel before the session is released.
    var nativeOnly = requiresNativeWmpApplicationBackend();
    var useNativeWmpHttp = nativeOnly || (
      (this._useNativeWmpStreamHttp === true ||
       (window._directSmartHubLaunch &&
        typeof window.getSelectedStreamingEngine === 'function' &&
        window.getSelectedStreamingEngine() === 'ESPLUSPLAYER')) &&
      window.ESPlusPlayerTransport &&
      typeof window.ESPlusPlayerTransport.openUrl === 'function'
    );

    var quitRequest;
    if (useNativeWmpHttp) {
      quitRequest = this._openUrlWithTimeout(cancelUrl, this.ppkstr, onRequestDispatched);
    } else {
      quitRequest = sendMessage('openUrl', [cancelUrl, this.ppkstr, false]);
      if (typeof onRequestDispatched === 'function') {
        try {
          onRequestDispatched();
        } catch (dispatchCallbackError) {
          console.warn('%c[utils.js, quitApp]', 'color: gray;', 'Request-dispatched callback failed:', dispatchCallbackError);
        }
      }
    }

    if (skipServerInfoRefresh === true) {
      return quitRequest;
    }

    // Refresh server info only after the cancellation request has completed.
    return quitRequest.then(function() {
      return this.refreshServerInfo();
    }.bind(this));
  },

  updateExternalAddressIP4: function() {
    console.log('%c[utils.js, updateExternalAddressIP4]', 'color: gray;', 'Looking for the external IPv4 address of ' + this.hostname + '...');
    var stunRequest = requiresNativeWmpApplicationBackend()
      ? (!window.ESPlusPlayerTransport || typeof window.ESPlusPlayerTransport.stun !== 'function'
        ? Promise.reject(new Error('The native WMP STUN backend is unavailable.'))
        : window.ESPlusPlayerTransport.stun()).then(function(response) {
        var payload = response && response.payload ? response.payload : {};
        return response && response.status === 'ok' ? payload.address || '' : '';
      })
      : sendMessage('STUN', []);
    return stunRequest.then(function(addr) {
      if (addr) {
        this.externalIP = addr;
        console.log('%c[utils.js, updateExternalAddressIP4]', 'color: gray;', 'External IPv4 address of ' + this.hostname + ' is ' + this.externalIP);
      } else {
        console.error('%c[utils.js, updateExternalAddressIP4]', 'color: gray;', 'Error: External IPv4 address lookup failed!');
      }
    }.bind(this))
  },

  pair: function(randomNumber) {
    if (this._pairingInProgress) {
      return Promise.reject(new Error('A host pairing operation is already in progress.'));
    }

    // Re-pairing starts by revoking all trust derived from the previous host
    // certificate. Persist this immediately so a failed/cancelled attempt
    // cannot silently restore the old pin after an application restart.
    this._pairingInProgress = true;
    this._pairingGeneration++;
    this.ppkstr = null;
    this.paired = false;
    this._memCachedApplist = null;
    var hostTrustInvalidation = typeof saveHosts === 'function'
      ? saveHosts() : Promise.resolve();
    var urlAddr = formatAddressForUrl(this.address);
    var publicServerInfoUrl = 'http://' + urlAddr + ':' + this.httpPort + '/serverinfo?' + this._buildUidStr();
    return Promise.resolve(hostTrustInvalidation).then(function() {
      return this._openUrlWithTimeout(publicServerInfoUrl, null);
    }.bind(this)).then(function(ret) {
      var parsed = this._parseServerInfo(ret);
      if (!parsed) {
        return Promise.reject("Failed to parse server info from HTTP before pairing");
      }
      if (requiresNativeWmpApplicationBackend()) {
        if (!window.ESPlusPlayerTransport || typeof window.ESPlusPlayerTransport.pair !== 'function') {
          return Promise.reject(new Error('The native WMP pairing backend is unavailable.'));
        }
        return window.ESPlusPlayerTransport.pair(
          this.serverMajorVersion, this.address, this.httpPort, randomNumber
        ).then(function(response) {
          var payload = response && response.payload ? response.payload : {};
          if (!response || response.status !== 'ok' ||
              typeof payload.serverCertPem !== 'string' || !payload.serverCertPem) {
            var pairingResponseError = new Error(
              typeof payload.message === 'string' ? payload.message :
              (typeof payload.detail === 'string' ? payload.detail :
              (typeof payload.error === 'string' ? payload.error : 'Native host pairing failed.')));
            pairingResponseError.nativePayload = payload;
            if (typeof payload.code === 'number' && isFinite(payload.code)) pairingResponseError.code = payload.code;
            var classifier = window.MoonlightBackendErrors;
            throw classifier && typeof classifier.normalize === 'function'
              ? classifier.normalize(pairingResponseError, 'HTTP_REQUEST_FAILED', 'WMP', 'pair')
              : pairingResponseError;
          }
          return payload.serverCertPem;
        }).catch(function(error) {
          var classifier = window.MoonlightBackendErrors;
          throw classifier && typeof classifier.normalize === 'function'
            ? classifier.normalize(error, 'HTTP_REQUEST_FAILED', 'WMP', 'pair')
            : error;
        });
      }
      return sendMessage('pair', [
        this.serverMajorVersion.toString(), this.address, this.httpPort, randomNumber, this.getUid()
      ]);
    }.bind(this)).then(function(newPpkstr) {
      // Keep the new pin local to this transaction until the host confirms
      // the pairing challenge. A failed challenge must leave the host unpaired.
      this._baseUrlHttps = 'https://' + urlAddr + ':' + this.httpsPort;
      var pairingUrl = this._baseUrlHttps + '/pair?uniqueid=' + this.getUid() + '&devicename=roth&updateState=1&phrase=pairchallenge';
      var pairingRequest = requiresNativeWmpApplicationBackend()
        ? this._openUrlWithTimeout(pairingUrl, newPpkstr)
        : sendMessage('openUrl', [pairingUrl, newPpkstr, false]);
      return pairingRequest.then(function(ret) {
        $xml = this._parseXML(ret);
        var pairingSucceeded = $xml.find('paired').html() == '1';
        if (!pairingSucceeded) {
          throw new Error('Host rejected the new pairing challenge.');
        }
        this.ppkstr = newPpkstr;
        this.paired = true;
        this._memCachedApplist = null;
        if (typeof saveHosts === 'function') saveHosts();
        return true;
      }.bind(this));
    }.bind(this)).finally(function() {
      this._pairingInProgress = false;
    }.bind(this));
  },

  sendWOL: function() {
    if (requiresNativeWmpApplicationBackend()) {
      if (!window.ESPlusPlayerTransport || typeof window.ESPlusPlayerTransport.wakeOnLan !== 'function') {
        return Promise.reject(new Error('The native WMP Wake-on-LAN backend is unavailable.'));
      }
      return window.ESPlusPlayerTransport.wakeOnLan(this.macAddress).then(function(response) {
        if (!response || response.status !== 'ok') {
          var payload = response && response.payload ? response.payload : {};
          var wakeError = new Error(
            typeof payload.message === 'string' ? payload.message :
            (typeof payload.detail === 'string' ? payload.detail :
            (typeof payload.error === 'string' ? payload.error : 'Native Wake-on-LAN request failed.')));
          wakeError.nativePayload = payload;
          if (typeof payload.code === 'number' && isFinite(payload.code)) wakeError.code = payload.code;
          var classifier = window.MoonlightBackendErrors;
          throw classifier && typeof classifier.normalize === 'function'
            ? classifier.normalize(wakeError, 'BACKEND_UNAVAILABLE', 'WMP', 'wake_on_lan')
            : wakeError;
        }
        return true;
      }).catch(function(error) {
        var classifier = window.MoonlightBackendErrors;
        throw classifier && typeof classifier.normalize === 'function'
          ? classifier.normalize(error, 'BACKEND_UNAVAILABLE', 'WMP', 'wake_on_lan')
          : error;
      });
    }
    return sendMessage('wakeOnLan', [this.macAddress]);
  },

  _buildUidStr: function() {
    return 'uniqueid=' + this.getUid() + '&uuid=' + guuid();
  },

  _parseXML: function(xmlData) {
    return $($.parseXML(xmlData.toString()));
  },
};
