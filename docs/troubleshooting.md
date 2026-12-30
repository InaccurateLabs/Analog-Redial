[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md) · **Troubleshooting**

# Troubleshooting

Find the symptom below and work down its list; the likeliest causes come first. Three tools help with almost everything:

- **Settings → Diagnostics** in the web interface has the log, the hardware self-test and bench tests that ring a bell or play a tone.
- **The serial console** works without Wi-Fi ([commands](flashing.md#6-test-the-hardware)). Start with `selftest`, which tests the hook and audio paths separately.
- **A second phone.** Trying a phone you know works tells you straight away whether the fault is in the board or the phone.

> ⚠️ **Phone lines carry real voltage:** about 48 V DC off-hook and about 60 V AC while ringing, with peaks near 90 V. Unplug the phone from the board before you work inside it, and don't touch its terminals while it rings.

## A phone won't ring

Also use this list if the bell only rings weakly.

1. **Check the handset is on the hook.** The board never rings a lifted handset. A hold button on the phone can also keep the line off-hook after you hang up. The line should show as idle on the Status page.
2. **Check quiet hours.** They keep the bell silent overnight (Settings → General).
3. **Ring it directly.** Use **Ring a phone** under Settings → Diagnostics, so that the test doesn't depend on a call or on Wi-Fi.
4. **Check the phone's ringer control.** Many phones have a volume wheel or an off switch on the base or side.
5. **Try a phone you know rings.** If that one rings well, the board is fine and the problem is in the first phone. Carry on below.
6. **Run the ring frequency test.** See the next section. Old phones that were used on party lines may only ring properly at one frequency.
7. **Check the ringer's wiring.** Unplug the phone and trace the ringer's coil and capacitor back to the line cord. They should connect across the two line wires. Party-line phones often connected one side to a separate ground wire instead, and that wire isn't connected on a two-wire line. A phone with a third "bell" wire needs a capacitor added: see [three-wire phones](three-wire-phones.md).
8. **Check the mechanics.** Flick the clapper by hand: it should swing freely and hit both gongs. Gongs are often mounted off-centre, so loosening one and turning it changes the gap.

### Ring frequency test

A normal ring is 20 Hz, but a party line could ring one phone without ringing its neighbours by giving each phone a ringer tuned to a different frequency. On 20 Hz, one of those ringers barely moves, or doesn't ring at all, even though nothing is broken. A heavy weight on the clapper or a single ringer coil can be a clue, but the test is the way to be sure.

1. Hang up the phone. Go to **Settings → Diagnostics → Ring frequency test**, choose the line, and press **Step through all**. It rings each frequency from 16 to 66 Hz for 3 seconds with a 2-second pause, about a minute in all.
2. Watch the page, which shows the frequency ringing now, and note where the bell is clearly loudest.
3. Choose that frequency and press **Ring this one** to confirm it, then try 20 Hz to compare.
4. If it isn't 20 Hz, choose it and press **Save for this line**. You can change it there or under **Settings → Hardware → Ring frequency**. It takes effect at once and is kept after a restart.

| What you hear | What it means |
|---|---|
| One frequency is clearly loudest | The ringer is tuned to it. Save that frequency |
| Loudest at 20 Hz, but still weak | Tuning isn't the problem. Check the wiring and mechanics |
| Weak or silent at every frequency | Check the wiring and mechanics, then try another phone |

The setting belongs to the line, not the phone. A normal phone plugged into that line later will ring weakly until you set it back to 20 Hz.

## No dial tone

1. **Check the line is set up.** A two-line board set to one line never uses its second line. See Settings → Hardware → Board hardware.
2. **Check whether the board notices the handset.** Watch the line's state on the Status page, or run `hookmon 20` on the console, as you lift and replace it.
3. **If it never notices the handset** and this is a v4 board, check that R14 and R12 were [removed](building.md#2-v4-only-remove-two-resistors-first). On any board, check the phone cable and the phone's hook switch.
4. **If it notices but there's no sound,** run `selftest`. It checks the audio path separately. `codec_detect` confirms that the audio chip answers.
5. **If the phone's dial tone is silent but a second phone's works,** the fault is in the first phone or its cord.

## Dialing goes wrong

- **Digits come out wrong, or get lost, on a rotary phone:** run the [rotary dial test](#rotary-dial-test). (On the console, `pulsemon` shows each pulse and its timing as you dial.)
- **Touch-tone digits aren't recognized:** run the [touch-tone test](#touch-tone-test).
- **A code does something unexpected:** look it up in Settings → Dial Codes. The Status page also lists what happened recently, including misdials.

### Rotary dial test

Dials differ by country, and they slow down with age. The board counts a pulse when the dial opens the line for 15 to 120 ms; a slower dial (some European phones run at 125 ms or more) loses digits.

1. Go to **Settings → Diagnostics → Rotary dial test** and choose the line. Lift the handset and press **Start**. The dial tone stops and nothing gets dialed.
2. Dial each digit shown (3, 6, 9, 0, 1, 0), letting the dial run back by itself, and wait for the next one. **Skip this digit** moves on.
3. The result shows how long this dial's pulses are, and for each digit how many pulses the board counts now and how many it would with the suggested limits.
4. If it suggests limits, press **Save for this line**, then dial a number to check. **Back to standard limits** undoes it.
5. **Copy report** or **Post it on GitHub** sends in the timings (no Wi-Fi details or serial number), with the phone's make, model and country if you add them. Reports are how the standard limits get better for everyone.

If it says the dial is slower than any setting allows, the dial needs cleaning and oiling: no setting can tell such long pulses from hanging up.

### Touch-tone test

Old phones can send tones that are further out of spec than the board accepts: one tone much louder than the other, or a stray tone alongside the real ones. Check first that the phone is set to tone, not pulse.

1. Go to **Settings → Diagnostics → Touch-tone test** and choose the line. Lift the handset and press **Start**. The dial tone stops and nothing gets dialed.
2. The page shows each key in turn. Press and hold it until the next one appears, about a second, and keep quiet in between. If a key doesn't work, use **Skip this key**.
3. Read the result. It shows what the board heard for each key, and how often the tone was accepted on the standard settings and on the settings it suggests.
4. If it offers them, press **Save for this line**, then run the test again or dial a number to check. **Back to standard settings** undoes this.

Looser settings make it a little likelier that speech or music is taken for a key, so the test only suggests them when a key needs them, and they only apply to that line. They belong to the line, not the phone, so use **Back to standard settings** if you plug in a different phone.

**Please send in your log.** The goal is for more phones to work with no tuning at all, and every log helps with that. It has the firmware and board details, the tone measurements and about 50 ms of audio per key, and no Wi-Fi details or serial number. **Copy log** copies it to paste into an email, **Download report** saves it as `dtmf_report.txt`, and **Post it on GitHub** opens a new [issue](https://github.com/InaccurateLabs/Analog-Redial/issues/new) with the results filled in, for you to paste the log into.

## Calls between boards

- **Dialing a number rings your own phone or plays something else:** this board's dial codes win over other boards' numbers. On a two-line board, 321 calls the other line. To use 321 as a number, change that code in Settings → Dial Codes.
- **The call fails and you go straight back to dial tone:** the other phone's line is probably in use. Check that it's hung up and that no hold button is down.
- **A number won't save because it clashes:** change the dial code it clashes with first, in Settings → Dial Codes.
- **The other board isn't listed or can't be reached:** both boards need to be on the same network. Guest networks often keep devices apart. See [VoIP setup](voip-setup.md) for calls through a server.

## Sound problems

- **Line 0 sounds weak, or everything is much quieter, after plugging in a Bluetooth module (BT401):** the module is wired straight onto line 0's audio connections, so it affects that line even while it does nothing. Check the setting first. An idle BT401 loads line 0's earpiece through its audio output (the DAC, via R16). The firmware turns that output off while nothing is playing, but only once the module is turned on: Settings → Hardware → Board hardware → **Bluetooth module: DFRobot BT401**, then **Save and reboot**. The Speaker volume slider reads the same level either way, so it doesn't show the loss. The same thing happens if the module's audio wire is fitted and the setting is left on None. With no BT401 fitted, set it back to None.
- **Harsh dial tone:** the earpiece level is too high and the line's audio input is distorting. Run the line audio level check under Settings → Diagnostics, and use its recommended level.
- **Choppy audio or dropouts on calls between boards or through a VoIP server:** see [choppy audio or dropouts](#choppy-audio-or-dropouts) below. It is nearly always the Wi-Fi.
- **You hear your own voice as an echo:** measure and turn on echo cancellation under Settings → Phone. Pick up the handset first and keep the room quiet while it measures.
- **Audio cuts out and the board restarts:** see [power problems](#power-problems).

## Choppy audio or dropouts

Words that cut in and out, robot-like sound, or short silences on a call over the network (between boards or through a VoIP server) almost always mean audio packets are arriving late or not at all. Wi-Fi is the usual cause. The board has tools to show it:

1. **Check the Wi-Fi signal.** Open the **Status** page, or **Settings → Diagnostics → Network speed**, which has a live signal meter. Above **-60 dBm** is strong, around **-70** is fair and **below -75 is weak**, and a weak signal will break up a call. The meter updates every second, along with a best and worst reading, and the radio averages its readings, so give it a few seconds after each move. Move the board or the router, or point the board's antenna somewhere clearer, and watch the meter change.
2. **Run the network test.** On the same card press **Run test**. The board pings your router five times. Under about 30 ms with nothing lost is good. Slow or lost replies mean the Wi-Fi link is the problem, not the board. A **Wi-Fi extender** between the board and the router is a common cause, since every packet then takes a second wireless hop.
3. **Look at the last call.** After a choppy call, reload **Settings → Diagnostics** and read the **Call diagnostics** card (it shows the audio packets this board received on the last network call):
   - **Packets lost** above 1% is amber and above 5% is red. Lost packets are the dropouts you heard.
   - **Longest silence between packets** over 60 ms is amber and over 150 ms is red.
   - **Late or out of order** and **Jitter** high with little loss means the network delivers the packets, but unevenly.
   - **Wi-Fi signal, start → end** shows whether the signal sank during the call.
   - **Playback buffer overflows**, **microphone underruns** and **send failures** above zero point at the board rather than the network. Open the other board's page too, because each board counts only what it received.
4. **Compare with a call that uses no Wi-Fi.** On a two-line board, call the other line (321). If that is clean and the network call isn't, it's the network.
5. **Rule out power.** A weak 5 V supply can also cut audio, usually with a restart. See [power problems](#power-problems).

If the signal is good, the loss is near zero, and it's still choppy, copy the Call diagnostics card and the log from Settings → Diagnostics and [open an issue](https://github.com/InaccurateLabs/Analog-Redial/issues) or ask in the [Discord](https://discord.gg/zEZkqfcxqE).

## Improving the Wi-Fi

The ESP32-C6 has a small printed antenna and a 2.4 GHz-only radio, so it's a modest Wi-Fi client. The firmware already keeps the radio at full power with power-save off, scans every channel and joins the strongest access point. Most of the remaining gain is in the surroundings and the router.

**Where the board sits (usually the biggest factor)**
- **Metal cases and phone bodies block Wi-Fi.** A board inside a metal rotary phone, payphone or steel box can lose 10 to 20 dB. If the signal is weak, test the board outside the case first. If that's the cause, put the board's antenna end near a plastic part or a gap in the case, or use an external antenna (below).
- **Keep metal, cables and other electronics away from the antenna end** of the module, the end of the board with the zig-zag trace. On a v4 or later board the antenna end hangs off the board's edge; don't tuck it under shelves or against a wall.
- **Height and line of sight** help more than distance. A board on a shelf by a window sees the router better than one behind a desk.
- If you can't get above -75 dBm, a **second access point** nearer the board beats a repeater. A **Wi-Fi extender** adds a second wireless hop (see [Pages load slowly](#pages-load-slowly-or-calls-break-up)).

**Router settings** (menu names are TP-Link's; others are similar)
- **Give the board a 2.4 GHz network of its own.** A name shared with the 5 GHz band (Smart Connect) lets the router steer the board between bands, and ESP32s handle that badly. A separate 2.4 GHz name, or a 2.4 GHz guest network, avoids it. Your phones and laptops can stay on the shared name.
- **Fixed channel 1, 6 or 11, 20 MHz wide.** An "Auto" channel can change by itself, which drops every ESP32 at once; a 40 MHz channel in a crowded building is less reliable than 20.
- **WPA2 is the safest security.** WPA2/WPA3 mixed works, but WPA2-only is the most compatible.
- **Wi-Fi 6 options (OFDMA, TWT)** can upset some ESP32s. Turn them off only if the board still drops out after the changes above, because they apply to every device on the router.
- **Check for a scheduled reboot or Wi-Fi schedule** if the drop-outs happen at the same time every night.
- **Transmit power** should be High.

**On the board**
- **Settings → Hardware → Low-power idle mode** turns on Wi-Fi power-save after a few idle minutes. Turn it off while you test: a sleeping radio is slower to answer and reads a weaker signal.
- **Use Settings → Diagnostics → Network speed** to compare changes: the live signal meter and the ping test show whether a move or a router change helped.
- **Settings → Diagnostics → Wi-Fi history** (off by default) records the signal and the access point once a minute, and every disconnect with its reason, then draws a graph. Leave it on overnight, then look at when the signal sinks or the board drops and why ("beacon timeout" means the signal was lost; "auth" or "AP left" means the router let go). It's kept in memory, so a restart clears it; **Download CSV** saves it.
- **Settings → Diagnostics → Wi-Fi radio options:** *20 MHz only* and *Wi-Fi 4 only (no Wi-Fi 6)*. Both are off by default. Try one at a time on a board that keeps dropping, with the history on, and compare. The board restarts when you save.
- Several boards can each remember more than one network. If a board can't reach one it joins another.

**An external antenna** The ESP32-C6-WROOM-1**U** module has a connector (U.FL) for an external antenna in place of the printed one. A small stick-on or whip antenna on a short cable can help a lot when the board is in a metal case, because the antenna can sit outside it. It isn't a cure for a weak router signal. A 2 dBi antenna in the open gains little over the printed one; the gain is in getting the antenna out of the shadow. This board's DevKit footprint is the ESP32-C6-WROOM-1 (printed antenna), so using an external antenna means a different module or board, or adding a U.FL jack. See the [Espressif hardware design guidelines](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32c6/pcb-layout-design.html) for the antenna keep-out area.

## Pages load slowly, or calls break up

Open **Settings → Diagnostics → Network speed** and press **Run test**. The board pings your router five times and shows the replies: under about 30 ms with nothing lost is good, and a slow or lossy result means the Wi-Fi link is the problem, not the board. The usual causes are a weak signal, and a **Wi-Fi extender** between the board and the router: the board joins whichever access point is strongest, which next to an extender is the extender, and every packet then takes a second wireless hop. Try the test a few times, move the board, or switch the extender off for a minute, and compare.

## Low memory, or the board restarts by itself

The board has little memory to spare: Wi-Fi, the phone lines, the audio and the web page take most of it. Each feature you turn on takes a little more for as long as it's on: a Bluetooth module, a second line, VoIP, Home Assistant, weather, live call audio, the scavenger hunt, phrase lists, automatic updates, a coin board. Features that are off use next to none, so the more you turn on, the less is left over.

Day to day that doesn't show. It shows in the moments that need extra memory for a short time: uploading audio (Settings → Dial Codes, or `gen_prompt.py`), installing an update, or a big page opening during a call. With many features on, one of these can fail, or the board can restart by itself (Settings → Hardware counts the restarts).

When memory gets low, every page shows a **This board is running low on memory** notice, with the features this board could turn off, Bluetooth first because it uses the most. **Dismiss** hides it until the next restart. To get memory back:

- Turn off what you don't use, then restart the board (Settings → Hardware): some features only hand their memory back at a restart.
- Empty the phrase lists you don't use, and delete the scavenger hunt's steps when no hunt is running.
- Upload audio and install updates while the phones are idle.
- If the board restarts repeatably when you trigger a specific action even with features turned off, a task may be running out of stack space. Connect USB and watch `idf.py monitor` for `***ERROR*** A stack overflow in task <name> has been detected.` (and check `http://<board>/api/tasks` for any task with very low `stack_free_min`), then report the task name.

## Can't reach the board

1. **Check the status light** ([what each colour means](setup.md#7-the-status-light)). A green slow blink that continues after boot means setup mode: join the board's own Wi-Fi network as in [Get it on your Wi-Fi](setup.md#1-get-it-on-your-wi-fi).
2. **Try its IP address** instead of `name.local`. Your router's device list shows it, or run `wifi_status` on the console. Not every device or browser resolves `.local` names.
3. **Check the network.** The board uses 2.4 GHz Wi-Fi only, and your computer has to be on a network that can reach it.
4. **Use rescue mode.** Hold BOOT for 3 seconds with the board running. It brings up its own network, keeping your saved ones. Browse to 192.168.4.1. See [The BOOT button](setup.md#8-the-boot-button-rescue-and-reset), which also covers a forgotten web password.

## Power problems

- **Amber double blink, or a brownout banner:** the board restarted because its supply dipped. Use a 5 V supply rated 2 A or more. Some battery packs and weak USB ports can't keep up, especially while ringing.
- **A v5 board with a 30-pin clone module won't power up properly:** on a v5 board (not v5.1), the clone's bottom-right 5V pin must be removed, because the footprint ties it to GND. See [the clone module notes](bom.md#microcontroller-module-32-pin-or-30-pin-clone).
- **A v6 board stays dead on the DC jack but works on USB-C:** the adapter is probably above about 6 V, and the board's over-voltage switch (U7) has cut it off to protect it. Use a regulated 5-6 V, 2 A adapter, centre-positive. (On v4 and v5 a 9 V or 12 V adapter damages the board instead: see [the parts page](bom.md#power-either-input-and-2a).)

## Updating and flashing

- **"Check for updates" fails:** the browser does the download, so the computer or phone you're using needs internet access, not just a connection to the board.
- **An update seems to have been undone:** if a new version doesn't start, the board goes back to the old one by itself. Check the log under Settings → Diagnostics.
- **Something stopped working after a beta update:** Settings → Hardware → Firmware → **Go back to stable** reinstalls the stable release and sets the update channel back to Stable, so the beta doesn't come back that night. Please report what broke on GitHub, with the beta's version.
- **The computer can't see the board:** use the DevKit's USB-C port marked **USB**, not **UART**, and a cable that carries data. Close any serial monitor that is still holding the port. Then check it's listed:
  - **macOS:** `ls /dev/cu.usbmodem*`
  - **Linux:** `ls /dev/ttyACM*`. "Permission denied" means your user isn't in the `dialout` group yet (see [step 2 of flashing](flashing.md#2-install-the-toolchain-once)); a flash that fails right after plugging in is often ModemManager probing the port, so wait 10 seconds and retry.
  - **Windows:** Device Manager → *Ports (COM & LPT)* → "USB Serial Device (COMn)".
  - **Any OS:** `python serial_probe.py` in `firmware/bringup/`, from the ESP-IDF terminal, lists the boards it finds.
- **A clone ESP32 module never shows up on serial:** check that every pin of the module is soldered, on both the top and the bottom of the board, and that the pads on the back of the board are cut or bridged as the [build guide](building.md) says (JP2 and JP3 on v5 and later, set for the clone). A cold or missing joint on a USB or boot pin is enough to stop it enumerating.
- **The serial port is missing, or the console is silent:** press the **RESET** button once while the board is starting (or unplug the USB cable and plug it back in); the port often comes back. If it doesn't, hold **BOOT** while you tap RESET and then let go: that starts the chip's built-in downloader, which brings the port back for flashing but is not the app's console. Holding BOOT for about 3 seconds *with the firmware running* does something else: it starts [rescue mode](setup.md#8-the-boot-button-rescue-and-reset).
- **Flashing fails or the board stays in flashing mode afterwards:** try again once or twice. If it's still stuck, unplug the USB cable and plug it back in.
- **The serial monitor restarts the board:** opening the port resets it. That's normal for this chip's USB, and it ends any call in progress.

---

**Back to: [Home](../README.md) · [Set up & use](setup.md)**
