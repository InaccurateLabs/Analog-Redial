[Home](../README.md) · [1 · Get a board](board.md) · **2 · Parts & assembly** · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md)

# 2 · Parts

The parts you solder yourself. The surface-mount parts come already placed on the board from the fab ([step 1](board.md)). Once you have everything, continue to [assembly](building.md).

Mark rows done in the leading empty column as you buy them.

Reference designators: **U1** = ESP32-C6-DevKitC-1, **U3**/**U4** = AG1171 SLICs, **J8**/**J9** = their RJ12 jacks, **J1** = DC jack, **Card1** = microSD socket. On v6, **J10** = extra I/O header and **J11** = I²C accessory header. On v4 and v5, **J5** = line-1/microSD jumper header.

**v6 is the current board**, and its parts are the same as v5's apart from the J5 header (gone) and two optional JST headers (added). Each section below says where v6 differs.

---

## Build options

**On v6 there's nothing to choose:** two lines, the microSD card and four spare pins (on J10) all work together. Fit the second line's parts if you want two lines; put a card in if you want microSD. The rest of this section is for v4 and v5.

| Build | Lines | microSD | J5 jumpers | Parts |
|-------|-------|---------|------------|-------|
| **Dual line** | **J9** + **J8** | No | All four pairs bridged | Base board **+ second line** |
| **Single line + microSD** | **J9** only | **Card1** | Open, no shunts | Base board only |
| **Single line + your own gadgets** | **J9** only | No | Open, no shunts | Base board only. **J5** pins 1, 3, 5 and 7 are free for your wires: see below |

**Four spare pins, one job at a time.** The board has four spare pins that can do one job at a time, and the **J5** jumpers choose which. With the jumpers **on**, they run the second phone line. With the jumpers **off**, they read a microSD card if one is in the slot, or they're free for your own wires (a relay, a light, a buzzer) if not. So it's a second line, or microSD, or your own gadgets: one of the three.

The firmware checks: put a card in a board set up for two lines and it shuts line 1 off and shows a warning in the web interface until you remove the card or switch the board to single-line in Settings → Hardware → Board hardware.

Without microSD, recordings go to internal flash: about 6.9 MB on a 16 MB module, 2.1 MB on an 8 MB one ([what that means in minutes](#flash-size-16-mb-or-8-mb)).

**Your own gadgets.** With the jumpers off and no card in the slot, the four pins (GPIO18–21) are free on the odd-numbered pins of **J5**:

| J5 pin | GPIO |
|--------|------|
| 1 | 21 |
| 3 | 20 |
| 5 | 19 |
| 7 | 18 |

Leave the shunts off (with one in, the pin is wired to line 1's chip), leave the microSD socket empty, and set J5 to "Pin outputs" in Settings → Hardware → Board hardware. Then **Settings → Dial Codes → Pin outputs** connects a dial code to a pin: it goes high for a few seconds, or toggles. The output is **3.3 V** and only a few mA, so switch a relay or MOSFET with it rather than a load directly; take ground from any GND on the board.

**Check your relay.** 3.3 V will often switch a 5 V relay *module* (one with its own transistor or optocoupler), but confirm that yours does:

- A bare relay coil needs a transistor between the pin and the coil.
- Some modules switch on a *low* input, so a "high" pin turns them off.
- The pins float from power-up until the first dial code fires, so if the input must stay off in the meantime, add a 10 kΩ resistor from it to ground.

---

## Base board: every build · about $19

**Shortcut: [DigiKey parts list for a two-line board](https://www.digikey.com/en/mylists/list/WF3K3HFAQY)**, ready to add to a cart. For a single-line board, leave out the parts in *Second phone line*.

DigiKey prices are for quantity 1, checked September 2026, before shipping (about $5). Generic 2.54 mm headers and M3 hardware aren't priced.

| | Qty | Component | DigiKey | AliExpress | Notes |
|---|-----|-----------|---------|------------|-------|
| | 1 | **U1** ESP32-C6-DevKitC-1 | [8 MB, 32-pin](https://www.digikey.com/en/products/detail/espressif-systems/ESP32-C6-DEVKITC-1-N8/17728861) $9.00 | [16 MB, 32-pin](https://www.aliexpress.us/item/3256806563223929.html) $7.72 <br> 16 MB 30-pin $4 variant on Ali/Amazon, requires a board mod and 5V DC jack power.  | **16 MB recommended, 8 MB fine.** 8 MB just leaves less room for recordings (see [Flash size](#flash-size-16-mb-or-8-mb)). DigiKey stocks the 8 MB only. Use the **32-pin** module if possible; see [Microcontroller module](#microcontroller-module-32-pin-or-30-pin-clone) |
| | 1 | **U4** AG1171 SLIC (line 0, at **J9**) | [DigiKey](https://www.digikey.com/en/products/detail/silvertel/AG1171/21187236) $8.50 | [AliExpress](https://www.aliexpress.us/item/3256804758849823.html) $3.79 | 14-pin SIL module. DigiKey lead time can be 16 weeks, so buy a spare |
| | 1 | **C16** 470 µF 16 V radial electrolytic | [DigiKey](https://www.digikey.com/en/products/detail/rubycon/16YXJ470M8X11-5/3134104) $0.42 | [AliExpress](https://www.aliexpress.us/item/2255799897996539.html) $1.99 / 20 | Rubycon **16YXJ470M8X11.5**, or any 470 µF ≥16 V that is 8 mm across with 3.5 mm lead spacing |
| | 1 | **J9** RJ12 jack, horizontal, 6p4c | [DigiKey](https://www.digikey.com/en/products/detail/adam-tech/MTJ-645X1/9832248) $0.27 | [AliExpress](https://www.aliexpress.us/item/3256810043215346.html) $3.38 / 10 | Adam Tech **MTJ-645X1**. Alternatives: Amphenol [87180-062LF](https://www.digikey.com/en/products/detail/amphenol-cs-fci/87180-062LF/1001369) or [54601-006](https://www.digikey.com/en/products/detail/amphenol-icc/54601-006/1158894). On AliExpress pick the **322** variant |
| | 1 | **J5** 2×4 pin header, 2.54 mm (v4 and v5 only) | [DigiKey](https://www.digikey.com/en/products/detail/same-sky-formerly-cui-devices/SSK03-MPH-254-B4/28772142) $0.13 | | **SSK03-MPH-254-B4**, or two 1×4 strips cut from any header stock. Fitted on every v4/v5 build; v6 has no J5 |

## Second phone line · +about $10

| | Qty | Component | DigiKey | AliExpress | Notes |
|---|-----|-----------|---------|------------|-------|
| | 1 | **U3** AG1171 SLIC (line 1, at **J8**) | same as **U4** | same as **U4** | |
| | 1 | **C17** 470 µF 16 V radial | same as **C16** | same as **C16** | |
| | 1 | **J8** RJ12 jack | same as **J9** | same as **J9** | |
| | 4 | **J5** jumper shunts, 2.54 mm (v4 and v5 only) | [DigiKey](https://www.digikey.com/en/products/detail/sullins-connector-solutions/QPC02SXGN-RC/2618262) $0.29 / 10 | | **QPC02SXGN-RC**. Bridge all four pairs: 1-2, 3-4, 5-6, 7-8 |

## v6 only: extra I/O and accessory headers (optional)

| | Qty | Component | Notes |
|---|-----|-----------|-------|
| | 1 | **J10** JST XH 7-pin vertical header, **B7B-XH-A** | Extra I/O: +5 V, P4-P7, +3.3 V, GND. Mates with an XHP-7 housing and SXH-001T-P0.6 crimps. Fit it to use the pin outputs; pinout in the [v6 reference](hardware-smd6.md#6-j10-extra-io) |
| | 1 | **J11** JST XH 5-pin right-angle header, **S5B-XH-A** (v6.1; the first five v6 boards take the vertical **B5B-XH-A**) | I²C accessory header for the [Coin Return board](https://github.com/InaccurateLabs/Coin-Return/blob/main/docs/hardware-coin-board.md). Mates with XHP-5. Pin order differs between v6.1 and v6: see the [v6 reference](hardware-smd6.md), §7 |

Both are common parts. The pads take a JST XH header (2.5 mm pitch) or a plain 2.54 mm pin header (1×7 and 1×5), whichever you prefer; the pin order is the same.

## Optional: DC jack and line protection

| | Qty | Component | DigiKey | AliExpress | Notes |
|---|-----|-----------|---------|------------|-------|
| | 1 | **J1** DC barrel jack, 5.5 × 2.1 mm | [DigiKey](https://www.digikey.com/en/products/detail/mpd-memory-protection-devices/EJ508A/2439547) $1.25 | [AliExpress](https://www.aliexpress.us/item/3256802445218613.html) $2.70 / 10 | The AliExpress jack is verified to fit. **EJ508A** should, but its pins haven't been checked against the footprint |
| | 1 | **D12** line TVS diode | [DigiKey](https://www.digikey.com/en/products/detail/taiwan-semiconductor-corporation/P6KE82A/1050320) $0.58 | [AliExpress](https://www.aliexpress.us/item/3256809218310441.html) $1.96 / 20 | **P6KE82A**, any maker. Get the **A** version: the plain P6KE82 breaks down too close to ringing voltage. |

### Power: either input, and 2A

USB-C and the DC jack are diode-ORed onto one 5 V rail, so use whichever is convenient:

- **USB-C** into the DevKit's own port, from a **2A** charger.
- **DC jack**: a **2A**, 5.5 × 2.1 mm, centre-positive, **regulated 5–6 V** supply. It loses about 0.4 V through the OR diode, so **5.5–6 V** is better than a bare 5 V one.

> ⚠️ **Never use a 9 V or 12 V adapter on the DC jack of a v4 or v5 board.** The 5.5 × 2.1 mm jack is the same size as those very common adapters, but there is no regulator between it and the board: the voltage goes straight to the phone-line chips and the 3.3 V regulators (rated about 6 V), and it will destroy them. Check the label: **5–6 V DC, centre-positive, regulated**. An unregulated "6 V" adapter can read 8 V or more with no load, so avoid those too. If you're not sure, power the board from USB-C instead.
>
> **v6** cuts the power off instead: a 9 V or 12 V adapter (up to about 20 V) leaves the board off rather than damaged. It still needs a regulated 5-6 V supply to run.

2A covers the worst case: two phones ringing at once while the Wi-Fi transmits. One idle line needs far less, but an undersized supply browns out mid-ring, which looks exactly like a random reboot.

Fit the DC jack if the board lives somewhere permanent; skip it if it will always run from a USB charger.

If using the 30-pin esp32-c6 cheaper variant, you will want the DC jack because the usb-C connection is inset from the edge of the board.

### Is the line TVS worth fitting?

**Recommended.** Normal operation never reaches it (it clamps at 113 V, above anything the board produces). It protects the SLICs in two realistic accidents:

- **Someone plugs the board into a real phone line.** The RJ12 jacks look exactly like wall jacks, and a live telco line has ring voltage of its own.
- **Surges from outside wiring**: lightning-induced transients and static arriving down a long phone cord.

If every phone sits in the same room on a short cord and the jacks can never reach house wiring, you can leave it off. Otherwise, $0.58 protecting an $8.50 SLIC is cheap insurance.

## Optional: hacker headers

None of these are needed for any feature. Generic 2.54 mm pin headers.

| Ref | What it is | What it's for |
|-----|-----------|---------------|
| **J7** | 1×3 audio monitor output | Mirrors the earpiece audio: scope it, feed a powered speaker, or listen in without picking up. Needs **C10** and **C11** fitted (below) |
| **J3**, **J4** | 1×2 each, signal and GND | **v4:** GPIO16 (J3) and GPIO17 (J4), spare pins for a button, an LED, a relay or a serial port. **v5 and v6:** J3 is module pad 20 and J4 pad 19, so what they carry depends on the module. On the genuine 32-pin DevKitC-1 they are GPIO13 (USB D+) and GPIO12 (USB D−), the module's live USB lines: leave them unconnected unless you mean to wire USB there. On a 30-pin clone with JP2/JP3 set for the clone they are GPIO3 (microSD card-detect) and GPIO2 (the codec's MCLK clock): in use, don't connect anything |

**C10/C11, for J7 only:** fit two **1 µF** non-polarized film or ceramic capacitors in the 5 mm disc footprints. That passes the whole phone band. To drive headphones directly, use 47 µF electrolytics instead, **+ toward the codec** (U2) and − toward J7. Left empty, J7 carries no signal.

## Bluetooth board (v5 and v6 expansion header, optional)

The v5 and v6 boards' 8-pin **expansion header** (**J2**; pinout in the [v5 board reference](hardware-smd5.md#9-expansion-header-j2-currently-used-for-the-bluetooth-board)) takes a small Bluetooth board. Two modules work; the **BT401 is the one to build**. The main board adds one 3.3 V regulator (**U5**) and a handful of 1 µF capacitors and resistors that are already on the board.

- **Preferred: DFRobot DFR0781 (BT401 module)**, about $3.50 on [DigiKey](https://www.digikey.com/en/products/result?keywords=DFR0781) (DigiKey part `1738-DFR0781-ND`) or from [AliExpress](https://www.aliexpress.us/item/3256807742050408.html). **Working:** pairing, music, incoming calls ringing the bell, dialing out and call audio, with little delay. It has call control over a simple text command set and needs no setup step. Choose it in Settings → Hardware → Board hardware. It sits on a small through-hole adapter board that plugs into J2: the module, an 8-pin header, a 1 µF ceramic capacitor, an optional status LED with a 1 kΩ resistor, and an optional 6-pin header (USB, reset and the right audio channel). The [BT401 page](bt401.md) has the parts and the build steps. On AliExpress, choose the **"DAC output"** version: this board takes the module's analog audio output, so another version won't work.
- **Alternative: Microchip BM64**, about $14, also working. Module `BM64SPKS1MC2-0003AA`, about $14 on [DigiKey](https://www.digikey.com/en/products/detail/microchip-technology/BM64SPKS1MC2-0003AA/13252265), on a carrier board (KiCad project `Bluetooth/BM64/BM64_Board_v1`) with an 8-pin female header, a male one on the main board. It costs more and needs a **one-time setup**: the BM64's audio settings are written to the module by the firmware the first time it runs. That needs two thin wires from the carrier's 2-pin programming pads to the main board's J5 header (the firmware looks for them on GPIO19/20, and tries them swapped once if the setup fails), and the board configured as one line with no microSD. After that the wires come off. **On a v6 board** the wires go to J10 (P4 and P5) instead, and line 2 and the microSD card can stay in use: see [BM64 one-time setup on v6](hardware-smd6.md#bm64-one-time-setup-on-v6-the-two-programming-leads-go-to-j10).

---

## Microcontroller module: 32-pin or 30-pin clone

v5, v5.1 and v6 also take a cheap 30-pin clone. They aren't equivalent:

> ⚠️ **v5 boards with the 30-pin clone module: read before soldering.** On a v5 board the clone's **bottom-right 5V pin** is wired to **GND** (the footprint is wrong for the clone's pinout). If you fit a clone, **take that pin out**: cut it off the module, or leave it unsoldered, so it doesn't connect to the board at all. The **bottom-left 5V pin** is then the module's only 5 V connection, and it is enough. Left in, the pin shorts the 5 V rail to ground. With the power off, check with a meter that the 5 V pin has no continuity to ground. The genuine 32-pin DevKitC-1 is not affected. **v5.1** (and v6) have the footprint fixed, so nothing needs removing there.


| | **32-pin (recommended)** | **30-pin clone (v5 and later)** |
|----|----|----|
| Part | Genuine ESP32-C6-DevKitC-1 | AliExpress clone, about $4 |
| Fitting | Drops straight in | Move two solder jumpers on back of board, **JP2** and **JP3** |
| USB flashing and console | Works | Works once the jumpers are set |
| Status | Known good | Works; on a v5 board remove one pin first (see the warning above); v5.1 and v6 need nothing |

<table>
  <tr>
    <td width="50%"><img src="pics/v6_esp32_solder_jumpers.png" alt="The Analog Redial v5 board: solder jumpers for the 30-pin clone module"></td>
    <td width="50%"><img src="../docs/assets/photo-placeholder.svg" alt=" (photo coming soon)"></td>
  </tr>
  <tr>
    <td align="center">JP2 and JP3, the solder jumpers to move for the 30-pin clone (v6 shown; v5 is the same)</td>
    <td align="center">After the rework (photo coming soon)</td>
  </tr>
</table>

Use the genuine module unless you're happy to debug. Details in the [v6 board reference](hardware-smd6.md#8-mcu-module-variants) and the [v5 board reference](hardware-smd5.md#10-mcu-module-variants).

## Flash size: 16 MB or 8 MB

**Get 16 MB if you're buying one.** If you already have an 8 MB module it works too, with the same features: phone calls, VoIP, Bluetooth, the web pages, spoken weather and clock, and French or Italian. What it gives up is **room for recordings**:

| Without a microSD card | 16 MB | 8 MB |
|---|---|---|
| Storage for recordings and downloads | about 6.9 MB | about 2.1 MB |
| Recording time | about 14 minutes | about 4 minutes |
| Recording time with the voice pack installed (weather, clock, French or Italian messages) | about 11 minutes | about 2 minutes |
| French and Italian voices | full quality | stored at half the size, with slightly more hiss |

When storage fills up, the board deletes its oldest recordings to make room. Greetings, uploaded sounds and the voice pack are never deleted for it.

**With an 8 MB module, fit a microSD card if you can.** It removes the limit: recordings go to the card, and French and Italian use the full-quality voices. Any FAT-formatted card will do, and a small one is plenty: 1 GB holds more than 30 hours. Without a card, an 8 MB board suits a phone that's mostly for calls; it's a poor fit for a busy answering machine or for long recordings, because old ones disappear after a few minutes' worth.

| Your board | Can it have a card? |
|---|---|
| v6, v7 | Yes, with one or two phone lines |
| v4, v5 | Only with **one** phone line: the card and the second line share pins. For two lines on these boards, 16 MB matters more |

An 8 MB module also leaves less room for the firmware itself. Today's fits with every feature; if a later one doesn't, an 8 MB board may go without a feature that a 16 MB board gets.

Nothing to choose by hand: the flashing script reads the flash size off the chip and builds the right image ([step 3](flashing.md)).

---

**Next: [Assembly](building.md)**
