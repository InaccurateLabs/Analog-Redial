[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md)

# VoIP setup

Analog Redial works completely offline as a two-phone exchange with no
server at all — dialing the other line on the same board just bridges the
two calls locally. This doc covers the **optional** step of registering a
line with a SIP server (Asterisk, FreePBX, or any standards-compliant PBX)
so the board can place and receive calls beyond the phones directly attached
to it.

## Two ways to use VoIP

**Between Analog Redial boards on the same network, no server.** Every board
announces itself on your Wi-Fi and finds the others. The first time a board is
on a network each line picks a free 4-digit number for itself (starting with 6
or 7; never 9, which Bluetooth dial-out uses). Dial another board's number
and its phone rings: a direct VoIP call, nothing to install, no internet. The
boards found, and each line's number, are on **Settings → VOIP → Board-to-board
calls**, where you can change a number. Boards you haven't numbered yet show up
as "not set up".

A number can't match a dial code on a board that needs to dial it, because that
board's own code wins. To number a board 321, for example, change the "Call other
phone" code on any two-line board first (Settings → Dial Codes, Built-in codes
card). One-line boards don't use that code, so they need no change.

**Through a SIP server such as Asterisk or FreePBX.** Register each line with
the server, and other phones registered there (at home or away) can call it, and
it can call them, by dialing **`555` + the 4-digit extension**. The same four
digits a line uses for board-to-board calls are the default extension, so one
number works both ways: from another board on your network it is just `6065`;
from a phone on the server it is `555` + `6065`. The rest of this page is about
the server.

Board-to-board calls keep working if the server is down, and need no account
anywhere else.

**To a server or phone of your own on the network, with a dial code.** Settings → VOIP → **Local call targets**
takes up to four rows: a name, the address (an IP address such as `192.168.1.20`, or a name such as `server.local`),
a port (default 5060), the extension to ask for, and a dial code. Dialing the code places a direct call like a
board-to-board one: no registration, no VoIP server, nothing leaving the house, and a rotary dial or keypad works
during the call (digits arrive as RFC 4733 key presses). It suits a voice assistant running on a home server
([server/ai-phone](https://github.com/InaccurateLabs/Analog-Redial/tree/main/server/ai-phone)), a local Asterisk or a
softphone. The far end must accept an INVITE without a login (an Asterisk endpoint identified by the board's address,
G.711 u-law). The line needs a board-to-board number, which boards pick on their own. The dial code is digits, not
starting with 9 or 555, and the page names any code it clashes with.

## How a "phone number" works on the ESP32 side

This firmware uses one value for both the SIP username and the dialable
extension — whatever you type into **Settings → VOIP → "Line N
number (extension)"** *is* the phone number, and it's what gets created as the
Asterisk extension too.

## Dialing between lines on a SIP server

By default a number that starts with the **SIP prefix**, `555`, goes to the
server without it: `555` + a 4-digit extension, 7 digits in all, dialed the
instant the 7th digit lands (`5551005` calls extension `1005`). Both are set
under **Settings → VOIP → Dialing mode**: the prefix can be 1-7 of 0-9 and `*`
(it can't share its start with one of the board's dial codes, and the refusal
names the code in the way; a one-digit prefix must be 1-5, since 0 is the
operator and 6-9 are kept for board-to-board numbers, settings codes and
Bluetooth dial-out), and with
**Digits after the SIP prefix** at 0 a number of any length goes after the
pause or `#`. Pick a numbering scheme for your own extensions (e.g.
`1000`, `1001`, `1002`, ...) and keep a note of which numbers are in use on
your server — there's no central registry, your PBX's own config is the
source of truth. To send every number to the server without a prefix, see
[How dialed numbers reach the server](#how-dialed-numbers-reach-the-server).

First turn VoIP on: **Settings → VOIP**, tick **Enable VoIP** at the top and
reboot.

## Automatic setup

If you run the [VoIP provisioner](https://github.com/InaccurateLabs/Analog-Redial/blob/main/server/voip-provisioner/README.md) next to Asterisk (one install script),
each board claims its own number from its web interface:

1. Settings → VOIP → **Automatic setup**: press **Find on network** (or type
   the provisioner's address) and paste the enrollment key the installer
   printed. **Save**.
2. Type the number you want, press **Check**, then **Register**. The board
   restarts and connects with that number.

**Release** gives the number back. Requests are signed, so the key never
crosses the network; see the provisioner's README for how it stays secure
and for running it on the internet.

## Trying it without a PBX

For a bench test from a laptop on the same network,
`firmware/bringup/tiny_sip_proxy.py` is a small SIP registrar and proxy with no
dependencies (Python 3). Run it, set the board's SIP server (Settings → VOIP)
to the laptop's address and reboot the board, then register a softphone to the
same address (any username, no password, UDP, G.711). Dial `1000` from the
softphone to ring line 0 (`1001` for line 1), or dial `555` plus the
softphone's extension on the phone. It has no authentication, so use it on a
trusted network and only while testing. `firmware/bringup/sip_test_call.py`
places a call at the board as a stand-in softphone and reports whether audio
came back.

## Setting up a line by hand

Without the provisioner, the board's web interface generates a ready-to-run
setup script from its own config, and you copy it to the server yourself.

1. **Check availability** on a number to confirm it's free before you commit
   to it (see below for what this check can and can't tell you).
2. Settings → VOIP (turn VoIP on first; its settings are folded away until
   then) → fill in the SIP server and "Line N number (extension)" (and
   password) → **Save**. Leave the number blank to use the line's
   board-to-board number. Takes effect on reboot.
3. Click **Download setup script** — a plain bash script, generated from
   this exact config, that adds this phone's line(s) as SIP peers on the
   Asterisk server without touching any other peers already configured
   there. **Download setup instructions** gives the same steps as a plain
   text file if you'd rather read/print/save them separately.
4. Copy the script to your Asterisk server and run it there, e.g.:
   ```bash
   scp rotary-voip-server-setup.sh user@your-asterisk-host:
   ssh user@your-asterisk-host bash rotary-voip-server-setup.sh
   ```
5. Reboot the phone if you haven't already, then confirm the line shows
   "registered" on the VOIP tab.

The script only ever touches its own marker-tagged blocks (`; BEGIN ...` /
`; END ...` comments in `pjsip.conf` and `extensions.conf`) — safe to
re-run, in any order, any number of times, and safe alongside any other
extensions already on your server. Prefer to add the line by hand instead?
The VOIP tab's "Prefer to add the line by hand instead?" details block
walks through the same `pjsip.conf`/`extensions.conf` edits the script
makes, for editing directly over SSH.

### Checking whether a number is free

Settings → VOIP has a "Check a number" box. It sends a SIP OPTIONS to that
number on your configured server — only a clean `404 Not Found` counts as
"free" and can be trusted. Everything else (including a genuinely free
number) can come back as "in use, or not confirmable" on a PJSIP setup
using `identify_by=username`, since an unrecognized number can get
challenged for auth (`401`) exactly like a real endpoint with the wrong
password. To confirm directly on the server regardless of what the check
said:

```bash
asterisk -rx "pjsip show endpoint <number>"
```

"Unable to find object" means that number is genuinely free.

## How dialed numbers reach the server

Each line has a dialing mode, under **Settings → VOIP → Dialing mode**:

| Mode | Dial tone | Server numbers | The board's dial codes | Server setup |
|---|---|---|---|---|
| **Phone codes first** (default) | the board's | after the SIP prefix (`555`) | dialed directly | none |
| **Server numbers first** | the board's | dialed directly; sent after the pause or `#` | after the local codes prefix | none |
| **Server dial tone (DISA)** | the server's | every digit goes to the server, which places the call | after the local codes prefix | a DISA extension (below) |

**Server numbers first** works like a SIP adapter for analog phones: the board
collects the number and sends it to the server in one INVITE, so it works with
any SIP server or provider. It can't know when a number is complete, so the
pause after the last digit (or `#` on a touch-tone phone) sends it.

**Server dial tone (DISA)** hands the whole dial plan to Asterisk. Lifting the
handset calls a fixed "dial tone" extension on the server, and every digit
after that goes there as an RFC 4733 telephone-event, from a rotary dial or
touch-tone alike. Asterisk plays dial tone and dials as soon as a number
matches its dial plan, so any number your dial plan knows works, trunks
included.

| Setting | Default | What it does |
|---|---|---|
| Dialing | Phone codes first | Per line. The other two need VoIP on and a number for the line; payphone mode keeps every line on phone codes first |
| Local codes prefix | none | Per line, both server modes. Dial it first to reach the board's own dial codes (`**` on touch-tone; a rotary needs digits, and `11` works in North America). Only the start of a call counts |
| Dial tone extension | `dialtone` | Per line, DISA only. The extension the board calls on off-hook |
| SIP prefix | `555` | Board-wide, phone codes first only |
| Digits after the SIP prefix | 4 | Board-wide. 0: any length, sent after the pause or `#` |
| Pause that ends a number | 4 s | Board-wide, 2-15 s. Sends a server number, decides between a code and a longer one that starts the same way, and gives up on an unfinished number. A rotary dial needs about 3 s or more |
| Use this phone's codes when the server is unreachable | On | Board-wide. With the line unregistered (and for DISA, no answer within 3 s or an error) the board's own codes work without the prefix. Off plays reorder (DISA) |

The changes apply the next time the handset is lifted, with no reboot. The
card also shows the last server result: dial tone OK, or why it fell back.

**On the server, for DISA.** With the [provisioner](../server/voip-provisioner/README.md),
run it with `--passthrough` (or set `"passthrough": true` in its config;
`--digit-timeout` sets DISA's pause, 4 s by default). By hand, add this to
the context your phones are in (`rotary` here):

```ini
[rotary]
; Hotline the board calls on off-hook
exten => dialtone,1,Answer()
 same => n,Set(__REDIAL_PT=1)
 same => n,Set(TIMEOUT(response)=20)   ; wait for the first digit
 same => n,Set(TIMEOUT(digit)=4)       ; between digits; 3 or more for a rotary dial
 same => n,DISA(no-password,rotary-out)
 same => n,Hangup()

[rotary-out]
include => rotary
; Optional: trunk patterns go here. Read the toll-fraud note first.

[redial-status]
exten => BUSY,1,Playtones(busy)
 same => n,Wait(30)
 same => n,Hangup()
exten => ANSWER,1,Hangup()
exten => _[A-Z].,1,Playtones(congestion)   ; NOANSWER, CHANUNAVAIL, CONGESTION
 same => n,Wait(30)
 same => n,Hangup()
```

and, before the `Hangup()` of each phone's own extension,
`same => n,GotoIf($["${REDIAL_PT}"="1"]?redial-status,${DIALSTATUS},1)`, so
a pass-through caller hears busy or congestion. `Answer()` is required: the
dial-tone call ignores early media. The endpoints need
`dtmf_mode=rfc4733` (Asterisk's default): digits dialed during any VoIP call,
from a rotary or a touch-tone phone, go to the server as RFC 4733 events, so
voicemail and IVR menus work.

**Toll fraud.** `rotary-out` includes only the phone context. A trunk pattern
added there can be dialed from any pass-through phone, so limit it to the
destinations you mean to allow.

**When things go wrong.** In DISA mode, if the line isn't registered, or the
server doesn't answer within 3 s, the board plays its own dial tone and
replays the digits dialed so far into its own dial plan (or plays reorder,
with fallback off). In server-numbers-first mode an unregistered line uses the
board's own codes (or, with fallback off, plays reorder once the number is
sent).
A call the board places is quiet until the server sends 180 Ringing (local
ringback) or 183 with SDP (the server's own ringback, tones or announcements
play; ringback starts anyway after 4 s of neither). A number that doesn't go
through plays busy for 486, 600 or 603 and reorder for anything else.
When the far end hangs up, the line plays reorder until on-hook, then the
usual off-hook alert (DISA and server-numbers lines). Emergency numbers work only if your Asterisk dial plan
routes them.

## Testing with a softphone

A SIP softphone (e.g. Linphone) is a handy second "phone" for testing
without needing a second physical board:

| Field | Value |
|---|---|
| Username | the extension you provisioned |
| Password | the SIP password set when that extension was provisioned |
| Domain | your Asterisk server's hostname or IP — no `sip:` prefix, no port |
| Registrar URI | `sip:<your-asterisk-host>` |
| Outbound SIP Proxy URI | `sip:<your-asterisk-host>:5060;transport=udp` |
| Transport | UDP |

## See also

- [Set up & use](setup.md): the web interface, including Settings → VOIP.
- [`firmware/components/voip/voip.c`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/firmware/components/voip/voip.c):
  the embedded SIP client, if you're debugging registration or call
  problems.

## Talk to an AI model

With VoIP working, a local language model can answer a phone number on your
Asterisk server: [Talk to a local AI model (Ollama)](ollama-voice.md).
