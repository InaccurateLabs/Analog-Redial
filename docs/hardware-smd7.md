[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md)

# Board reference: v7

> **v7 is being brought up: the first board is built and runs its own firmware build (`smd7`), with Ethernet working. It isn't fully tested, so don't order it yet.** The schematic and PCB are in the ([KiCad project](https://github.com/InaccurateLabs/Analog-Redial/tree/main/hardware/kicad/Analog%20Redial%20v7)). Until v7 is tested, build a [v6](hardware-smd6.md).

v7 is the v6.1 board with **wired Ethernet** added, a few pins moved to make room for it, and some changes that make it easier to build and to use with more phones. It has the same outline (115 × 54 mm), the same mounting holes and the same main parts as v6: two phone lines, the microSD card, the TCA9534A expander U6, the J11 I²C accessory header and the DC-jack protection. Everything not listed here works as on v6: see the [v6 reference](hardware-smd6.md), and the [v5 reference](hardware-smd5.md) for the codec, the SLIC wiring and the power tree.

It's a new version number, not v6.2, because pins move: **v7 needs its own firmware build, and v6 firmware must not run on it** ([§10](#10-firmware)).

## What's new against v6.1

| Change | Why |
|--------|-----|
| **J5, an Ethernet header** for a W5500 module on a carrier board (§2) | A wired connection for boards where Wi-Fi is weak or busy. A call's audio and the web page share the radio, and a weak link is what most often breaks up a VoIP call |
| **GPIO15 becomes the Ethernet chip-select**, pulled up by R17 (§3) | Ethernet needs one more pin, and GPIO15 is the only free one once the BM64 is dropped |
| **No BM64 Bluetooth carrier**: J2 pin 4 isn't connected (§3) | The BT401 board is the Bluetooth option from v7 on; it never used pin 4, so it plugs into J2 as before |
| **microSD card-detect moves to GPIO7** (§4) | Frees GPIO3 for J10 |
| **Line 0's power-down (PD) moves to U6 P4** (§4) | Frees GPIO7 for card-detect. PD changes rarely, so the expander is fast enough for it |
| **J10 is reworked**: GPIO3 plus three expander pins (§5) | Gives accessories one real ESP32 pin, which can read a voltage or wake the board, instead of four outputs only |
| **Bell-capacitor positions C29 and C30**, one per line (§6) | For 3-wire phones (common in Europe), whose ringer needs a capacitor between its bell wire and Ring |
| **Each RJ12 also has a Tip/Ring pin header** (§6) | Wire a phone, a payphone or a test lead straight to the board, without a plug |
| **Hybrid footprints** on C16, C17, D12 and J1 (§7) | Each takes either a through-hole part or an SMD one, so the board can be hand-soldered or fab-assembled from whichever part is in stock |
| **No audio monitor header**: J7 and R6, R7, C10, C11 are gone (§8) | Unused. The firmware's live call audio stream does the same job over the network |
| R20/R21 (U7's trip point) are 47 kΩ/12 kΩ instead of 39 kΩ/10 kΩ | The same 5.9 V trip, from cheaper Basic parts at JLCPCB |

J11 is the right-angle connector with v6.1's pin order ([v6 §7](hardware-smd6.md#7-j11-ic-accessory-header)).

## Schematic and layout

The full schematic is a one-page PDF: **[v7 schematic (PDF)](https://github.com/InaccurateLabs/Analog-Redial/blob/main/hardware/kicad/Analog%20Redial%20v7/Analog_Redial_v7_schematic.pdf)**. It's also below as an image; open the KiCad project (above) for the bottom layer, the 3D view, or to edit.

**Schematic:**

![v7 schematic](pics/smd7_schematic.png)

**The board in 3D, from above** (from KiCad; J5 is the 2×4 header at the bottom right):

![v7 PCB, 3D view from above](pics/V7_board_top.png)

## 1. Pin changes at a glance

| Where | v6 / v6.1 | v7 |
|-------|-----------|----|
| ESP32 GPIO7 (module pad 6) | line 0's PD | **microSD card-detect** |
| ESP32 GPIO3 (pad 13, or pad 20 on a clone, through JP2) | microSD card-detect | **J10 pin 2 (IO1)** |
| ESP32 GPIO15 (pad 29) | BM64 MFB, 100 kΩ pull-down | **Ethernet chip-select, 100 kΩ pull-up (R17)** |
| U6 P4 | J10 pin 2 | **line 0's PD**, through D3 |
| U6 P5, P6, P7 | J10 pins 3-5 | J10 pins 3-5 (unchanged) |
| J2 pin 4 | BM64 MFB | not connected |
| J5 | (none) | **Ethernet header** |

Everything else (the I²S codec pins, I²C, line 0's F/R, RM and SHK, the microSD bus, J2's UART and audio, line 1 on U6 P0-P3) is wired as on v6.

## 2. J5: wired Ethernet

The ESP32-C6 has no Ethernet of its own, so Ethernet comes from a **W5500** chip on a small, cheap module with the RJ45 socket on it. The module sits on a **carrier board** that plugs into J5 and sticks out past the board's right-hand end. The carrier makes its own 3.3 V from J5's 5 V, so the W5500's ~130 mA never loads the board's regulators.

2×4 header, 2.54 mm:

| Pin | Signal | | Pin | Signal |
|-----|--------|---|-----|--------|
| 1 | GND | | 2 | GND |
| 3 | SCLK (GPIO19) | | 4 | ETH_CS (GPIO15) |
| 5 | MOSI (GPIO20) | | 6 | MISO (GPIO18) |
| 7 | +5 V | | 8 | +5 V |

**It shares the microSD card's bus.** SCLK, MOSI and MISO are the card's own lines; only the chip-select is new. The card keeps its own chip-select (GPIO21), and the firmware selects one device at a time. That's why Ethernet costs only one pin.

**Without the carrier, J5 is just an unused header.** Nothing changes for a board without Ethernet: GPIO15 is pulled high, so nothing on the bus responds to it.

## 3. GPIO15 and Bluetooth

On v5 and v6, GPIO15 is the BM64 Bluetooth module's MFB (its power button), with a pull-down so the module isn't switched on by accident. On v7 it's the Ethernet chip-select, and **R17 pulls it up instead**: the W5500 must stay deselected whenever the firmware isn't talking to it, including while the board boots. Pulled down, it would answer on the shared bus and corrupt the microSD card's reads.

> **Before ordering:** R17 should be **10 kΩ**, the pull-up value tested at boot on a v6. The schematic still shows **100 kΩ**, with a note to change it before the next order. 100 kΩ should still hold the line high, but it isn't the tested value.

**Bluetooth on v7 is the [BT401 board](bt401.md)**, on J2 as on v5 and v6. The BM64 carrier isn't supported on v7: J2 pin 4, where the BM64 took MFB, isn't connected, so a BM64 plugged into a v7 can't be switched on or off. (The v5 and v6 firmware keep their BM64 support.)

J2 is otherwise unchanged: pin 1 is the 3.3 V from U5 for the Bluetooth board, pins 2 and 3 the UART, pins 5-7 the audio, pin 8 GND ([v5 §9](hardware-smd5.md#9-expansion-header-j2-currently-used-for-the-bluetooth-board)).

## 4. microSD card-detect and line 0's power-down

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

## 5. J10: extra I/O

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

P5-P7 are 3.3 V outputs, a few mA each, low from power-up, as on v6: switch a relay or a MOSFET with them, not a load directly.

**Accessories can use J10 and J11 together**: J11 for an I²C device, J10 for power, three outputs and IO1.

## 6. Phone wiring: bell capacitors and pin headers

**Bell-capacitor positions C29 and C30.** Many European phones, and some older ones elsewhere, are wired with three wires: Tip, Ring and a separate **bell wire** for the ringer. The exchange end was expected to put a capacitor between the bell wire and Ring; without it, such a phone dials and talks but never rings. Each line has a position for it:

| Position | Line | Between |
|----------|------|---------|
| **C30** | line 0 (J9) | RJ12 pin 2 (bell) and Ring |
| **C29** | line 1 (J8) | RJ12 pin 2 (bell) and Ring |

They're 2-pin header footprints, not fitted and not in the BOM: fit a **1-2 µF, 250 V or higher, non-polarised** capacitor (film, not electrolytic) only for a 3-wire phone. A normal 2-wire phone (most North American phones) doesn't use pin 2 and needs nothing here.

**Tip/Ring pin headers.** Each RJ12 footprint (J8, J9) also brings Tip and Ring out to a 2-pin header next to the jack, for wiring a phone, a payphone or a test lead without a plug.

> **Never connect the RJ12 jacks or these headers to a wall jack or a telephone-company line.** They supply about 48 V DC off-hook and about 60 V AC while ringing, for phones only.

## 7. Hybrid footprints

Four positions take either kind of part, so a board can be hand-soldered with through-hole parts or assembled by the fab with SMD ones, whichever is in stock:

| Ref | Through-hole | SMD |
|-----|--------------|-----|
| C16, C17 (470 µF, 16 V) | 8 mm radial, 3.5 mm pitch | 8 × 10.5 mm can |
| D12 (P6KE82, line TVS) | DO-41 | SMB |
| J1 (DC jack) | the slotted through-hole jack | DC-050-20 |

Fit one of the two on each, not both.

## 8. What's gone

- **J7, the audio monitor header**, with R6, R7, C10 and C11. The codec's second outputs (LOUT2/ROUT2) aren't connected. To listen in on a call, use the live call audio stream (Settings → Diagnostics → Live call audio), which sends it over the network.

## 9. Power

As on v6: USB-C (the DevKit's port) or a regulated **5-6 V** into the DC jack, diode-ORed onto +5 V by D1 (SS34), with U7 (WS3222D) disconnecting +5 V above about 6 V and D13 (SMAJ22A) clamping spikes ([v6 §5](hardware-smd6.md#5-slics-codec-power-j2)). There's no battery charging on the board: to run it from a battery, use a USB-C power bank or a 5 V battery pack into the DC jack.

## 10. Firmware

v7 has its own firmware build, **`smd7`** (16 MB modules only). Build it with `idf.py -B build.smd7 -D SDKCONFIG="build.smd7/sdkconfig" -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.smd7.defaults" set-target esp32c6`, then `idf.py -B build.smd7 build`, or use `flash_board.py --board smd7` for a board's first flash. **Don't run v6 firmware on a v7.** The v6 build drives GPIO7 as line 0's PD, which on v7 is the card-detect switch, and it never sets U6 P4, so line 0 isn't powered up and down properly.

The v7 build differs from v6's in these ways:

- Line 0's PD is U6 P4, driven like line 1's (an input while the SLIC runs, low to power it down). The expander starts at boot even on a one-line board, since line 0 needs it.
- Card-detect is GPIO7, with the ESP32's internal pull-up.
- J10's pin outputs are P5-P7 (three, not four). GPIO3 on J10 isn't used yet.
- No BM64 option: GPIO15 is the Ethernet chip-select. The BT401 works as on v6.
- **Ethernet:** at boot the firmware looks for a W5500 on J5. With none, it logs one line and carries on. With one, it brings up a second network link with DHCP and the board's name. While the cable is plugged in, that link carries the board's traffic, and Wi-Fi (if set up) stays connected as a standby. A board on a cable needs no Wi-Fi at all: its setup network closes once Ethernet has an address, and the web UI is at the address the router gave it (or `<name>.local`). The console's `eth` command shows the module, cable, address and which link is in use. The chip is polled every 10 ms (J5 has no interrupt line).

## 11. Building a v7

The steps are those of the [v6 build guide](build-v6.md), with these differences:

- **JP2** still moves to the clone side (cut 1-2, bridge 2-3) for a 30-pin clone module: on v7 it routes GPIO3 to J10 instead of card-detect. JP3 (I²S MCLK) is unchanged.
- **C16, C17, D12 and J1**: fit the through-hole or the SMD part on each hybrid footprint (§7).
- **C29, C30**: only for a 3-wire phone (§6).
- **J5**: fit the 2×4 header only if you'll use Ethernet.
- **J7** and its parts don't exist on v7, and there's no BM64 option for J2.

---

## See also

| Doc | What's in it |
|-----|--------------|
| [`hardware-smd6.md`](hardware-smd6.md) | The v6 board: everything v7 carries over |
| [`build-v6.md`](build-v6.md) | Building a v6 board, step by step (v7 differences in §11 above) |
| [`bt401.md`](bt401.md) | The Bluetooth board for J2 |
| [v7 schematic (PDF)](https://github.com/InaccurateLabs/Analog-Redial/blob/main/hardware/kicad/Analog%20Redial%20v7/Analog_Redial_v7_schematic.pdf) | The full schematic, one page |
| [v7 README](https://github.com/InaccurateLabs/Analog-Redial/tree/main/hardware/kicad/Analog%20Redial%20v7) | The design's status and files |
