# Door entry ("remote doorbell"): design notes

**Status: idea, not built.** Asked for by a builder who wants to run an
apartment gate. Written 2026-12-14 to size the work before deciding.

## What it does

A visitor at the gate rings an apartment. The phone in the apartment rings.
The resident answers, talks to the visitor, and presses **6** to unlock the
gate (the "buzzer", meaning the door strike). Hanging up without pressing 6
leaves it locked.

Two boards, joined by the usual board-to-board calls (Wi-Fi or wired network,
the same as calling another phone today):

| Board | Where | What's on it |
|---|---|---|
| **Gate board** | At the entrance | A call button, or a phone handset in the entryway; the door strike relay on a J10 output |
| **Apartment board** | In the apartment | An ordinary phone that rings |

## How a visitor calls

Two kinds of entrance, and the feature should handle both:

| Entrance | Visitor does | Board does |
|---|---|---|
| **Button only** (doorbell style) | Presses the button | Rings the apartment it's set to. The visitor needs something to talk into: a phone handset at the gate, or a small speaker and microphone wired as the line's phone (a later step; start with a handset). |
| **Phone in the entryway** | Picks up | **One apartment:** calls it straight away (a "hotline": off-hook calls a set number, no dial tone). **Several apartments:** hears "Dial 1 for apartment 1, 2 for apartment 2…" and dials one digit. |

The apartment list is a table on the gate board: digit → board-to-board
number, with a name for the web page. Dial codes can already call another
board by its number, so the table is mostly a short dial plan of its own.

A button and a handset can work together: the button rings the apartment
while the visitor lifts the handset.

## How the resident opens the gate

During the call the resident presses a key (default **6**, configurable). Two
ways to get that key to the gate:

1. **The gate board hears the tone in the call audio** (recommended). The
   gate board runs DTMF detection on the audio coming *from* the apartment.
   No new board-to-board message is needed, and it also works when the
   resident answers on a SIP phone or a mobile through the VoIP server: the
   way commercial gate entry systems work. Rotary phones in the apartment
   don't send tones: see option 2.
2. **The apartment board sends a message** to the gate board (an HTTP POST
   like `/hunt_ring`, with a token) when its own phone dials the key during
   the call. This also works from a rotary phone (pulse digits are already
   decoded locally), but only between two Analog Redial boards.

Doing both covers every phone. Option 1 needs a second DTMF detector running
on the received audio during the call; check the CPU cost on the C6 first.

**Conflict:** in-call keys already pick voice effects
(`in_call_key()` in `telephony.c`, when effects are enabled). Door entry
takes its key ahead of the effects on a gate call only, or the gate board
switches effects off for its calls.

## The gate output

- **v6:** a J10 pin (P4-P7, `auxpins`). It is already a dial-code action
  ("drive high for N seconds"), so the strike pulse reuses that code. The
  pin gives 3.3 V at a few mA: drive a relay module or a MOSFET, never the
  strike directly (strikes are usually 12-24 V, AC or DC).
- **v4/v5 one-line boards:** GPIO18-21 on J5, with the same rules as today
  (one line, no microSD).
- Settings: which pin, pulse length (default 5 s), and the unlock key.
- The pin stays low at power-up and after a reset: the gate must never
  unlock by itself. A brown-out or a crash mid-pulse must end with the pin low
  (it's driven low on boot already).

## The call button

- An input on a J10 pin. `auxpins` only does outputs today, so this needs
  input support: TCA9534 pins can be inputs (configuration register), read
  over I²C. Polling every 50 ms is enough (no interrupt wiring needed).
- Debounce, and ignore presses while a call is already up or ringing.
- A button to GND with the pin pulled up: U6 has no internal pull-ups, so
  this needs an external pull-up (10 kΩ to 3.3 V) at J10.
- Optional: a second output for a "calling…" light or a chime at the gate.

## Security

The unlock is the only thing in this project that opens a physical door.
Treat it as such:

- Only a **call the gate board is in** can unlock (a key pressed in some other
  call does nothing), and only the gate board drives the strike.
- Option 2's message carries a per-call token, as hunt rings do, and the gate
  board accepts it only while that call is up.
- No unlock from the web page, Home Assistant or MQTT unless explicitly turned
  on, behind the setup password.
- Log every unlock to the activity log, with the apartment it came from.
- Board-to-board traffic is plain HTTP/RTP on the LAN: fine on a home or
  building network, not across the internet. Say so in the docs.

## Memory and size

The C6 app slots are the limit, flash more than RAM:

| Build | Image today | App slot | Room |
|---|---|---|---|
| 16 MB boards | ~2.37 MB | 3.5 MB | ~1.1 MB |
| 8 MB boards | ~2.30 MB (silent asserts) | 2.25 MB (2,359,296 B) | **~50 KB** |

Estimate for this feature: **6-12 KB of code** (a settings card, the
apartment table, button polling, the hotline, the unlock path; option 1's
DTMF detector is the existing `dtmf` component run on a second stream) and
**well under 1 KB of RAM** (one more detector state, a small table). That
fits easily on 16 MB boards and uses a good part of what's left on 8 MB
boards.

Ways to keep it small: reuse the dial-code action for the strike pulse and
`homecall` for the calls, and reuse the existing prompt player for "Dial 1
for apartment 1" (the prompt is a clip made with `gen_prompt.py` like any
other). If the 8 MB images get tight, a Kconfig switch could leave door entry
out of the 8 MB builds.

## Build order

1. Unlock key → J10 pulse on the gate board, from its own call (option 1 or
   2), with an unlock log. Test with two boards on the bench.
2. Hotline: off-hook on the gate phone calls a set number.
3. Apartment menu: one digit → apartment.
4. Call button input on J10.
5. Docs page for builders: wiring a relay module and a strike, safety notes.

## Open questions

- Will the builder put a phone handset at the gate, or only a button? A
  button alone needs a speaker and microphone at the gate, which is a
  hardware addition.
- Rotary or touch-tone phones in the apartments? That decides option 1 vs 2.
- Does an unlock also need to work when nobody answers (a code dialled at
  the gate itself, like a keypad entry)? Easy to add, but needs a PIN and a
  lock-out after wrong tries.
