from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
UTILS = (ROOT / "wasm/static/js/utils.js").read_text(encoding="utf-8")
PLATFORM = (ROOT / "wasm/platform/index.js").read_text(encoding="utf-8")


class HostPairingRevocationTests(unittest.TestCase):
    def test_any_certificate_rejection_updates_host_pairing_state(self):
        start = UTILS.index("refreshServerInfoAtAddress: function(givenAddress)")
        end = UTILS.index("// Called every few seconds to poll the server", start)
        refresh = UTILS[start:end]
        mismatch = refresh.index("if (error == -100)")
        rejection = refresh.index("return Promise.reject(error);", mismatch)
        mismatch_branch = refresh[mismatch:rejection]
        self.assertIn("this.paired = false;", mismatch_branch)
        self.assertIn("this.online = true;", mismatch_branch)
        self.assertIn("this._statusVerified = true;", mismatch_branch)
        self.assertNotIn("this.online = false;", mismatch_branch)

    def test_address_selection_preserves_certificate_mismatch(self):
        self.assertIn("var certificateMismatchAddress = null;", UTILS)
        self.assertIn("if (error == -100) certificateMismatchAddress = addr;", UTILS)
        self.assertIn("onFailure(-100, certificateMismatchAddress); // GS_CERT_MISMATCH", UTILS)

    def test_poll_does_not_duplicate_centralized_pairing_state_update(self):
        start = UTILS.index("this.selectServerAddress(function(successfulAddress)")
        end = UTILS.index("  // Initially pings the server", start)
        poll = UTILS[start:end]
        mismatch = poll.index("if (error == -100)")
        offline = poll.index("} else {", mismatch)
        mismatch_branch = poll[mismatch:offline]
        self.assertNotIn("this.paired =", mismatch_branch)
        self.assertNotIn("this.online =", mismatch_branch)
        self.assertIn("this._consecutivePollFailures = 0;", mismatch_branch)

    def test_single_connection_failure_marks_offline_without_invalidating_app_cache(self):
        start = UTILS.index("this.selectServerAddress(function(successfulAddress)")
        end = UTILS.index("  // Initially pings the server", start)
        poll = UTILS[start:end]
        failure = poll[poll.index("} else {", poll.index("if (error == -100)")):]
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
        self.assertIn("if (failedRefreshInfo == -100)", initial_refresh)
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


if __name__ == "__main__":
    unittest.main()
