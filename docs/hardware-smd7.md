[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md)

# Board reference: v7

> **v7 is beta hardware. [v6](hardware-smd6.md) is the current board and the one we recommend.** You're welcome to build a v7 yourself if you want wired Ethernet and don't mind being an early tester. The first board is built and runs its own firmware (`smd7`), with one phone line, the microSD card and wired Ethernet working ([KiCad project](https://github.com/InaccurateLabs/Analog-Redial/tree/main/hardware/kicad/Analog%20Redial%20v7)).

v7 is the v6.1 board with **wired Ethernet** as an option, a few pins moved to make room for it, and some changes that make it easier to build and to use with more phones. It has the same outline (115 × 54 mm), the same mounting holes and the same main parts: two phone lines, the microSD card, the I/O expander U6, the J11 I²C accessory header and the DC-jack protection.

It's a new version number, not v6.2, because pins move: **v7 needs its own firmware build, and v6 firmware must not run on it** ([§13](#13-firmware)).

Build instructions: [Build a v7 board](build-v7.md). The silkscreen says "Line 0" and "Line 1", and so does this page; the web pages call them Line 1 and Line 2.

## What has been tested

On the first board, built with one line:

| Works | Not checked yet |
|-------|-----------------|
| Line 0: hook, dial tone, ringing, audio, and its power-down through U6 | Line 1 (U3, J8) |
| microSD card, with card-detect on GPIO7, while Ethernet is running | Pulling the network cable: falling back to Wi-Fi |
| Ethernet: 100 Mbit/s, an address from the router, the web page, a firmware update over the cable | The BT401 Bluetooth board on J2 |
| Wi-Fi alongside Ethernet, and Ethernet with no Wi-Fi set up | J10's outputs and GPIO3; accessories on J11 |
| | Bell capacitors with a 3-wire phone; a 30-pin clone module |

## What's new against v6.1

| Change | Why |
|--------|-----|
| **J5, an Ethernet header** for a W5500 module on an adapter board (§3) | A wired connection for boards where Wi-Fi is weak or busy. A call's audio and the web page share the radio, and a weak link is what most often breaks up a VoIP call |
| **GPIO15 becomes the Ethernet chip-select**, pulled up by R17 (§4) | Ethernet needs one more pin, and GPIO15 is the only free one once the BM64 is dropped |
| **No BM64 Bluetooth carrier**: J2 pin 4 isn't connected (§4) | The BT401 board is the Bluetooth option from v7 on; it never used pin 4, so it plugs into J2 as before |
| **microSD card-detect moves to GPIO7** (§6) | Frees GPIO3 for J10 |
| **Line 0's power-down (PD) moves to U6 P4** (§6) | Frees GPIO7 for card-detect. PD changes rarely, so the expander is fast enough for it |
| **J10 is reworked**: GPIO3 plus three expander pins (§7) | Gives accessories one real ESP32 pin, which can read a voltage or wake the board, instead of four outputs only |
| **Bell-capacitor positions C29 and C30**, one per line (§5) | For 3-wire phones (common in Europe), whose ringer needs a capacitor between its bell wire and Ring |
| **Each RJ12 also has a Tip/Ring pin header** (§5) | Wire a phone, a payphone or a test lead straight to the board, without a plug |
| **Hybrid footprints** on C16, C17, D12 and J1 (§11) | Each takes either a through-hole part or an SMD one, so the board can be hand-soldered or fab-assembled from whichever part is in stock |
| **No audio monitor header**: J7 and R6, R7, C10, C11 are gone (§12) | Unused. The firmware's live call audio stream does the same job over the network |
| R20/R21 (U7's trip point) are 47 kΩ/12 kΩ instead of 39 kΩ/10 kΩ | The same 5.9 V trip, from cheaper Basic parts at JLCPCB |

J11 is the right-angle connector with v6.1's pin order (§8).

## Schematic and layout

The full schematic is a one-page PDF: **[v7 schematic (PDF)](https://github.com/InaccurateLabs/Analog-Redial/blob/main/hardware/kicad/Analog%20Redial%20v7/Analog_Redial_v7_schematic.pdf)**. It's also below as an image; open the KiCad project (above) for the bottom layer, the 3D view, or to edit.

**Schematic:**

![v7 schematic](pics/smd7_schematic.png)

**The board in 3D, from above** (from KiCad; J5 is the 2×4 position at the bottom right):

![v7 PCB, 3D view from above](pics/V7_board_top.png)

**A built board** (one line), without and with the Ethernet adapter:

![A finished one-line v7 board](pics/build-v7/16-finished.jpg)

![The same board with the Ethernet adapter on J5](pics/build-v7/17-ethernet.jpg)

## 1. Board overview

| Item | Detail |
|------|--------|
| MCU carrier | **ESP32-C6-DevKitC-1** (32-pin), or a 30-pin clone with JP2/JP3 set (§9). 16 MB of flash recommended, 8 MB fine |
| Codec | **ES8388** (U2), I²C 0x10 |
| SLIC | 1–2× **Silvertel AG1171**: line 0 (U4, J9) on ESP32 GPIOs, with its PD on U6; line 1 (U3, J8) all on U6 |
| I/O expander | **U6 TCA9534APWR**, TSSOP-16, I²C **0x38** (A0-A2 to GND) |
| Ethernet | Optional: a W5500 module on an adapter board on **J5** |
| Storage | Internal flash always; **microSD** (Card1) with any number of lines, with or without Ethernet |
| Power input | USB-C (the DevKit's port) or the DC jack, diode-ORed onto +5 V (D1, SS34) |
| Headers | **J5** Ethernet, J2 expansion (Bluetooth board), J10 extra I/O, J11 I²C accessory, J3/J4, Tip/Ring pins at each jack |
| Size | 115 × 54 mm, 2 copper layers, four 3.2 mm mounting holes |

## 2. Pin map

**What moved from v6:**

| Where | v6 / v6.1 | v7 |
|-------|-----------|----|
| ESP32 GPIO7 (module pad 6) | line 0's PD | **microSD card-detect** |
| ESP32 GPIO3 (pad 13, or pad 20 on a clone, through JP2) | microSD card-detect | **J10 pin 2 (IO1)** |
| ESP32 GPIO15 (pad 29) | BM64 MFB, 100 kΩ pull-down | **Ethernet chip-select, 100 kΩ pull-up (R17)** |
| U6 P4 | J10 pin 2 | **line 0's PD**, through D3 |
| U6 P5, P6, P7 | J10 pins 3-5 | J10 pins 3-5 (unchanged) |
| J2 pin 4 | BM64 MFB | not connected |
| J5 | (none) | **Ethernet header** |

**Every GPIO on v7:**

| GPIO | Used for |
|------|----------|
| 0 | I²S data from the codec |
| 1 | I²S LRCK |
| 2 | I²S MCLK (through JP3) |
| 3 | J10 pin 2, IO1 (through JP2) |
| 4 | Line 0 F/R |
| 5 | Line 0 RM |
| 6 | Line 0 SHK |
| 7 | microSD card-detect |
| 8 | the module's own RGB LED |
| 9 | the module's BOOT button |
| 10 | I²S data to the codec |
| 11 | I²S BCLK |
| 12, 13 | USB (the module's native USB port) |
| 15 | Ethernet chip-select |
| 16, 17 | UART TX, RX on J2 (Bluetooth board) |
| 18 | MISO: microSD and Ethernet |
| 19 | SCLK: microSD and Ethernet |
| 20 | MOSI: microSD and Ethernet |
| 21 | microSD chip-select |
| 22 | I²C SDA |
| 23 | I²C SCL |

## 3. J5: wired Ethernet (optional)

The ESP32-C6 has no Ethernet of its own, so Ethernet comes from a **W5500** chip on a small, cheap module with the RJ45 socket on it. The module sits on a small [adapter board](https://github.com/InaccurateLabs/Analog-Redial/tree/main/Ethernet/W5500_adapter_board_v1) that plugs down onto J5 with the RJ45 facing off the board's right-hand end. The adapter makes its own 3.3 V from J5's 5 V, so the W5500's ~130 mA never loads the board's regulators.

2×4, 2.54 mm (a socket on the board, pins on the adapter):

| Pin | Signal | | Pin | Signal |
|-----|--------|---|-----|--------|
| 1 | GND | | 2 | GND |
| 3 | SCLK (GPIO19) | | 4 | ETH_CS (GPIO15) |
| 5 | MOSI (GPIO20) | | 6 | MISO (GPIO18) |
| 7 | +5 V | | 8 | +5 V |

**It shares the microSD card's bus.** SCLK, MOSI and MISO are the card's own lines; only the chip-select is new. The card keeps its own chip-select (GPIO21), and the firmware selects one device at a time. That's why Ethernet costs only one pin.

**Without the adapter, J5 is just an unused header.** Nothing changes for a board without Ethernet: GPIO15 is pulled high, so nothing on the bus responds to it.

**Pin 1 is at the bottom right**, with the board's phone jacks toward you; the 5 V pair is at the top. Plugged in turned round or shifted by a row, the adapter would short the 5 V supply or put 5 V on GPIO pins, so match "5V" to "5V".

**Clearance:** the adapter's edge lines up with the main board's, and it sits over the right-hand side of the ESP32 module, the module's right-hand button and the inner end of J11. A case needs an opening for the RJ45 and height for the module.

There's no interrupt or reset line on J5: the firmware asks the W5500 for new data every 10 ms, and the adapter resets the chip at power-up.

Building the adapter: [Build a v7 board, section 7](build-v7.md#7-the-ethernet-adapter-optional).

## 4. GPIO15 and J2 (Bluetooth)

On v5 and v6, GPIO15 is the BM64 Bluetooth module's MFB (its power button), with a pull-down so the module isn't switched on by accident. On v7 it's the Ethernet chip-select, and **R17 pulls it up instead**: the W5500 must stay deselected whenever the firmware isn't talking to it, including while the board boots. Pulled down, it would answer on the shared bus and corrupt the microSD card's reads.

> **Before ordering:** R17 should be **10 kΩ**, the pull-up value tested at boot on a v6. The schematic still shows **100 kΩ**, with a note to change it before the next order. 100 kΩ should still hold the line high, but it isn't the tested value.

**Bluetooth on v7 is the [BT401 board](bt401.md)**, on J2 as on v5 and v6. The BM64 carrier isn't supported on v7: J2 pin 4, where the BM64 took MFB, isn't connected, so a BM64 plugged into a v7 can't be switched on or off. (The v5 and v6 firmware keep their BM64 support.)

J2, an 8-pin 2.54 mm header:

| J2 pin | Signal | Notes |
|--------|--------|-------|
| 1 | 3.3 V from U5 | its own regulator (XC6206, up to about 200 mA), separate from the module's 3.3 V |
| 2 | GPIO17 (RX) | serial into the board |
| 3 | GPIO16 (TX) | serial out of the board |
| 4 | not connected | the silkscreen still says "15" |
| 5 | line 0 microphone out | through C22, 1 µF |
| 6 | audio ground reference | through C24, 1 µF |
| 7 | line 0 earpiece in | through C23, 1 µF, and R16, 1 kΩ |
| 8 | GND | |

**Orientation matters:** pin 1 is 3.3 V and pin 8 is GND, so a board plugged in the wrong way round shorts the regulator.

## 5. Phone lines

Each AG1171 SLIC (U4 for line 0, U3 for line 1) runs from +5 V, with 470 µF (C16, C17) and 100 nF beside it. The codec's left channel is line 0 and its right channel is line 1.

| SLIC signal | Line 0 (U4) | Line 1 (U3) | Notes |
|-------------|-------------|-------------|-------|
| F/R (ring cadence) | GPIO4 | U6 P0 | |
| RM (ring mode) | GPIO5 | U6 P1 | |
| SHK (off-hook) | GPIO6 | U6 P2 | through 10 kΩ, with 100 kΩ to GND: about 3 V off-hook |
| PD (power-down) | U6 P4, through D3 | U6 P3, through D2 | low powers the SLIC down; released, it runs. Never pull PD high |

Each RJ12: pins 3 (Ring) and 4 (Tip) are the line, and pin 2 is the bell wire. Diodes D4-D11 steer surges on either line into one TVS, D12 (P6KE82A).

**Bell-capacitor positions C29 and C30.** Many European phones, and some older ones elsewhere, are wired with three wires: Tip, Ring and a separate **bell wire** for the ringer. The exchange end was expected to put a capacitor between the bell wire and Ring; without it, such a phone dials and talks but never rings. Each line has a position for it:

| Position | Line | Between |
|----------|------|---------|
| **C30** | line 0 (J9) | RJ12 pin 2 (bell) and Ring |
| **C29** | line 1 (J8) | RJ12 pin 2 (bell) and Ring |

They're 2-pin header footprints, not fitted and not in the BOM: fit a **1-2 µF, 250 V or higher, non-polarised** capacitor (film, not electrolytic) only for a 3-wire phone. A normal 2-wire phone (most North American phones) doesn't use pin 2 and needs nothing here.

**Tip/Ring pin headers.** Each RJ12 footprint (J8, J9) also brings Tip and Ring out to a 2-pin header next to the jack, labelled on the back of the board, for wiring a phone, a payphone or a test lead without a plug.

> **Never connect the RJ12 jacks or these headers to a wall jack or a telephone-company line.** They supply about 48 V DC off-hook and about 60 V AC while ringing, for phones only.

## 6. U6, card-detect and line 0's power-down

Two pins swap jobs so GPIO3 can go to J10:

- **microSD card-detect** moves from GPIO3 to **GPIO7** (module pad 6). There's no pull-up on the board: the firmware turns on the ESP32's internal one. Pad 6 is GPIO7 on both the genuine module and the 30-pin clone, so card-detect needs no jumper any more.
- **Line 0's PD** (U4's power-down) moves from GPIO7 to **U6 P4**, through D3. It's now driven the same way as line 1's PD (U6 P3, through D2): the expander pin as an input lets the SLIC run; driven low, it powers the SLIC down. PD only changes when a line is turned off or on, so the expander's speed doesn't matter for it.

The expander, U6 (TCA9534A, I²C 0x38):

| U6 pin | Port | v7 net | Notes |
|--------|------|--------|-------|
| 4 | P0 | Line 1 F/R | R18 10 kΩ to GND |
| 5 | P1 | Line 1 RM | R19 10 kΩ to GND |
| 6 | P2 | Line 1 SHK | as on v6 |
| 7 | P3 | Line 1 PD | through D2 |
| 9 | P4 | **Line 0 PD** | through D3 |
| 10-12 | P5-P7 | J10 pins 3-5 | outputs |
| 13 | ~INT | | not connected (the firmware polls) |

Power-up is safe on its own, as on v6: every pin starts as an input, so both lines' PD float (both SLICs run) and F/R and RM are held low (no ringing) until the firmware takes over.

**How the firmware drives U6:** a task reads line 1's SHK every 4 ms (a dial pulse's shortest break is 15 ms), sends F/R and RM changes as soon as they're asked for, and checks the chip's configuration once a second, putting it back if the chip has lost power. **On v7 the expander matters even on a one-line board**, since line 0's power-down is on it.

**The I²C bus** (SDA GPIO22, SCL GPIO23, 4.7 kΩ pull-ups R3 and R4, 100 kHz):

| Address | Device | Where |
|---------|--------|-------|
| 0x10 | ES8388 codec | on the board |
| 0x38 | U6 | on the board |
| 0x39, 0x48 | [Coin Return board](https://github.com/InaccurateLabs/Coin-Return) (TCA9534A, ADS1115) | on J11's cable |

An accessory on J11 must avoid 0x10 and 0x38.

## 7. J10: extra I/O

JST XH, 7 pins, 2.5 mm pitch (B7B-XH-A), as on v6; the holes also take a 2.54 mm pin header.

| J10 pin | v6 | v7 |
|---------|----|----|
| 1 | +5 V | +5 V |
| 2 | U6 P4 | **IO1: ESP32 GPIO3**, through JP2 |
| 3 | U6 P5 | U6 P5 |
| 4 | U6 P6 | U6 P6 |
| 5 | U6 P7 | U6 P7 |
| 6 | +3.3 V | +3.3 V |
| 7 | GND | GND |

**IO1 is a real ESP32 pin**, where the other three are the expander's outputs. GPIO3 can:

- **read a voltage** (it's one of the ESP32-C6's analog inputs), for example a battery's voltage through a divider on the accessory, kept under 3.3 V;
- **take an interrupt or wake the board**: the pin has no pull-up on the board, so put one on the accessory if it needs one.

The firmware doesn't use GPIO3 yet. P5-P7 are the board's pin outputs (Settings → Dial Codes → Pin outputs, and the J10 test card on the Diagnostics page). They are 3.3 V outputs, a few mA each, low from power-up, as on v6: switch a relay or a MOSFET with them, not a load directly.

**Accessories can use J10 and J11 together**: J11 for an I²C device, J10 for power, three outputs and IO1.

## 8. J11: I²C accessory header

JST XH, 5 pins, 2.5 mm pitch, right-angle (S5B-XH-A; mates with XHP-5). The holes also take a plain 2.54 mm 1×5 pin header. The pin order is v6.1's:

| J11 pin | Signal |
|---|---|
| 1 | +5 V |
| 2 | +3.3 V |
| 3 | SDA |
| 4 | SCL |
| 5 | GND |

Coin Return **v2** is numbered the same way, so it takes a straight cable (pin 1 to pin 1). Coin Return **v1** is numbered the other way round and needs a reversed one. **Before you plug in, check that +5 V meets +5 V and GND meets GND.** Use 24 AWG or thicker for those two: the Coin Return board draws peaks of about 1 A while charging. Keep the cable under about 1 m.

## 9. MCU module variants

The footprint takes the genuine 32-pin ESP32-C6-DevKitC-1 or a 30-pin clone. Both run the same firmware, and 16 MB of flash is recommended for either. Nothing is removed from a clone, but it needs the two solder jumpers on the back moved:

| Jumper | Net | Genuine DevKitC-1 (default, pads 1–2) | 30-pin clone (cut 1–2, bridge 2–3) |
|--------|-----|---------------------------------------|------------------------------------|
| **JP3** | I²S MCLK | pad 12 | pad 19 |
| **JP2** | GPIO3 to J10 pin 2 | pad 13 | pad 20 |

Bridge one side only. On v6, JP2 carried the microSD card-detect; on v7 that's GPIO7, which is on the same pad on both modules.

**J3** and **J4** (2-pin headers, signal and GND) are on pads 20 and 19: the genuine module's USB data lines, so connect nothing to them. On a clone they're GPIO3 (also on J10) and the codec's MCLK.

## 10. Power

Two 5 V sources feed one **+5 V** rail: USB-C, through the DevKit's own port, or a regulated **5-6 V, 2 A** supply in the DC jack (J1), through D1 (SS34, 3 A). Either works alone, and D1 stops USB power flowing back into the jack.

- **+5 V** feeds the SLICs, U5, J5, J10 and J11.
- **3.3 V** for the codec, U6, the microSD card, J10 and J11 comes from the DevKit module's own regulator.
- **U5** (XC6206, 3.3 V) feeds only J2 pin 1, for the Bluetooth board.
- **The Ethernet adapter** makes its own 3.3 V from J5's +5 V, about 150 mA.
- **Wrong adapter:** U7 (WS3222D) disconnects +5 V when the jack's input rises above about 6 V (R20/R21 set the threshold), and D13 (SMAJ22A) clamps fast spikes. Never use an adapter over 20 V. It protects; it doesn't regulate, so a 9 V or 12 V adapter won't run the board.
- **Battery:** there's no charging on the board. Use a USB-C power bank, or a 5 V battery pack into the DC jack.

## 11. Hybrid footprints

Four positions take either kind of part, so a board can be hand-soldered with through-hole parts or assembled by the fab with SMD ones, whichever is in stock:

| Ref | Through-hole | SMD |
|-----|--------------|-----|
| C16, C17 (470 µF, 16 V) | 8 mm radial, 3.5 mm pitch | 8 × 10.5 mm can |
| D12 (line TVS) | P6KE82A, DO-41 | SMBJP6KE82A, SMB |
| J1 (DC jack) | the slotted through-hole jack | DC-050-20 |

Fit one of the two on each, not both. If the fab fitted the SMD ones, there's nothing to add by hand at these four positions.

## 12. What's gone

- **J7, the audio monitor header**, with R6, R7, C10 and C11. The codec's second outputs (LOUT2/ROUT2) aren't connected. To listen in on a call, use the live call audio stream (Settings → Diagnostics → Live call audio), which sends it over the network.
- **The BM64's connection** (J2 pin 4) and its pull-down (§4).

## 13. Firmware

v7 has its own firmware build, **`smd7`**. Build it with `idf.py -B build.smd7 -D SDKCONFIG="build.smd7/sdkconfig" -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.smd7.defaults" set-target esp32c6`, then `idf.py -B build.smd7 build`, or use `flash_board.py --board smd7` for a board's first flash. **Don't run v6 firmware on a v7.** The v6 build drives GPIO7 as line 0's PD, which on v7 is the card-detect switch, and it never sets U6 P4, so line 0 isn't powered up and down properly.

The v7 build differs from v6's in these ways:

- Line 0's PD is U6 P4, driven like line 1's (an input while the SLIC runs, low to power it down). The expander starts at boot even on a one-line board, since line 0 needs it.
- Card-detect is GPIO7, with the ESP32's internal pull-up.
- J10's pin outputs are P5-P7 (three, not four). GPIO3 on J10 isn't used yet.
- No BM64 option: GPIO15 is the Ethernet chip-select. The BT401 works as on v6.
- **Ethernet:** at boot the firmware looks for a W5500 on J5. With none, it logs one line and carries on. With one, it brings up a second network link with DHCP and the board's name. While the cable is plugged in, that link carries the board's traffic, and Wi-Fi (if set up) stays connected as a standby. A board on a cable needs no Wi-Fi at all: its setup network closes once Ethernet has an address, and the web UI is at the address the router gave it (or `<name>.local`). The console's `eth` command shows the module, cable, address and which link is in use. The chip is polled every 10 ms (J5 has no interrupt line).

## 14. Surface-mount parts

What the fab places, from the schematic:

| Ref | Part | Package | LCSC |
|-----|------|---------|------|
| U2 | ES8388 codec | QFN-28 | C365736 |
| U5 | XC6206P332MR, 3.3 V | SOT-23-3 | C5446 |
| U6 | TCA9534APWR | TSSOP-16 | C206010 |
| U7 | WS3222D | WDFN-8 | C239703 |
| Card1 | microSD socket, TF-01A | | C91145 |
| D1 | SS34 | SMA | C8678 |
| D2, D3 | 1N4148W | SOD-123 | C81598 |
| D4-D11 | SM4007PL | SOD-123 | C64898 |
| D13 | SMAJ22A | SMA | C41376403 |
| C1, C5, C6, C8, C9, C13, C14, C18-C21, C27 | 100 nF | 0402 | C1525 |
| C2-C4, C22-C26 | 1 µF | 0402 | C52923 |
| C7 | 10 µF | 0402 | C15525 |
| C12, C15 | 10 nF | 0402 | C15195 |
| C28 | 1 µF 50 V | 1206 | C1848 |
| R1, R2, R8-R11, R13, R15, R18, R19 | 10 kΩ | 0402 | C25744 |
| R3, R4 | 4.7 kΩ | 0402 | C25900 |
| R5 | 10 Ω | 0402 | C25077 |
| R12, R14 | 100 kΩ | 0402 | C25741 |
| R16 | 1 kΩ | 0402 | C11702 |
| R17 | 10 kΩ (100 kΩ on the schematic, §4) | 0402 | C25744 |
| R20 | 47 kΩ | 0402 | C25792 |
| R21 | 12 kΩ | 0402 | C25752 |
| C16, C17 (or by hand) | 470 µF 16 V | 8 × 10.5 mm SMD | C3341 |
| D12 (or by hand) | SMBJP6KE82A | SMB | C712332 |
| J1 (or by hand) | DC-050-20 | SMD | C22435680 |

The parts you solder yourself are in the [build guide](build-v7.md#3-components-needed).

---

## See also

| Doc | What's in it |
|-----|--------------|
| [`build-v7.md`](build-v7.md) | Building a v7 board and its Ethernet adapter, step by step |
| [`hardware-smd6.md`](hardware-smd6.md) | The v6 board, which v7 is based on |
| [`hardware-smd5.md`](hardware-smd5.md) | The v5 board: more on the codec and the SLIC circuit, which haven't changed |
| [`bt401.md`](bt401.md) | The Bluetooth board for J2 |
| [v7 schematic (PDF)](https://github.com/InaccurateLabs/Analog-Redial/blob/main/hardware/kicad/Analog%20Redial%20v7/Analog_Redial_v7_schematic.pdf) | The full schematic, one page |
| [v7 README](https://github.com/InaccurateLabs/Analog-Redial/tree/main/hardware/kicad/Analog%20Redial%20v7) | The design's status and files |
| [W5500 adapter board](https://github.com/InaccurateLabs/Analog-Redial/tree/main/Ethernet/W5500_adapter_board_v1) | The Ethernet adapter's KiCad project and parts |
