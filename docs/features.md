[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md)

# Features & firmware architecture

Everything Analog Redial does, and how the firmware is put together. For using these features day to day, see [Set up & use](setup.md).

---

## 1. Hardware

| | v6 (current) | v5 | v4 |
|---|------|------|------|
| MCU | ESP32-C6-DevKitC-1, or a 30-pin clone | ESP32-C6-DevKitC-1, or a 30-pin clone (see the warning in [`hardware-smd5.md`](hardware-smd5.md#10-mcu-module-variants)) | ESP32-C6-DevKitC-1 |
| Codec | ES8388 @ I²C 0x10 | same | same |
| SLIC | AG1171 ×1–2; line 1 driven by a TCA9534A I²C expander (0x38) | AG1171 ×1–2 | same |
| Second line and microSD | both at once | one or the other (J5) | one or the other (J5) |
| Spare pins | four on **J10** (the expander's P4–P7) | four on **J5** (GPIO18–21), one line without microSD | as v5 |
| Expansion header | 8-pin **J2**, as v5 | 8-pin **J2**: 3.3 V, a serial port, a control pin and line 0's audio; currently used for the Bluetooth board | none |
| I²C accessory header | 5-pin **J11** ([Coin Return board](https://github.com/InaccurateLabs/Coin-Return)) | none | none |
| Pin map | reuses v4's, plus `line_expander.c` | reuses v4's | `board_pins_smd4.h` (v2 uses `board_pins_smd.h` instead) |

Two phone lines as codec **Left / Right** (stereo interleaved in firmware). On v4 and v5 a single-line build can trade line 2 for **microSD** (GPIO 18–21 shared); on v6 the expander drives line 2, so both work together.

| Resource | ESP32-C6 |
|----------|----------|
| Hook / pulse | SLIC **SHK** → GPIO (divider on 5 V SLIC) |
| Ring | **RM** + **F/R** toggle (20 Hz, or the line's saved frequency) |
| Net | Wi-Fi → SIP |

See [`hardware-smd6.md`](hardware-smd6.md), [`hardware-smd5.md`](hardware-smd5.md), [`hardware-smd4.md`](hardware-smd4.md) and [`signal-levels.md`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/archive/signal-levels.md).

---

## 2. Feature list

Legend: ✅ working · 🧪 experimental, off by default · 🔜 coming soon · 💡 idea, not built

Most features use memory only while they're turned on, and the board doesn't have much to spare: turning on many of them at once can leave too little for uploading audio or installing an update. See [Low memory](troubleshooting.md#low-memory-or-the-board-restarts-by-itself).

| Feature | Status | Notes |
|------------|--------------|-------|
| **Hook detection** (off/on-hook, debounce) | ✅ | SLIC SHK debounce (~10 ms per datasheet) |
| **Pulse (rotary) dialing** | ✅ | SHK pulse counter, inter-digit timeout → digit |
| **DTMF (touch-tone) dial detection** | ✅ | Goertzel detector on ADC stream |
| **DTMF generation** | ✅ | For feedback / outbound to line |
| **Dial/ringback/busy tones, per language** | ✅ | Region-specific frequency + cadence, chosen by the dial tone region on Settings → Phone, which can follow the UI language (`tones/tone_regions.h`, builder-editable): US default plus Italy/Germany/France/Japan/China/Spain, generic ITU-T European fallback otherwise. Sourced from ITU Operational Bulletin No. 781's country tone annex. Every tone and ring, with the regions side by side, is in [Tones and rings](tones.md) |
| **Per-digit dial-plan dispatch** | ✅ | Data-driven dialplan table |
| **Dial codes** (Settings → Dial Codes) | ✅ | One mutable code↔filename table covers both builtin "silly audio" clips and anything a user adds — both the dial code AND the audio file are independently editable/uploadable at runtime, no rebuild |
| **Call the other phone (inter-line, fully offline)** | ✅ | Local bridge between lines — no server, no network required |
| **Busy when other line off-hook** | ✅ | State machine |
| **Audio clip playback** | ✅ | Upload almost any audio file (MP3, OGG, M4A, WAV) under Settings → Dial Codes: the browser converts it to 8 kHz mono first, so the board needs no extra memory and no internet. Two clips ship by default (a public-domain dial-up modem sound, code 412, and the Jenny message, code 8675309); everything else is left for the builder to add, since most source audio is personal or copyrighted |
| **Record to web archive (211)** | ✅ | 8 kHz mono WAV, timestamped filename (UTC), downloadable/playable from `/recordings` |
| **Intercom** | 🧪 off by default (Settings → Phone, 2-line boards) | Pick up and don't dial: after a wait (default 4 s, 1–30) the other line rings with a short double ring (0.4 s, 0.2 s gap, 0.4 s, 2 s pause), distinct from an outside call. Dial a digit first and it's a normal call, so there is no mode to switch. If the other handset is already up and idle the lines connect at once; if it is busy you hear busy |
| **Voice effects during a call** | 🧪 experimental, off by default (Settings → Phone) | Press or dial **2** chipmunk, **5** robot, **1** Dalek, **6** tremolo, **0** normal — mid-call, on either phone; both hear it. Each effect's key can be changed (Settings → Phone, or the Dial codes tab). Works on local and VoIP calls (the board where the key is pressed changes both voices). On a VoIP call the key also goes to the far end, so a voicemail or IVR menu still gets it. Or dial 322 or 324 to start a call as chipmunk or Dalek. Chipmunk and robot add 15–40 ms; Dalek and tremolo add no delay. Robot turns any voice into a steady monotone. On/off and sliders in Settings → Phone: chipmunk pitch (70–200%, default 130%; below 100% is a deep voice), robot amount and pitch (70–200 Hz, default 125 Hz), Dalek amount and speed (15–100 Hz, default 30 Hz), tremolo speed (2–15 Hz, default 6) and depth; drag during a call to hear the change |
| **Pin dial codes** (Settings → Dial Codes → Pin outputs) | ✅ v6 always; v4/v5 one-line boards without microSD | Up to four codes, each drives a spare pin high for 0–3600 s, or toggles it: relay, MOSFET, buzzer, light. On v6 the pins are J10's P4–P7 and work whatever else is fitted. On v4 and v5 they are GPIO18–21 (header J5), refused while a card is in the socket, the board is set to two lines or microSD, or a J5 shunt could connect the pin to line 1's chip (shown on the card). Same code rules as clip codes, in both directions |
| **Internet radio** | 💡 | An idea, not built: dial a code and stream a station. No dial codes are assigned |
| **Operator help / TTS (dial 0)** | ✅ | No on-device TTS; `operator.wav` ships pre-rendered by default. Text-to-speech generation (`gen_prompt.py`, host-side) can re-render it, the record-message prompt, the timer's question and message, and the answering machine's default greeting from edited text; with a VoIP provisioner that offers text-to-speech, the board does it itself ("Save & generate on server", "Update spoken audio") |
| **Answering machine** (dial 899 to record a greeting) | ✅ | Per line: rings N times, plays that line's own greeting (or the shared default if none is recorded), then records the caller. Needs VOIP or a second line to actually be reachable; a call from the board's other line is answered too unless that is switched off for the line. Messages (this and 211's) shorter than 2 seconds are discarded. Dial 674 on the phone to hear the messages, oldest first (1 plays it again, 3 deletes it, 5 goes to the next, each followed by "Next message."; the clips are `msg_none.wav`, `msg_next.wav`, `msg_menu.wav` and `msg_menu_last.wav`) |
| **Bluetooth (BT401 or BM64 board)** | ✅ v5 and v6 boards | Pair a mobile and the analog phone becomes its handset: the bell rings for an incoming call, lift to answer, hang up to end it, caller ID in the activity log, and dial out by dialing 9 (the dial tone pulses, like an outside line on a work phone) and then the area code + number. Music playing from the mobile comes through the handset when you lift it, with no dial tone over it. The BM64's audio configuration is written to the module automatically the first time (needs its two programming leads once; see [`hardware-smd5.md`](hardware-smd5.md) §9, or on v6 [J10](hardware-smd6.md#bm64-one-time-setup-on-v6-the-two-programming-leads-go-to-j10)). The cheaper DFRobot BT401 module (DFR0781) works too: music, ringing, dialing out and call audio, hand-wired to a v5 board's header; choose it in Settings → Hardware → Board hardware |
| **Home Assistant** (Settings → HA) | 🧪 | Webhook and MQTT auto-discovery: every pickup, hang-up, dial code and ring becomes an event; Home Assistant can ring a phone or fire a pin output back. Verified against Home Assistant Core (events, discovery, the ring button); the REST sensor and command examples are untested. See [Home Assistant](home-assistant.md) |
| **OSC** (Settings → OSC) | 🧪 off by default | Open Sound Control for show and music software (TouchDesigner, Max, QLab, lighting desks): pickups, hang-ups, dial codes and rings go out as OSC messages over UDP, and, if allowed, the program can ring a phone, ring and play a clip, or run a pin output. Uses no memory while off. See [OSC](osc.md) |
| **Low-power idle** (Settings → Hardware) | ✅ on by default | After a few idle minutes (default 5) the phone-line chips are polled instead of left on, the audio pipeline pauses and the CPU clock scales down; a pickup restores everything. Wi-Fi power-save is added too, with or without a VoIP server: the radio then wakes for each router beacon, so an incoming call can take about 0.1-0.3 s longer to start ringing (longer on a router set to a long beacon interval). With a BT401 Bluetooth module, Bluetooth also sleeps (radio off, about 7 mA instead of 30) after 4 hours with no phone connected, up to about 1 kWh a year saved; lifting a handset, an incoming VoIP call or Start pairing wakes it, and its phone can't reconnect or ring while it sleeps. Each option can be switched off |
| **Rotary dial test** (Settings → Diagnostics) | ✅ | Has you dial six digits, times the dial's pulses, and if the standard limits don't fit offers limits to save for that line. Makes a report to copy and send in. See [troubleshooting](troubleshooting.md#rotary-dial-test) |
| **Touch-tone test** (Settings → Diagnostics) | ✅ | Guides you through each key of a touch-tone phone, shows how well each was heard, and if it helps offers looser detector limits to save for that line. Makes a log to copy and send in. See [Troubleshooting](troubleshooting.md#touch-tone-test) |
| **Ring frequency test** (Settings → Diagnostics) | ✅ | Rings a line at each frequency from 16 to 66 Hz in turn, or just one, to find out whether a phone that rings weakly has a party-line ringer tuned away from the normal 20 Hz. Save the result per line there or under Settings → Hardware → Ring frequency, and every ring on that line uses it. See [Troubleshooting](troubleshooting.md#ring-frequency-test) |
| **Line audio level check** (Settings → Diagnostics) | ✅ | Plays a test tone on a line, steps the earpiece level down from the default until distortion is under 5%, and recommends a level; one button applies it |
| **Timer (dial 852)** | ✅ | Asks "How many minutes for the timer?" (the clip is `timer_prompt.wav`; a short beep stands in if it's missing), then takes one or two digits: 1-99 minutes (10, 20 and so on work as you'd expect), and a single 0 cancels. A single digit is accepted after 4 seconds with the dial at rest, or `#` on a touch-tone phone. One second after the last digit the timer is set and dial tone comes back (no confirmation tone); the countdown starts then, or when you hang up if that is sooner. When time is up an on-hook phone rings in the timer's ring pattern (set on the Timer card: ring time, pause and number of rings; three 1-second rings 1 second apart unless changed), up to four times with an 18-second pause, until picked up (silent during quiet hours: the message still plays when the handset is lifted); a phone that's already off-hook on dial tone hears the message at once. Lifting the handset plays the spoken message (default "Your timer is done."; the clip is `timer_done.wav`, and a beep stands in if it's missing). Both the question and the message have editable text on the Timer card under Settings → Dial Codes. One timer per line, kept in memory only |
| **Alarm (dial 256)** | ✅ | Asks "What time should the alarm ring?" (`alarm_prompt.wav`), then takes four digits, hhmm on a 24 hour clock (local time, from the board's Wi-Fi-set clock); 9 9 cancels, an impossible time or an unset clock gives fast busy. A single alarm per line, kept in flash through restarts (one that passed while the board was off for more than 10 minutes is dropped). At the time an on-hook phone rings in the alarm's own ring pattern, set on the Alarm card (ring time, pause and number of rings; three 2-second rings 1 second apart unless changed, so it isn't mistaken for a call), up to 8 times with a 17-second pause (silent during quiet hours, unless **Override quiet hours** is ticked on the Alarm card); lifting the handset (or a handset already up on dial tone) plays "This is your alarm." (`alarm_done.wav`), and a beep stands in if it's missing. Both texts are editable on the Alarm card under Settings → Dial Codes |
| **Weather report (dial 1212)** | ✅ | Reads the forecast for one place, picked by name on the Weather report card (Settings → Dial Codes; the browser looks the name up with Open-Meteo's geocoding and the board keeps the coordinates). While on, the board fetches [Open-Meteo](https://open-meteo.com)'s forecast over HTTPS every 2 hours if the current conditions are read out (every 4 otherwise), and not during quiet hours (current conditions, then each day's weather code, high, low and chance of rain), so a call plays at once; a forecast older than its refresh time plus an hour isn't read: it says the report isn't available and fetches a new one. The speech is a voice pack, every word and number spoken once (`firmware/bringup/gen_weather_pack.py`, Kokoro), in one WAV, `weather_en.pak`, whose `wxix` chunk indexes the clips; the board downloads it from the project's GitHub, checks its SHA-256, and plays a report as one clip made of pieces of it (`player_play_segments()`). Internal storage on a 16 MB board (about 1 MB, never evicted; it refuses rather than delete recordings), and also on an 8 MB one, where French and Italian come at half the size (`weather_fr_small.pak`, 4-bit ADPCM) unless a microSD card is fitted. Its code answers only while the report is on and the pack is installed |
| **Firmware updates from the web page** | ✅ | Settings → Hardware → Firmware: **Check for updates** reads the release list from GitHub (through your browser) and **Install** hands the right image to the board, which installs it into the spare slot and reverts by itself if it fails to start. A board with the old flash layout needs one USB reflash first. Uploading a .bin by hand still works. An **Update channel** of Beta gets test releases first; **Go back to stable** returns to the stable release |
| **Call recording** (Settings → Diagnostics) | ✅ | Arm it, lift a handset: the whole call (dial tone, dialing, voice) is saved as a stereo WAV, then it switches itself off. To the microSD card: 16 kHz, up to 20 minutes. With no card (a two-line board): to internal flash at 8 kHz, as long as its free space allows (a minute or two), never deleting messages to make room. On a two-line call either line's recording has both voices |
| **Live call audio** (Settings → Diagnostics) | ✅ | A line's audio, live, as an endless 16 kHz WAV over HTTP on port 8081, for OBS (Media Source), VLC or ffplay: mono, both voices mixed, or `&stereo=1` for each side on its own channel. One line at a time: on a 2-line board you choose the line when you turn it on, and to stream the other one you turn it off first (that frees the memory). A random key in the link; off after a restart, and off by itself after an hour with no player connected; one listener at a time. While a player is connected the board's other pages show a short "Live audio streaming" notice with a Stop button, because the board has no memory to spare for both. About 0.1 s behind as sent; set the OBS source's Network Buffering to 0 MB and line up the rest with Sync Offset |
| **Power-supply warning** | ✅ | Restarts are counted in flash (Settings → Hardware → Restarts). After a brownout restart: an amber blink on the status LED, a banner on every page, and a falling tone on the next pickup |
| **Language** | ✅ | The web pages in other languages, translated in your browser from a file kept on the board, so it costs the board no memory: pick the language under Settings → General → Language and press Get the translation. French and Italian are the first two (drafts; corrections welcome). Text without a translation stays English. Spoken messages follow: the voice pack (Weather report card, Download again) comes in the board's language when there is one, and then the weather, the clock and the built-in messages (operator, answering machine, timer, alarm) are spoken in it; French and Italian have one. How to add or fix a language: [Translating](translating.md) |
| **Ring back (dial 811)** | ✅ | Hang up and the phone rings two seconds later, up to four times; picking up gives dial tone. Dialled with the handset still up, the ring waits for the hang-up |
| **Wi-Fi setup (dial 888)** | ✅ | Restarts the board as its own Wi-Fi network for setup, the same as holding BOOT for 3 seconds: saved networks are kept, and the next restart rejoins them. Says so first (`wifi_setup.wav`, made with the other spoken clips; a confirmation tone without it). Refused with fast busy while the other line is in use |
| **Wi-Fi signal meter (dial 744)** | ✅ | Beeps twice a second whose pitch follows the Wi-Fi signal (300 Hz at -90 dBm up to 1500 Hz at -40 dBm), for finding the best spot or angle for the board by ear. A low buzz when not connected. Stops on hang-up, any key, or after 10 minutes. Diagnostics → Wi-Fi shows the same reading on screen |
| **Speaking clock (dials 6478, 863 and 8463)** | 🧪 new | The time, spoken, until hang-up or any key; after 10 minutes the off-hook tone. **6478** is the US time station's audio as NIST specifies it ([kalafut/wwv](https://github.com/kalafut/wwv), MIT, was the reference): a 5 ms 1000 Hz tick each second (none at 29 and 59, a 40 ms gap around each), an 800 ms beep to start each minute (1500 Hz at the hour), a 500 or 600 Hz tone (440 Hz in minute 2) through second 44 by the station's minute table, and "At the tone, 11 hours, 13 minutes, Pacific Standard Time" ending 1.5 s before the beep. **863** is the old telephone clock: every 20 seconds "At the tone, the time will be 11 hours, 13 minutes and 40 seconds", then a 0.5 s beep, with a quiet 4 ms tick on each second between the beep and the voice. The tones are synthesized per 10 ms frame by an audio overlay (`audio_set_tx_overlay()`, `components/timeclock`) from the wall clock (SNTP), counted in samples and pulled toward it, so they land on real seconds under the voice; the voice is pieces of the weather voice pack (numbers 0-59 and 20 clock words) played with `player_play_segments()`, started so it ends 1.5 s before the beep, allowing for the player's measured start-up delay (a sentence that wouldn't fit the 20 s cycle drops "the time will be"; one started late is left for the next beep). Local time and zone name from the board's time zone (US zones and UTC are named). Without the pack's clock words it plays the tones only. About 6.5 KB of flash, 8 bytes of static RAM, 0.8 KB of heap while it runs. Tone and timing logic is host-tested (`firmware/test/host/test_clk_sched.c`); `clk_demo.c` renders it to a WAV |
| **Dial codes for a SIP server** (Settings → VOIP; "local call targets" in the code) | 🧪 new | Up to four named SIP addresses on your own network (IP or `name.local`, port, extension), each with a dial code that places a direct call: no registration, no server, the same audio path and mid-call digits as any VoIP call (`voip_dial_target()`, the `localcall` component, `DIALPLAN_OWNER_LOCALCALL`). The codes can't clash with the dial plan's other codes (the page names the clash). About 0.4 KB of static RAM. Rules host-tested (`test_localcall.c`) |
| **AI phone** ([guide](ai-phone.md), [server files](../server/ai-phone/README.md)) | 🧪 new | A voice assistant on a home server behind a local call target: faster-whisper, an Ollama model and Kokoro in an AudioSocket agent for Asterisk, one persona per extension (a general assistant, a 1925 switchboard operator...), interruptible, `#` hangs up, optional Home Assistant house control. About 2 s from the end of your speech to the reply, measured with a simulated phone. No cloud or API credits; the board does nothing special |
| **No Wi-Fi tone** (Settings → Phone) | ✅ off by default | Busy tone instead of dial tone while the board isn't on Wi-Fi. Dialling still works, so 888 can fix it |
| **Phrase lists** (Settings → Phrase lists) | ✅ | Two lists (List 1 starts with the magic 8-ball answers, at random; List 2 with three sample fortunes), each with a dial code and up to 200 phrases (one per line, 159 characters each). In order (loops back, remembers its place through a restart) or random (every phrase once before any repeats). Each phrase is spoken by the VoIP provisioner's text-to-speech and stored as `ph_<id>.wav`; saving the list makes audio only for new and changed lines and deletes the audio of removed ones. Without a provisioner, `gen_prompt.py --sync` makes the clips on a computer |
| **Scavenger hunt** (Settings → Scavenger hunt) | ✅ | Up to 30 spoken clues, each reached by dialling its number or by the ring the clue before it sets off: on another board (which fetches the clue's audio from this one) or on one of this board's own lines. Optional order rule, a "try again" message for wrong numbers, and it starts over after a set number of hours without progress (24 by default). Guide: [Scavenger hunt](scavenger-hunt.md) |
| **Digit readback on/off** | ✅ | Explicit setting (dial 821/822). Each dialled digit is spoken from the bundled `0.wav`..`9.wav`, or a touch-tone burst if those are missing |
| **Pi (dial 314)** | ✅ | Reads "three point one four one five..." aloud, 3 and the first 100 decimals, one digit clip at a time after a one-second pause, with a short breath after every 5 digits (about 50 seconds in all). A built-in code (recodable under Dial Codes); hang up to stop |
| **Wi-Fi history and radio options** | ✅ | Settings → Diagnostics. History (off by default): signal, channel and access point once a minute plus every disconnect with its reason, as a graph and a CSV download; kept in RAM (about 15 hours). Radio options (off by default): 20 MHz channels only, and 802.11b/g/n only (no Wi-Fi 6), for steadier links with some routers |
| **Wrong-number handling** | ✅ | A number that can't be completed plays three rising "intercept" tones, then a spoken message (`wrong_number.wav`, default "We're sorry. The number you dialed is not in service. Please hang up and try again."; edit the text on the Dial Codes tab), then fast busy until you hang up. The intercept tones are the North American signal and play only with the North America tone region; other regions go straight to the message. With no message the tones are followed by fast busy until you hang up (no tones and no message: reorder for 3 s, then dial tone) |
| **VoIP outbound (555-xxxx)** | ✅ | Embedded SIP UA + RTP/G.711; digest auth |
| **VoIP inbound** | ✅ | Inbound INVITE rings the line; answer on off-hook |
| **VoIP setup (Settings → VOIP)** | ✅ | Automatic: claim a number from the [VoIP provisioner](https://github.com/InaccurateLabs/Analog-Redial/blob/main/server/voip-provisioner/README.md) running next to Asterisk (HMAC-signed requests, per-board tokens). By hand: a web form plus a downloadable Asterisk setup script |
| **Board-to-board calls, local VoIP (Settings → VOIP)** | ✅ | Boards on the same Wi-Fi call each other with no server, for phones that can't share one two-line board: each line gets a free 4-digit number the first time the board is on your network (starting with 6, 7 or 9, never 1, which Bluetooth dial-out uses; change it any time), and other boards dial it. The same four digits are the default extension on a VoIP server (other boards there dial their SIP prefix, 555 unless changed, + the digits). Phones on the network that have no number yet are listed as "not set up". Boards find each other over mDNS and call directly (SIP + RTP, same audio path as VoIP); a number already used by another board is refused. The VoIP server section starts folded away until VoIP is turned on |
| **Web UI (status/log/recordings)** | ✅ | `esp_http_server`; settings page with WiFi/mode tabs |
| **WiFi provisioning (first boot / factory reset)** | ✅ | No creds, or none in range after 3 tries each → open SoftAP (named after the board once it has one) + captive setup page; BOOT-button hold (3 s) forces it without touching saved creds, (10 s) wipes them. Remembers several networks and reconnects to whichever is strongest |
| **Payphone (Settings → Payphone)** | 🧪 experimental, off by default; with the [Coin Return board](https://github.com/InaccurateLabs/Coin-Return), working on one payphone (GTE / Quadrum style) | A **phone type** card (the housing, then what handles the coins) fills in the settings that phone needs and hides the rest. Can ask for coins before a call (a spoken "please deposit" message instead of dial tone until the credit covers the price; the board's own codes can stay free); a message after each coin, queued when coins drop quickly; can hear a coin-line payphone's coin tones (1700 + 2200 Hz: one beep a nickel, two a dime, five a quarter; **untested**, no real phone's tones heard yet); a coin count, simulate buttons, a coin log and a `coin` Home Assistant event. With the coin board it reads the phone's coin switches and collects or returns the coins (on answer, at hang-up or as each drops, with a coin limit), and its Bring-up pane checks a new board and tunes the relay |
| **Event log** | ✅ | Two tiers: a short activity feed (calls, recordings, dial errors) on the Status page, and the full ring-buffer debug log under Settings → Diagnostics |

---

## 3. Firmware architecture

ESP-IDF (FreeRTOS) C, organized as components with a hardware-abstraction split so the **telephony logic never talks to registers directly** and the **VoIP path can be added without touching the state machine**.

```text
                         ┌─────────────────────────────┐
                         │        app_main             │
                         │  normal-run | bringup console│
                         └──────────────┬──────────────┘
                                        │
            ┌───────────────────────────┼───────────────────────────┐
            ▼                           ▼                           ▼
   ┌─────────────────┐        ┌──────────────────┐        ┌──────────────────┐
   │   telephony     │        │      audio        │        │      voip        │
   │ per-line FSM    │◄──────►│ I²S engine 48k    │◄──────►│ SIP/RTP          │
   │ dial collector  │        │ tone/dtmf gen     │  RTP   │                  │
   │ dialplan table  │        │ dtmf detect       │        └──────────────────┘
   └───────┬─────────┘        │ mixer / bridge    │
           │                  └─────────┬─────────┘
           ▼                            ▼
   ┌─────────────────┐        ┌──────────────────┐
   │      slic       │        │     es8388       │
   │ SHK/PD/FR/RM    │        │ I²C config       │
   │ hook+pulse FSM  │        │ route/vol/power  │
   │ ring cadence    │        └─────────┬─────────┘
   └───────┬─────────┘                  │
           ▼                            ▼
   ┌──────────────────────────────────────────────┐
   │                  board (GPIO map)             │
   └──────────────────────────────────────────────┘
```

### Components

| Component | Responsibility |
|-----------|----------------|
| `board` | Single source of truth for GPIO numbers + board-level init; probes the I2C bus and warns if the flashed config doesn't match the codec found |
| `es8388` | Codec: I²C register driver, init sequence, output routing, ADC input-line select, volume |
| `audio` | I²S std-mode master engine; TX/RX DMA; per-channel tone injection; software mixer + inter-line bridge; calls `tones`/`dtmf` |
| `tones` | Sine/dual-tone generator; call-progress tones (dial/ringback/busy) with cadence |
| `dtmf` | DTMF row/col synthesis + Goertzel decoder (8 freqs) |
| `ag1170` (SLIC) | Per-line SLIC control: SHK debounce, pulse-dial detection FSM, ring cadence task, PD/FR/RM |
| `telephony` | Per-line call state machine; merges pulse + DTMF digits into a dial buffer; drives tones, ring, audio routing; invokes dialplan; exposes hooks for VoIP |
| `dialplan` | Data-driven table of codes/services + mode flags |
| `voip` | Clean API (`register/dial/answer/hangup` + event callbacks); embedded SIP/RTP |
| `bringup` | `esp_console` commands to validate hardware step-by-step |

The diagram above is the signal path specifically — the telephony/audio/VoIP chain this section is about. Everything around it that makes the device usable is its own set of components too, not pictured since they don't sit on that signal path: `webui` (HTTP server, all settings pages) / `webauth` (the optional web password and sign-in sessions), `wifi` (station/AP mode, the multi-network connection manager, mDNS), `storage` / `sdcard` (internal flash + microSD, both behind one API), `prompts` / `i18n` (text-to-speech prompt tracking, UI string translation), `bt_companion` (BM64 UART link, pairing, call control and the one-time audio setup), `idle_power` (Wi-Fi/CPU power saving), and `activity`/`logbuf`/`logctl` (the Status page's activity feed, the full debug log, and runtime log-level control), `webhook` / `mqtt_ha` (Home Assistant), `callcap` (call recording), `player` / `recorder` (clips and messages), `aec` (echo cancellation), `voip_prov` (number provisioning) and `payphone` (the Payphone tab's settings, coin count and log, and the coin tone detector).

### Threading model (FreeRTOS tasks)

| Task | Job |
|------|-----|
| `audio_io` | High-priority I²S read/write loop, 10 ms frames at 48 kHz; tones, bridging and taps |
| `tel_fsm` | The telephony state machine for both lines: hook, digits, tones, calls, timers |
| `ag1170` | SLIC monitor: hook debounce, pulse counting, ring cadence |
| `sip`, `rtp_rx`, `rtp_tx` | VoIP signalling and G.711 media |
| `player`, `recorder` | Clip playback and message recording, one task per clip or recording |
| `homecall` | Finds other boards on the network and advertises this one |
| `wifi_mgr` | Wi-Fi connection manager (saved networks, setup network) |
| `console` / `httpd` | Bring-up console / web UI |

### VoIP seams

1. **Audio taps.** RTP reads a line's microphone audio from `audio` (`audio_rx_read`, or the echo-cancelled `audio_aec_read`) and writes the far end's audio into the line's external stream (`audio_ext_write_downlink`), converting between 8 kHz G.711 and the codec's 48 kHz.
2. **One call API.** `telephony` places and ends calls with `voip_dial()` (through a SIP server), `voip_dial_local()` (straight to another board), `voip_answer()` and `voip_hangup()`.
3. **Events into the same state machine.** `voip` reports `INCOMING`, `ANSWERED` and `CLOSED`, which `telephony` treats like the matching events of a local call.

So the whole telephony stack (dialing, tones, ring, dial plan) works with no network at all, and the board is a standalone two-phone exchange until VoIP is used.

---

## 4. Bring-up console

The serial console's hardware-test commands are listed in [Flash & test](flashing.md#6-test-the-hardware); type `help` on the console for all of them. Toolchain and build-system detail: [`firmware/README.md`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/firmware/README.md).
