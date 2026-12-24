# Samsung S90H (Tizen 10) development notes

Development branch: `s90h/dev`. It stays on top of upstream `master`; every fix
lives on its own `fix/*` branch so it can be proposed upstream or dropped once
upstream has an equivalent. Development packages report version **1.4.1**, which
upstream has not released.

Test device: QE77S90HATXZU, Tizen 10.0, firmware T-RSMHDEUC-0100-1246.1, Wi-Fi.
Host: Sunshine 2026.914.233613, RTX 3080. Stream: 3840x2160, 60 FPS, HEVC, SDR.

## Fixes

### Opus is decoded by Moonlight on Tizen 10 (`fix/tizen10-opus-route`)

Symptoms: no sound, and Moonlight closes shortly after a stream starts.

- The host was capturing a -11 dBFS test tone, and the client received Opus
  with no loss, but the TV stayed silent in Direct mode. The same tone was
  audible with "Process in Moonlight".
- The crash is not specific to Steam. It kills the whole process 5.7 to 5.9 s
  after the second stream started in the same process connects.

Interleaved trials on 1.3.6, app restarted before each pair of sessions:

| Second session | Trials | Crashes |
|---|---|---|
| Direct mode | 4 | 4 |
| Direct mode, media element detached cleanly | 4 | 4 |
| Process in Moonlight | 4 | 0 |

No first session crashed (12 of 12 completed). An earlier crash with Game Mode
off shows that Game Mode is not required.

Why the firmware fails is not known: the TV exposes neither dlog nor crash
reports to developer connections. The fix avoids the broken route. It moves the
old default once and keeps a later explicit return to Direct mode, which will
still be silent and still crash on this firmware.

### Media element detach (`fix/emss-session-teardown`)

Samsung's glue implements `SetSrc(nullptr)` as `element.src = null`, which loads
the URL "null". Each normal stop then raised `MEDIA_ELEMENT_ERROR` and showed an
error dialog. This is a separate defect and does **not** fix the crash above.

## Known test failures inherited from upstream

`tests/surround_upmix_ui_test.js` and `tests/wmp_transport_test.js` already fail
on upstream `master` a5432f627.

## Build

1. Push `build-env-v6` to build the toolchain image in the fork's own registry.
2. Run "Build Hybrid WGT (CI)" on `s90h/dev`.

## Roll back

Install the official package again, in place, with Apps2Samsung: keep the
application identifier `MoonLightS` unchanged, or the native engine cannot
connect. Official 1.3.6 ForceGM SHA-256:
`5655200aaef82d03a3db4398fbbac17c3f1d22e46305766a1eb861bf13094d53`.
Keep "Process in Moonlight" selected when running it on this TV.
