# Analog Redial v7

> **Beta hardware.** The first v7 is built and runs its own firmware build (`smd7`), with Ethernet working; it isn't fully tested. **v6** (`../Analog Redial v6/`) is the current board and the one we recommend. You're welcome to build a v7 yourself, with the changes below.
>
> There are no fab files here yet. Before ordering (also noted on the schematic): change R17 from 100 kΩ to 10 kΩ (the Ethernet pull-up value that was tested), move the Ethernet header J5 to a better spot, then export fresh fab files from the PCB.

The full description, with why each change was made: [v7 board reference](../../../docs/hardware-smd7.md). Assembly: [Build a v7 board](../../../docs/build-v7.md).

v7 is v6.1 with small changes: the same board outline, footprint and main features (two phone lines, microSD, the TCA9534A expander U6, the J11 I²C accessory header, DC-jack protection). It's a new version number, not v6.x, because pins move (microSD card-detect, the first line's PD, J10, GPIO15): it needs its own firmware build, and v6 firmware must not run on it (see Firmware).

## What changes from v6.1

- **Ethernet header J5** (2×4, 2.54 mm) for a W5500 module on a small [adapter board](../../../Ethernet/W5500_adapter_board_v1/), which holds its own 5 V → 3.3 V regulator and lines up with the board's right-hand end, the RJ45 facing outward. The microSD card's SPI lines are shared; the Ethernet chip-select is GPIO15.

  | Pin | Signal | | Pin | Signal |
  |---|---|---|---|---|
  | 1 | GND | | 2 | GND |
  | 3 | SCLK (GPIO19) | | 4 | ETH_CS (GPIO15) |
  | 5 | MOSI (GPIO20) | | 6 | MISO (GPIO18) |
  | 7 | +5 V | | 8 | +5 V |

  The microSD card keeps its own chip-select (GPIO21). Plan and carrier details: [`archive/ethernet.md`](../../../archive/ethernet.md).
- **GPIO15 is now ETH_CS**, with R17 as a pull-up to 3.3 V (on v6 it was the BM64's MFB with a pull-down), so the W5500 stays off the shared bus unless the firmware selects it.
- **No BM64 on v7:** J2 pin 4 (the BM64's MFB) isn't connected. The BT401 Bluetooth board plugs into J2 as before; it never used pin 4.
- **microSD card-detect moves to GPIO7** (GPIO3 on v6).
- **The first line's PD (U4, J9) moves to U6 P4**, through D3, the same way the second line's PD (U3, J8) is driven from U6 P3 through D2 (on v6 it was GPIO7).
- **J10** (JST-XH 7): 1 +5 V, 2 IO1, 3 U6 P5, 4 U6 P6, 5 U6 P7, 6 +3.3 V, 7 GND.
  - **IO1** is ESP32 GPIO3 through JP2, with no pull-up: an analog voltage monitor, or an interrupt/wake input with the pull-up on the accessory.
  - U6's ~INT isn't connected (the firmware polls).
- **Bell-capacitor positions C29 and C30** (not fitted, not in the BOM: 2-pin headers), one per line, for a 3-wire phone: wire a 1-2 µF, 250 V or higher, non-polarised capacitor between the RJ12's pin 2 (the bell wire) and Ring. C30 is the first line (J9), C29 the second (J8).
- **RJ12 footprints with a pin header** (J8, J9): Tip and Ring also come out on a 2-pin header next to each jack, for wiring a phone without a plug.
- **Hybrid footprints** that take either part: C16 and C17 (8 mm electrolytics, through-hole or 8×10.5 SMD), D12 (P6KE82 in DO-41 or SMB), J1 (the slotted DC jack or a DC-050-20).
- **No audio monitor header:** J7 and its parts (R6, R7, C10, C11) are gone; the codec's LOUT2/ROUT2 aren't connected.
- **Battery power:** no charging on the board. Use a 5 V source into the DC jack, or a USB-C power bank.

## Firmware

v7 has its own build, `smd7` (see the board reference's Firmware section). **Don't run the v6 (`smd6`) firmware on a v7:** it drives GPIO7 as the first line's PD, which on v7 is the microSD card-detect switch, and it never sets U6 P4, so that line isn't controlled properly. The v7 build needs: the first line's PD on U6 P4, card-detect on GPIO7 (with the internal pull-up), GPIO15 left alone unless Ethernet is turned on, and no BM64.

## Files

| File | What it is |
|---|---|
| `Analog Redial v7.kicad_pro` / `.kicad_sch` / `.kicad_pcb` | the KiCad project: schematic and routed PCB |
| `Analog_Redial_v7_schematic.pdf` | the schematic as a PDF (re-export it after schematic changes) |

The schematic also has a note, "Ideas for later", with changes that aren't in this version.
