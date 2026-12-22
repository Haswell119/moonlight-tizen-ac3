from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
UTILS = (ROOT / "wasm/static/js/utils.js").read_text(encoding="utf-8")
PLATFORM = (ROOT / "wasm/platform/index.js").read_text(encoding="utf-8")


class HostPairingRevocationTests(unittest.TestCase):
    def test_client_certificate_rejection_updates_pairing_state(self):
        start = UTILS.index("refreshServerInfoAtAddress: function(givenAddress)")
        end = UTILS.index("// Called every few seconds to poll the server", start)
        refresh = UTILS[start:end]
        rejection = refresh.index("if (getMoonlightBackendErrorCode(error) === -101)")
        server_pin_mismatch = refresh.index("} else if (getMoonlightBackendErrorCode(error) === -100)", rejection)
        rejected_branch = refresh[rejection:server_pin_mismatch]
        self.assertIn("this.paired = false;", rejected_branch)
        self.assertIn("this.online = true;", rejected_branch)
        self.assertIn("this._statusVerified = true;", rejected_branch)
        self.assertIn("if (pairingStateChanged && typeof saveHosts === 'function')", rejected_branch)
        self.assertIn("saveHosts();", rejected_branch)
        self.assertNotIn("this.online = false;", rejected_branch)

    def test_server_public_key_mismatch_does_not_revoke_client_pairing(self):
        start = UTILS.index("refreshServerInfoAtAddress: function(givenAddress)")
        end = UTILS.index("// Called every few seconds to poll the server", start)
        refresh = UTILS[start:end]
        mismatch = refresh.index("} else if (getMoonlightBackendErrorCode(error) === -100)")
        rejection = refresh.index("return Promise.reject(error);", mismatch)
        mismatch_branch = refresh[mismatch:rejection]
        self.assertNotIn("this.paired = false;", mismatch_branch)
        self.assertIn("this.online = true;", mismatch_branch)

    def test_native_http_maps_explicit_client_certificate_rejection(self):
        http = (ROOT / "libgamestream/http.c").read_text(encoding="utf-8")
        errors = (ROOT / "libgamestream/errors.h").read_text(encoding="utf-8")
        self.assertIn("SSL_CTX_set_info_callback(ctx, ssl_info_callback);", http)
        self.assertIn("tls_client_certificate_rejected", http)
        self.assertIn('strstr(data->memory, "Certificate verification failed")', http)
        self.assertIn("#define GS_CLIENT_CERT_REJECTED -101", errors)

    def test_address_selection_preserves_certificate_mismatch(self):
        self.assertIn("var rejectedClientCertificate = null;", UTILS)
        self.assertIn("if (code === -101) rejectedClientCertificate = failure;", UTILS)
        self.assertIn("if (code === -100) serverCertificateMismatch = failure;", UTILS)
        self.assertIn("onFailure(selectedFailure.error, selectedFailure.address, candidateFailures);", UTILS)
        self.assertIn("var candidateFailures = [];", UTILS)
        self.assertIn("candidateFailures.push(failure);", UTILS)

    def test_poll_does_not_duplicate_centralized_pairing_state_update(self):
        start = UTILS.index("this.selectServerAddress(function(successfulAddress)")
        end = UTILS.index("  // Initially pings the server", start)
        poll = UTILS[start:end]
        mismatch = poll.index("if (getMoonlightBackendErrorCode(error) === -101 || getMoonlightBackendErrorCode(error) === -100)")
        offline = poll.index("} else {", mismatch)
        mismatch_branch = poll[mismatch:offline]
        self.assertNotIn("this.paired =", mismatch_branch)
        self.assertNotIn("this.online =", mismatch_branch)
        self.assertIn("this._consecutivePollFailures = 0;", mismatch_branch)

    def test_single_connection_failure_marks_offline_without_invalidating_app_cache(self):
        start = UTILS.index("this.selectServerAddress(function(successfulAddress)")
        end = UTILS.index("  // Initially pings the server", start)
        poll = UTILS[start:end]
        failure = poll[poll.index("} else {", poll.index("if (getMoonlightBackendErrorCode(error) === -101 || getMoonlightBackendErrorCode(error) === -100)")):]
        self.assertIn("this._consecutivePollFailures++;", failure)
        self.assertIn("this.online = false;", failure)
        self.assertNotIn("this._memCachedApplist = null;", failure)

    def test_only_active_apps_host_returns_to_hosts_and_revocation_invalidates_its_cache(self):
        start = PLATFORM.index("host.pollServer(function(returnedHost)")
        end = PLATFORM.index("// Keep polling this host after returning to Hosts", start)
        callback = PLATFORM[start:end]
        self.assertIn("(!returnedHost.online || !returnedHost.paired)", callback)
        self.assertIn("api === returnedHost", callback)
        self.assertIn("$('#game-grid').is(':visible')", callback)
        self.assertIn("if (!returnedHost.paired) returnedHost._memCachedApplist = null;", callback)

    def test_initial_background_refresh_relies_on_centralized_host_state(self):
        start = PLATFORM.index("cycle.initializationPromise = initialStatusPromise.then")
        end = PLATFORM.index("}).then(function() {", start)
        initial_refresh = PLATFORM[start:end]
        self.assertIn("var failedRefreshCode = window.MoonlightBackendErrors", initial_refresh)
        self.assertIn("if (failedRefreshCode === -101 || failedRefreshCode === -100)", initial_refresh)
        self.assertIn("refreshServerInfoSucceeded = true;", initial_refresh)
        self.assertNotIn("host.paired =", initial_refresh)
        self.assertNotIn("host.online =", initial_refresh)

    def test_existing_indicator_renders_unpaired_as_lock_and_offline_as_power_off(self):
        start = PLATFORM.index("function updateHostStatusIndicator(host)")
        end = PLATFORM.index("function beginBackgroundPollingOfHost", start)
        indicator = PLATFORM[start:end]
        self.assertIn("if (!host.online)", indicator)
        self.assertIn("indicator.textContent = 'power_off';", indicator)
        self.assertIn("} else if (!host.paired) {", indicator)
        self.assertIn("indicator.textContent = 'lock';", indicator)

    def test_pairing_never_uses_previously_saved_credentials(self):
        start = UTILS.index("pair: function(randomNumber)")
        end = UTILS.index("  sendWOL: function()", start)
        pair = UTILS[start:end]
        self.assertNotIn("this.refreshServerInfo()", pair)
        self.assertNotIn("if (this.paired && this.ppkstr)", pair)
        self.assertIn("this._openUrlWithTimeout(publicServerInfoUrl, null)", pair)
        self.assertIn("newPpkstr, false, 5000", pair)
        self.assertIn("this.ppkstr = null;", pair)
        self.assertIn("this.paired = false;", pair)
        self.assertIn("this.ppkstr = newPpkstr;", pair)
        self.assertLess(pair.index("this.ppkstr = null;"),
                        pair.index("this._openUrlWithTimeout(publicServerInfoUrl, null)"))
        self.assertLess(pair.index("sendMessage('pair'"),
                        pair.index("this.ppkstr = newPpkstr;"))
        self.assertLess(pair.index("var pairingSucceeded = $xml.find('paired').html() == '1';"),
                        pair.index("this.ppkstr = newPpkstr;"))

    def test_pairing_invalidates_and_persists_removal_of_old_server_pin_before_network_io(self):
        start = UTILS.index("pair: function(randomNumber)")
        end = UTILS.index("  sendWOL: function()", start)
        pair = UTILS[start:end]
        invalidate = pair.index("this.ppkstr = null;")
        public_info = pair.index("this._openUrlWithTimeout(publicServerInfoUrl, null)")
        self.assertLess(pair.index("this._pairingInProgress = true;"), invalidate)
        self.assertLess(invalidate, public_info)
        self.assertLess(pair.index("this.paired = false;"), public_info)
        self.assertLess(pair.index("saveHosts();"), public_info)

    def test_pairing_waits_for_persisted_pin_invalidation_before_network_io(self):
        start = UTILS.index("pair: function(randomNumber)")
        end = UTILS.index("  sendWOL: function()", start)
        pair = UTILS[start:end]
        persist = pair.index("var hostTrustInvalidation = typeof saveHosts === 'function'")
        wait_for_persist = pair.index("Promise.resolve(hostTrustInvalidation)")
        public_info = pair.index("this._openUrlWithTimeout(publicServerInfoUrl, null)")
        self.assertLess(persist, wait_for_persist)
        self.assertLess(wait_for_persist, public_info)
        index_source = (ROOT / "wasm/platform/index.js").read_text(encoding="utf-8")
        self.assertIn("function saveHosts() {\n  return storeData('hosts', hosts, null);", index_source)

    def test_new_server_pin_is_committed_only_after_successful_pair_challenge(self):
        start = UTILS.index("pair: function(randomNumber)")
        end = UTILS.index("  sendWOL: function()", start)
        pair = UTILS[start:end]
        success = pair.index("var pairingSucceeded = $xml.find('paired').html() == '1';")
        commit_pin = pair.index("this.ppkstr = newPpkstr;")
        self.assertLess(success, commit_pin)
        self.assertIn("throw new Error('Host rejected the new pairing challenge.');", pair)
        self.assertIn("}).finally(function() {", pair)
        self.assertIn("this._pairingInProgress = false;", pair)

    def test_stale_status_refresh_and_polling_cannot_restore_previous_pairing_state(self):
        refresh_start = UTILS.index("refreshServerInfoAtAddress: function(givenAddress)")
        refresh_end = UTILS.index("// Called every few seconds to poll the server", refresh_start)
        refresh = UTILS[refresh_start:refresh_end]
        self.assertIn("if (this._pairingInProgress)", refresh)
        self.assertIn("pairingGeneration !== this._pairingGeneration", refresh)
        self.assertIn("if (!this._pairingInProgress) {", UTILS)
        poll_start = UTILS.index("pollServer: function(onComplete)")
        poll_end = UTILS.index("// Initially pings the server", poll_start)
        poll = UTILS[poll_start:poll_end]
        self.assertIn("if (this._pairingInProgress)", poll)
        self.assertIn("pollPairingGeneration !== this._pairingGeneration", poll)

    def test_pairing_lifecycle_flags_are_not_serialized_with_host_records(self):
        self.assertIn("Object.defineProperty(this, '_pairingInProgress'", UTILS)
        self.assertIn("Object.defineProperty(this, '_pairingGeneration'", UTILS)
        self.assertIn("configurable: true, enumerable: false", UTILS)

if __name__ == "__main__":
    unittest.main()
