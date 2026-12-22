[Home](../README.md) · [4 · Set up & use](setup.md)

# OSC (show and music software)

> **Beta.** Not yet tried with TouchDesigner or any other OSC program. Reports welcome.

OSC (Open Sound Control) is a simple message format that show, music and lighting software
sends over the local network: TouchDesigner, Max/MSP, Pure Data, QLab, Ableton Live (through
Max for Live) and many lighting desks. With OSC on, the board sends a message the moment
something happens on a phone (a pickup, a hang-up, a dial code, a ring), so a phone can start
a video, a sound or a lighting cue. If you allow it, the program can also send a few commands
back: ring a phone, ring it and play a clip, or run a pin output.

It's off by default, and while it's off it uses no memory.

## Turning it on

1. On the computer running your show software, find its IP address and the port its OSC input
   listens on (TouchDesigner's OSC In defaults to 10000).
2. On the board's web page, open **Settings → OSC (beta)**. Fill in **Computer** (the IP
   address, or a name your network's DNS knows) and **Its OSC port**, and save.
3. Tick **Enable OSC** in the bar at the top and save.
4. Press **Send a test message**. Your program should show `/redial/test` with the board's name.

A computer that gets its address from DHCP can change address. Give it a fixed address in
your router, or use a name: the board looks a name up again every 5 minutes.

## Messages the board sends

Lines are numbered as on the web page: `line1`, `line2`.

| Address | Argument | When |
|---|---|---|
| `/redial/line1/hook` | int: 1 or 0 | The handset is lifted (1) or hung up (0) |
| `/redial/line1/offhook`, `/redial/line1/onhook` | text (empty) | The same, as named events |
| `/redial/line1/dial` | text: the code dialed | A dial code was dialed |
| `/redial/line1/wrong_number` | text: the number | A number that isn't in the dial plan |
| `/redial/line1/ring` | text: the caller, if known | An incoming call starts ringing |
| `/redial/line1/answering_machine` | text: `VoIP` or `other line` | The answering machine picked up |
| `/redial/line1/recording` | text: the kind and file name | A message was saved |
| `/redial/line1/timer`, `/redial/line1/alarm` | text | The timer finished, the alarm rang |
| `/redial/line1/coin` | text: cents | A coin went in (payphone) |
| `/redial/test` | text: the board's name | **Send a test message** on the OSC tab |
| `/redial/pong` | text: the board's name | Answer to `/redial/ping` |

These are the same events the [Home Assistant](home-assistant.md) webhook gets.

## Commands the board accepts

Tick **Accept commands from that computer** and set **This board's port for commands**
(default 9000). The board only takes commands from the computer set above; messages from
anywhere else are counted and ignored. There's no password, so only turn this on for a
network you trust.

| Address | Argument | What it does |
|---|---|---|
| `/redial/line1/ring` | int: seconds (1-15, 0 = 4) | Rings the bell. Refused if the line is in use or off the hook, and in quiet hours |
| `/redial/line1/ringclip` | text: a clip name, e.g. `welcome.wav` | Rings, and plays the clip to whoever answers |
| `/redial/pin/<code>` | none | Runs the pin output set up for that dial code (Settings → Dial codes → Pin outputs) |
| `/redial/ping` | none | The board answers `/redial/pong` with its name |

A float argument works too (it's rounded down). Bundles aren't supported: send each message
on its own.

## TouchDesigner example

- **Receiving:** add an **OSC In CHOP** on port 10000. `/redial/line1/hook` arrives as a
  channel that's 1 while the handset is up, ready to drive a Switch or trigger a Timer. For
  the text events (dial codes), add an **OSC In DAT** on the same port.
- **Sending:** add an **OSC Out DAT** pointed at the board's IP address, port 9000, and send
  for example `/redial/line1/ring 3` from a script: `op('oscout1').sendOSC('/redial/line1/ring', [3])`.

## Checking it works

The OSC tab shows where messages are going, how many were sent and received, the last message
each way, and how many incoming messages were ignored. The board's console (`idf.py monitor`)
logs each command it runs or refuses.
