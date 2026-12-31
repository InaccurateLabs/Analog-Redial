[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · **4 · Set up & use**

# 4 · Set up & use

Get a flashed board onto your Wi-Fi. This describes everything you can do from its web interface. If someone handed you a ready-made board, start here. If something isn't working, see [Troubleshooting](troubleshooting.md).

## 1. Get it on your Wi-Fi

Power the board up. With no Wi-Fi saved yet, it makes **its own Wi-Fi network** for setup:

1. On your phone or laptop, join the open network **`AnalogRedial-XXXX`**.
2. A setup page should pop up. If it doesn't, browse to **`http://192.168.4.1`**.
3. Enter your home Wi-Fi name and password, and optionally give the board a name. Submit, and it reboots onto your network.

The board needs **2.4 GHz** Wi-Fi; the ESP32-C6 can't use 5 GHz.

The phones work before any of this: dial tone, calls between the two lines, clips and recordings all run without a network. Wi-Fi is for modifying settings through the web interface, and VoIP.

## 2. Open the web interface

Browse to **`http://phone.local`** from any device on the same Wi-Fi. If you named the board, it's `http://<name>.local` instead.

- **More than one board?** If `phone` is already taken on the network, the board uses `phone1`, `phone2` and so on. Give each board its own name in Settings → General to keep it fixed.
- **`.local` not loading?** Some networks don't pass these names. Find the board in your router's list of connected devices and open its IP address directly.
- **Web password (optional).** Out of the box, anyone on your Wi-Fi can change the settings. Settings → General → **Web password** turns on a password: settings pages can still be viewed, but changing anything asks you to sign in, and so does everything to do with recordings and stored audio: the Recordings page, playing, downloading and deleting them. Scripts pass it with `curl -u admin:PASSWORD`, or by setting `REDIAL_PASSWORD` for the tools in `firmware/bringup/`. The board talks plain HTTP, so the password crosses your network unencrypted: it keeps out casual changes and other websites, not someone watching your Wi-Fi traffic.
  - **How long you stay signed in** is a setting: until you close the browser, 1, 7, 30 (the default), 90 days or 1 year. That's the *sign-in*; the password itself never expires. Restarting the board always signs everyone out.
  - **A hint** (optional, up to 80 characters) is shown on the sign-in page. Anyone who can reach the board can read it, so describe the password ("the dog + the year"); don't write it. The board refuses a hint that is the password.
  - Forgot it? See [§8](#8-the-boot-button-rescue-and-reset).

## 3. Dialing

On a touch-tone phone, **#** ends a number at once instead of waiting for the pause after the last digit. Dial codes you set can also use **\*** and **#** (`*72`, say), and Bluetooth dial-out passes them on for service codes like `*86#`.

The **Status** page always shows the board's current dial codes. The defaults:

| Dial | What happens |
|------|--------------|
| **0** | Operator: a spoken help message |
| **211** | Record a message after the beep. Play or download it under Recordings. Spoken prompts start about a second after you dial, so you have time to get the handset to your ear |
| **314** | Reads pi aloud: "three point one four one five...", the first 100 decimals. Hang up to stop |
| **321** | Ring the other phone (two-line boards) |
| **256** | Alarm ("ALM" on the keypad): asks "What time should the alarm ring?", then dial the time as four digits on a 24 hour clock (0730 is 7:30 am, 1815 is 6:15 pm); dial 9 9 instead to cancel. At that time the phone rings in its own pattern (three 2-second rings, repeated up to 8 times; change it on the Alarm card in Settings → Dial Codes) until you pick up, then says "This is your alarm." Rings once, at the next matching time, kept through a restart; needs the board's clock, which it gets over Wi-Fi |
| **412** | A dial-up modem sound, for old times' sake |
| **852** | Timer (the keypad's middle column, top to bottom): asks "How many minutes for the timer?", then dial 1 or 2 digits (1-99; a single 0 cancels). One second after the last digit the timer is set and dial tone returns. When it's up the phone rings, up to four times, until you pick up (the ring pattern is on the Timer card), then says "Your timer is done." (change the words in Settings → Dial Codes, Timer card). One timer per line, forgotten if the board restarts |
| **674** | Answering machine messages ("MSG" on the keypad): plays them oldest first. After each one, dial **1** to hear it again, **3** to delete it, or **5** for the next. Deleting or skipping says "Next message." and plays the next one; with none left it says "You have no new messages." The keys work while a message is playing too |
| **1212** | The weather report, once it's set up (Settings → Dial Codes, Weather report card): pick a place by name, download the voice pack once, and dialing reads the forecast, for example "Right now, partly cloudy, and 58 degrees. Today, partly cloudy, with a high of 64 and a low of 51. 20 percent chance of rain." Tick which parts it reads: right now, today (after 5 pm, tonight's low) and tomorrow; Fahrenheit or Celsius (picking a place sets it: Fahrenheit in the US, Celsius in most other countries; you can change it). The forecast comes from [Open-Meteo](https://open-meteo.com) once an hour. The voice pack (1 to 2 MB) goes in internal storage; an 8 MB board without a microSD card gets French and Italian at half the size |
| **8675309** | A short spoken message: "If you're trying to reach Jenny, she's not home right now." |
| A board's 4-digit number | A VoIP call straight to another Analog Redial board on your network, no server. Each board's number is on its Settings → VOIP page ([VoIP setup](voip-setup.md)) |
| **555** + 4 digits | A VoIP call to that extension on your SIP server ([VoIP setup](voip-setup.md)) |
| **821** / **822** | Digit readback off / on: each digit you dial is spoken back to you |
| **899** | Record this line's answering-machine greeting |
| **811** | Ring back: hang up, and two seconds later the phone rings (up to four times). For testing the bell, or calling someone to the phone |
| **888** | Wi-Fi setup: the board restarts as its own Wi-Fi network, the same as holding BOOT for 3 seconds ([§8](#8-the-boot-button-rescue-and-reset)). Refused while the other line is in use |
| **744** | Wi-Fi signal meter (SIG): short beeps twice a second, higher in pitch for a stronger signal. Move or turn the board and listen for the highest beep; give it a second or two after each move. A low buzz means it isn't on Wi-Fi. Hang up, or dial any key, to stop |
| **6478** | Time, WWV style ("NIST" on the keypad): the sound of the US time station. A tick every second, a long beep at the start of each minute (higher at the top of the hour), the station's 500 and 600 Hz background tones, and just before each beep a voice saying the time: "At the tone, 11 hours, 13 minutes, Pacific Standard Time" (24-hour clock). It takes the time from the internet, the zone from Settings (the voice names the US zones and UTC; other zones are "local time"), and the words from the weather voice pack: download it first (see 1212 above), and download it again after an update that adds words. Hang up or dial any key to stop; after 10 minutes the phone plays the off-hook tone |
| **863** or **8463** | Time, telephone-clock style ("TOD" or "TIME" on the keypad): every 20 seconds a voice says "At the tone, the time will be 11 hours, 13 minutes and 40 seconds, Pacific Standard Time", and a beep marks it. Same time, zone and voice pack as 6478, and the same ending |
| A phrase list's code | The list's next phrase (Settings → Phrase lists): in order, or at random |
| The scavenger hunt's numbers | While a hunt is on, 0 and each clue's number play its clues (Settings → Scavenger hunt, [Scavenger hunt](scavenger-hunt.md)) |

Add your own codes with your own audio in Settings → Dial Codes. The built-in codes above can be given other codes there too (Built-in codes card); clear a box to put the original back.

**Make a code switch something.** Four spare pins can drive things: on v6 they're on header J10 (P4–P7) and always available; on v4 and v5 they're GPIO18–21 on header J5, on a one-line board with no microSD card. Under Settings → Dial Codes → **Pin outputs**, pick a code, a pin and a time: dial it and that pin goes high for that many seconds (or toggles, if you set 0). Wire a relay or a MOSFET to it to unlock a door, sound a buzzer, switch a lamp. The output is 3.3 V at only a few mA, so don't connect a solenoid directly. It will often switch a 5 V relay module, but check that yours does (the parts page says what to look for). On v4 and v5, set the board to "Pin outputs" under Settings → Hardware → Board hardware, take the four shunts off J5, and leave the microSD socket empty. The card shows what's in the way if it isn't active. The card above it, **J10 outputs** (**J5 outputs** on v4 and v5), switches each pin on or off by hand, for testing what's wired to it.

**Home Assistant (experimental).** The board can POST every pickup, hang-up, dial code and incoming ring to a Home Assistant webhook, and Home Assistant can ring a phone or fire a pin output over HTTP. Or turn on MQTT and the board appears in Home Assistant as a device. Home Assistant codes are dial codes whose only job is to tell Home Assistant they were dialed. All three are on the **Settings → HA** tab, with its on/off switch at the top. It is not tied to Home Assistant: the webhook and MQTT work with any system that speaks plain HTTP or MQTT (see the end of [Home Assistant](home-assistant.md)). Experimental: see [Home Assistant](home-assistant.md).

**OSC (beta).** For show and music software such as TouchDesigner: the same events go out as OSC messages, and the program can ring a phone back. Off by default, on the **Settings → OSC** tab. See [OSC](osc.md).


## 4. The web interface

Click any picture for the full page.

<table>
  <tr>
    <td width="40%"><a href="UI_screenshots/status.png"><img src="UI_screenshots/thumbs/status.png" alt="Status page"></a></td>
    <td valign="top"><b>Status.</b> Each line's state and last caller, this
    phone's number and the other phones on your network it can call, Wi-Fi
    and storage, recent activity (calls, recordings, misdials) and the dial
    guide. On a new board it also shows a one-time setup card for the board
    name and hardware type.</td>
  </tr>
  <tr>
    <td><a href="UI_screenshots/recordings.png"><img src="UI_screenshots/thumbs/recordings.png" alt="Recordings page"></a></td>
    <td valign="top"><b>Recordings.</b> Messages left with 211 and on the
    answering machine: length, time, play, download, delete.</td>
  </tr>
  <tr>
    <td><a href="UI_screenshots/settings-general.png"><img src="UI_screenshots/thumbs/settings-general.png" alt="General settings"></a></td>
    <td valign="top"><b>Settings → General.</b> Board name, the browser tab icon (olive, or blue
    for a payphone), saved Wi-Fi
    networks, the board's hardware (the number of lines and, on v4 and v5,
    what J5 is used for: a second line, microSD or pin outputs; and the
    Bluetooth module), time zone, quiet
    hours that keep the bell silent overnight, and the passwords.</td>
  </tr>
  <tr>
    <td><a href="UI_screenshots/settings-phone.png"><img src="UI_screenshots/thumbs/settings-phone.png" alt="Phone settings"></a></td>
    <td valign="top"><b>Settings → Phone.</b> The answering machine
    per line, your country's dial tone, the off-hook alert, echo
    cancellation, digit readback, voice effects, intercom mode, earpiece
    volume, and an optional busy tone instead of dial tone while the board is
    off Wi-Fi.</td>
  </tr>
  <tr>
    <td><a href="UI_screenshots/settings-dialcodes.png"><img src="UI_screenshots/thumbs/settings-dialcodes.png" alt="Dial codes and prompts"></a></td>
    <td valign="top"><b>Settings → Dial Codes.</b> Every clip code
    and its audio, editable: change a code, upload new audio, or add a new
    one. Also the operator message, the record-message prompt, the timer's
    spoken question and message, and the pin outputs.</td>
  </tr>
  <tr>
    <td><a href="UI_screenshots/settings-voip.png"><img src="UI_screenshots/thumbs/settings-voip.png" alt="VoIP settings"></a></td>
    <td valign="top"><b>Settings → VOIP.</b> Each line's board-to-board
    number and the other phones found on your network; then, folded away until
    VoIP is turned on, the SIP server and per-line extension, registration
    status, and a generated setup script for your Asterisk server. Walkthrough
    in §6 below.</td>
  </tr>
  <tr>
    <td><a href="UI_screenshots/settings-hardware.png"><img src="UI_screenshots/thumbs/settings-hardware.png" alt="Hardware settings"></a></td>
    <td valign="top"><b>Settings → Hardware.</b> Board and chip
    details, low-power idle mode (on by default; it saves power when the
    phones have been idle for a few minutes), each line's ring frequency, firmware updates (with a check for new
    releases, and automatic updates), restart counts, the memory map, and resets.</td>
  </tr>
  <tr>
    <td><a href="UI_screenshots/settings-storage.png"><img src="UI_screenshots/thumbs/settings-storage.png" alt="Storage settings"></a></td>
    <td valign="top"><b>Settings → Storage.</b> A file manager for the
    board's flash and the microSD card.</td>
  </tr>
  <tr>
    <td><a href="UI_screenshots/settings-diag.png"><img src="UI_screenshots/thumbs/settings-diag.png" alt="Diagnostics"></a></td>
    <td valign="top"><b>Settings → Diagnostics.</b> The full log, log
    level, the hardware self-test (including a line audio level check that
    recommends an earpiece level, with a button to apply it), a
    ring frequency test for a phone that rings weakly, and a one-shot <b>call recording</b>: arm
    it, lift the handset, and the whole call (dial tone, dialing, voice) is
    saved as a stereo WAV: to the microSD card (up to 20 minutes), or with
    no card to internal flash (a minute or two, using only free space).
    <b>Live call audio</b> sends a line's call, both voices, to OBS or VLC
    on your network as it happens, for filming a video: turn it on (for one
    line at a time), copy its link into an OBS Media Source.</td>
  </tr>
</table>

**Settings → Phrase lists** has two **phrase lists** (List 1 starts with magic 8-ball answers, at random; List 2 with three sample fortunes). A list is a dial code and a box of phrases, one per line: dialling the code plays the next phrase, in order (looping back to the start) or at random (each once before any repeats). Use it for fortunes, charades or compliments; the (i) on a list has more ideas. **Settings → Scavenger hunt** is a [chain of spoken clues](scavenger-hunt.md), each reached by dialling an answer or by another phone ringing. Your VoIP provisioner speaks every phrase and clue ([VoIP setup](voip-setup.md)), or, without one, a script on your laptop makes the audio and uploads it (the page shows the command).

Optional features (VoIP, Bluetooth, Home Assistant, OSC, Payphone) always have their tab, so you can read how they work first. A bar at the top says whether the feature is on: VoIP, Home Assistant and Payphone have their switch there, and Bluetooth turns on when you choose its module in Board hardware. Settings are kept while a feature is off. Bluetooth needs a v5 or v6 board with a Bluetooth board (BM64 or BT401) on its expansion header: [how to build the BT401 one](bt401.md).

## 5. Your own audio

**From the browser:** Settings → Dial Codes takes almost any audio file (MP3, OGG, M4A, WAV, even a video's sound), up to 4 minutes 20 seconds. Your browser converts it to the board's own format, an 8 kHz mono WAV that takes 8 KB a second, and uploads that; your original stays on your computer. Changes take effect immediately, no rebuild. A clip that is still an MP3 from an older version can fail to play when the board is short of memory: click **edit** next to it, then **Convert file**.

**From the command line:** `firmware/bringup/gen_prompt.py` makes a clip from an MP3 or from text (text-to-speech on your computer) and uploads it. It runs on macOS, Linux and Windows (`python gen_prompt.py` there); text and WAV files need nothing else installed, while an MP3 needs [ffmpeg](https://ffmpeg.org) on Linux and Windows. To build your own clips into every firmware image instead, see [`firmware/assets/README.md`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/firmware/assets/README.md).

Each dial code's file name is editable in Settings → Dial Codes, so a built-in code can point at a different clip without being removed.

Use audio you have the rights to. The board ships with its spoken prompts (the operator message, the record-message prompt, the timer's question and message, the answering machine's default greeting, the Jenny message and the spoken digits), made with an open text-to-speech voice, and a public-domain modem sound.

## 6. VoIP

VoIP has two uses. **Between your own boards** it needs nothing: each line gets a 4-digit number on first start, and you dial another board's number to ring it. **Through a server**, register one or both lines with Asterisk, FreePBX or another SIP server to call beyond your network, then dial **555** + an extension (the same four digits by default). With the VoIP provisioner running next to Asterisk, it's one button: Settings → VOIP → Automatic setup, pick a number, **Register**. Otherwise fill in the form, download the generated setup script and run it on your server. Calls stay on your local network (no encryption). Walkthrough: [VoIP setup](voip-setup.md).

## 7. The status light

The DevKit's RGB LED shows what the board is doing. It's deliberately dim.

| Light | Meaning |
|---|---|
| **Red, fast blink** | Starting up |
| **Red, slow blink** | Something failed to start, but the board is running. Check Settings → Diagnostics |
| **Green, slow blink** | Joining Wi-Fi, or waiting in setup mode. If it keeps blinking after boot, it's in setup mode: see [§1](#1-get-it-on-your-wi-fi) |
| **Green, solid** (30 s) | Just joined Wi-Fi |
| **Off** | Running normally |
| **Yellow, fast blink** | Installing a firmware update. Don't unplug it |
| **Amber, double blink every 2 s** | The board restarted because its power supply dipped (a brownout). Dismiss the banner on any page; use a 5 V, 2 A supply |
| **Blue, slow blink** | Bluetooth pairing (v5, v6) |
| **Blue, solid** (5 s) | A phone just connected over Bluetooth (v5, v6) |

## 8. The BOOT button: rescue and reset

With the board **running**, hold the **BOOT** button on the DevKit:

| Hold | What happens |
|------|--------------|
| **3 seconds, then let go** | **Rescue mode.** The board brings up its own Wi-Fi network (named after the board) for one session, keeping your saved networks. Join it and browse to **192.168.4.1** for the full web interface, which doesn't ask for the web password there, so you can remove a forgotten one (Settings → General). Use this when it can't reach the network in front of it |
| **10 seconds** | **Forget Wi-Fi.** Erases saved networks and the web password, and restarts in setup mode ([§1](#1-get-it-on-your-wi-fi)) |

The light changes at the 3-second mark so you know when to let go. Dialling **888** on a phone does the same as rescue mode, without opening the case. Holding BOOT **while plugging in** does something different: it puts the chip in USB flashing mode.

With the board plugged into a computer, the serial console command `webpass clear` also removes a forgotten web password.

## 9. Updating the firmware

**From the web page.** Settings → Hardware → Firmware shows the version this board runs and a **Check for updates** button. When a newer release exists for this board type it says so, shows what changed, and **Install** does the rest: your browser downloads the release and hands it to the board, which writes it to the spare slot and restarts into it. If the new version doesn't start, the board goes back to the old one by itself. A banner on every page tells you when an update is out; "Not now" hides it for that version. It needs a browser that's online.

**Automatically.** In the same card, **Install new releases automatically** has the board check GitHub itself once a night, at the hour you pick (2:00 am unless changed), and install a newer release for its board type the same way, while the phones are idle. **Check and update now** does it at once; the page may not answer for a minute while it checks. It's off unless you turn it on. While the board downloads an update itself, its pages show an "Updating the firmware" notice with how far it has got, and reload by themselves; the board needs its memory for the download.

**Stable or beta.** **Update channel** in the same card is **Stable** unless you change it. **Beta** also gets test releases (versions like `v1.6.0-beta.2`) before they become stable, both from Check for updates and from automatic updates. They have the newest features and may have bugs: report what you find on GitHub. When the stable release comes out, a beta board moves onto it. If a beta misbehaves, **Go back to stable** in the Firmware card reinstalls the current stable release and sets the channel back to Stable. **Revert to previous version** switches back to whatever was installed before the last update.

**By hand.** Build a new image ([step 3](flashing.md)) and either flash it over USB, or upload the `rotary_phone_gateway.bin` from your build directory in the same Firmware card. The board checks that the file is a firmware image for this board type before it will use it.

**When USB is still needed.** A board's first flash, and moving a board to a newer flash layout (a board keeps working on its old layout until then, and web updates never change it). Moving to a new layout erases recordings and clips, so download any you want to keep first. Settings are kept.

## 10. Payphones

The board works with a payphone just as with any other phone: it gives dial tone, rings the bell, reads the dial or keypad, and handles calls and every other feature the same way.

**Settings → Payphone (experimental)** adds what a payphone needs. Start with the **Phone type** card: pick the housing (for example a Quadrum / GTE 120B style, or a Western Electric single-slot), then what handles its coins:

| What handles the coins | What the board does | Works with Analog Redial's coin features? |
|---|---|---|
| Coin switches and coin relay wired to the [Coin Return board](https://github.com/InaccurateLabs/Coin-Return/blob/main/docs/hardware-coin-board.md) | counts the coins, asks for them before a call, and collects or returns them | **yes** (one GTE / Quadrum phone) |
| Its own smart board (Elcotel, Protel and others), working and programmed | nothing: the phone does it all, and the board just gives it a line | **no**: see below |
| No coin board, used as a phone | works as a phone; listens for coin tones in case the phone sends them (untested) | untested |
| A coin-line totalizer that sends coin tones | hears the coin tones and asks for coins before a call (untested) | untested |
| A Western Electric 3-slot's own bell and gong, heard on the line | hears each coin and asks for coins before a call; can't collect or return them | **yes** (one Western Electric 233) |
| No coin parts (coinless) | nothing: it is a normal phone | not needed |

**A phone that says each coin's value as it drops** ("5 cents", "10 cents") has a smart board with an electronic coin validator, such as a Protel 7000. That board counts the coins and works the coin relay itself, so Analog Redial and the [Coin Return board](https://github.com/InaccurateLabs/Coin-Return) can't run them. To use the coin board, the smart board has to be removed or bypassed, and the keypad, hookswitch and handset then need a circuit of their own to reach Analog Redial (a conversion kit or a donor phone's board).

The card fills in the settings that phone needs and hides the cards that don't apply; "Show all settings" brings them back, and "Other, or not sure" sets nothing. [telesfor.org's payphone wiki](https://telesfor.org/payphones/doku.php?id=smart) helps to identify a phone. The settings themselves:

- **Coin tones (untested):** a payphone whose totalizer still works sends a tone down the line for each coin, and the board hears them while the handset is up: one beep for a nickel, two for a dime, five short ones for a quarter. Not every phone converted for home use still sends them; drop a coin and watch the tab's log.
- **Coin required:** lifting the handset plays a spoken "please deposit" message instead of dial tone until the coins add up to the price of a call. Calls need the credit. Each dial code on the Dial Codes tab has a **Free** tick (shown while payphone features are on) to let it run with no coin; untick it and the code waits for coins. A number dialed before the coins are in isn't lost: once the coins cover it, the board says the coin's message, waits a second and dials it (dial 1212, hear "please deposit", drop a quarter, and the weather plays). Dialing again instead replaces it.
- **A message after a coin**, one for each coin or one for all, starting at once and queued when coins drop quickly; dial tone comes back right after it.
- **What happens to the coins:** collected when the call is answered, held until the handset goes down, or collected as each one drops; what happens when the handset goes down without an answered call (a wrong number, no answer, a busy line): returned, collected, or collected only if one of the board's codes (weather, time and so on) was used; and a limit (8 by default) at which the coins held are released at once, so the hopper doesn't jam.
- **A coin count** with a reset, simulate buttons for testing, a log of every coin, and a `coin` event for Home Assistant.

Set the two spoken messages' text on the tab, then generate their audio like the operator message (the tab shows the command).

**The coin mechanism itself**, meaning the coin switches and the relay that collects or returns coins, needs the separate [Coin Return board](https://github.com/InaccurateLabs/Coin-Return/blob/main/docs/hardware-coin-board.md). It works on a GTE / Quadrum style payphone; other phones haven't been tried yet. Its settings are on the same tab (Settings pane, Coin board card), and the Bring-up pane walks through a new board, and a phone it hasn't met, step by step.

Also still to find out: whether the board can sit inside a payphone's metal housing and still reach Wi-Fi and Bluetooth through it.

---

**Back to: [Home](../README.md)**
