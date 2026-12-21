# Release test plan

Run this before publishing a beta and again before promoting it to stable
(see [RELEASING.md](RELEASING.md)). Part A is automatic and takes a few minutes.
Part B needs a person with a handset and takes about half an hour. Part C only
for what changed.

Write down the build (`fw_version` on the Status page) and each board you used.

## What you need

- At least one board of each image type that's in the field (v6 `smd6`, v5
  `smd5`, v4 `smd4`), running the build under test. One of them a two-line board.
- A second board on the same Wi-Fi for board-to-board calls.
- Both boards registered on a VoIP server (Settings → VoIP), and that server's
  echo test number (Asterisk's `Echo()`).
- An old handset of each kind you can: rotary and touch-tone.

## A. Automatic checks

| # | Check | How | Pass |
|---|---|---|---|
| A1 | Host tests | `firmware/test/host/run.sh` | every test says ok or passed; exit code 0 |
| A2 | Provisioner tests | `python3 -m unittest test_redial_provisioner.py test_redial_admin.py` in `server/voip-provisioner/` | `OK` |
| A3 | Every image builds | `release/release.py --version vX.Y.Z-beta.N` (builds them all) | no errors |
| A4 | On-board test (DVT) | `firmware/test/verify.py --host <board>` (see [DVT_PROTOCOL.md](../test/DVT_PROTOCOL.md)) | 0 failures |
| A5 | Update path | `firmware/test/update-e2e/` (see its README) | the board updates and comes back |

## B. Calls, by hand

Do these on the two-line board unless it says otherwise. After each call, open
Settings → Diagnostics → Call diagnostics: it should read "Nothing wrong seen".

| # | Call | What it tests | Pass |
|---|---|---|---|
| B1 | Lift each line's handset | dial tone, line hardware | steady dial tone on both lines |
| B2 | Dial the operator (0) with a rotary phone, then with a touch-tone phone | pulse and DTMF dialing | the operator message plays both times |
| B3 | Line 1 calls line 2 (3-2-1), talk, hang up line 1; repeat the other way, hanging up line 2 | a call inside the board (no network) | rings, clear audio both ways, both hang-ups end the call |
| B4 | B3 again, while reloading the VoIP and Diagnostics pages in a browser every few seconds | the board stays responsive under load | no clicks or dropouts; pages still load |
| B5 | Call the echo test on the VoIP server (555 + its number); talk for 30 s | one call over the internet, the jitter buffer | your voice comes back clean, about half a second late |
| B6 | During B5, dial a few digits | in-call digits reach the server | the server's console shows each digit (`asterisk -rvvv`: "DTMF") |
| B7 | Call the other board on the same Wi-Fi by its board-to-board number | board-to-board calls on the LAN | rings, clear audio, hang-up from either end |
| B8 | Call the other board through the VoIP server (555 + its number), then have it call back | calls in both directions through the server | rings both ways, clear audio, hang-up from either end |
| B9 | Call a board whose phone is off the hook | busy handling | you hear busy, not ringing and not silence |
| B10 | Call a number nobody has | failed calls | you hear the not-in-service message or reorder, then can hang up |
| B11 | Let a VoIP call go to the answering machine; leave a message; play it back | answering machine on a network call | the greeting plays to the caller, the message records |
| B12 | One 10-minute VoIP call | memory and audio over time | no dropouts; afterwards no low-memory banner |
| B13 | Lift the handset on a board you just restarted (within a minute of boot) | start-up order | dial tone, and a call works |

## C. Only if it changed

| # | Area | Check |
|---|---|---|
| C1 | Bluetooth | pair a phone, play music, ring the handset from the phone, dial out with 9 + number |
| C2 | Payphone | coin in, collect, return, on a payphone board |
| C3 | VoIP setup | on a test board: Automatic setup, Check, Register, Save name; the board shows up on the server's admin page |
| C4 | Circles | make a circle, invite, join from a second board, call each other, leave |
| C5 | Updates | Check for updates offers the new build; Go back to stable works and the board comes back |
| C6 | Settings pages | open every page in the menu; nothing is blank or cut off |
| C7 | Text-to-speech | Generate on server for one spoken prompt |

## Afterwards

On each board, Settings → Diagnostics:

- the restart count went up only by the restarts you caused;
- the lowest free memory since start is no worse than on the stable release;
- the Status page shows no low-memory banner.

Record the result (build, boards, date, anything that failed) with the release
notes, and fix any failure in the next beta.
