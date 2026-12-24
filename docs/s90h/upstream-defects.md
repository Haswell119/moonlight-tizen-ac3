# Defects also present upstream

Checked against `master` a5432f627. No pull request has been opened: that needs
the maintainer of this fork to approve it, after validation on the TV.

| Defect | Branch | Evidence | TV validation |
|---|---|---|---|
| Direct Opus is silent on Tizen 10 and kills the second session | `fix/tizen10-opus-route` | 8/8 second sessions crashed, 0/4 with software decoding | setting verified on 1.3.6, build pending |
| Normal stop loads the URL "null" and shows an error | `fix/emss-session-teardown` | dialog after 7 of 8 launches on 1.3.6 | pending |
| Frame pacing keeps the startup backlog | `fix/emss-pacing-backlog` | 76 to 100 ms on 8 of 8 launches | pending |
| HDR10 mastering peak sent in nits | `fix/hdr-mastering-luminance` | unit mismatch in both engines, see below | pending |

## HDR metadata audit

| Field | Host value | HEVC SEI unit | Result |
|---|---|---|---|
| Mastering peak | nits | 0.0001 cd/m2 | was wrong by 10,000; fixed in both engines |
| Mastering minimum | 0.0001 nit | 0.0001 cd/m2 | correct |
| Primaries, white point | 1/50,000 | 0.00002 | correct, reordered to G, B, R |
| MaxCLL, MaxFALL | 0 (unknown to Sunshine) | cd/m2 | correctly omitted |
| Transfer, primaries, matrix | VUI written by Sunshine | H.273 codes | PQ, BT.2020, BT.2020 non-constant |

Sunshine's own FFmpeg path scales the same fields the same way (peak over 1,
minimum over 10,000). Metadata is only added to 10-bit HEVC and is renewed at
every IDR, so SDR streams are unchanged. EMSS exposes no separate colour or HDR
field in the track configuration used here; the TV reads the bitstream.

# Host limitation: SDR stream from an HDR desktop

Not a Moonlight defect. Sunshine 2026.914.233613 converts an HDR desktop to SDR
with `saturate(input)`, where 1.0 is 80 nits. With Windows SDR white at 240 nits
every grey level from 156 up becomes pure white and mid grey 128 becomes 211.
Use an HDR stream, or let Sunshine switch Windows HDR off for SDR clients
(`dd_configuration_option = verify_only`, `dd_hdr_option = auto`).
