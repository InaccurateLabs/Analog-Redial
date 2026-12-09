# Analog Redial v6.2

> ⛔ **In progress: not built, don't order it.** The schematic is done; the PCB is still
> v6.1's layout and has to be updated from the schematic and routed for the changes below.
> There are no fab files yet. Build **v6** (`../Analog Redial v6/`) instead.

v6.2 is v6.1 with small changes: the same board outline, footprint and main features (two
phone lines, microSD, the TCA9534A expander U6, the J11 I²C accessory header, DC-jack
protection). The parts that move are kept to a minimum.

## What changes from v6.1

- **J15, a second accessory header** (JST-XH 7, horizontal, in J11's pin order):
  1 +5 V, 2 +3.3 V, 3 SDA, 4 SCL, 5 GND, 6 IO1, 7 IO2.
  - **IO1** is ESP32 GPIO3, straight through JP2, with no pull-up: an analog voltage monitor,
    or an interrupt/wake input with the pull-up on the accessory.
  - **IO2** is U6's P6.
  - U6's ~INT isn't connected (the firmware polls).
- **U6's pins move around:** P7 is now the microSD card-detect (SD_CD), which frees GPIO3 for
  J15. J10's pins 2-3 are U6 P4-P5; pins 4-5 aren't connected.
- **Bell-capacitor headers J13 and J14** (not fitted), one per line: for a 3-wire phone,
  wire a 1-2 µF, 250 V or higher, non-polarised capacitor between pin 1 (the bell wire,
  the RJ12's pin 2) and pin 2 (Ring).
- **No audio monitor header:** J7 and its parts (R6, R7, C10, C11) are gone.
- **Battery power:** no charging on the board. Use a 5 V source into the DC jack, or a
  USB-C power bank.

**Firmware:** none of this is in the firmware yet (SD_CD on U6 P7, GPIO3 and U6 P6 on J15).
It will come once a board is built. Until then a v6.2 would run the `smd6` build, but its
microSD card-detect and J10 pins 4-5 won't match.

## Files

| File | What it is |
|---|---|
| `Analog Redial v6.2.kicad_pro` / `.kicad_sch` / `.kicad_pcb` | the KiCad project (the PCB isn't updated from the schematic yet) |
| `Analog_Redial_v6.2_schematic.pdf` | the schematic as a PDF |

The schematic also has a list of ideas for later ("Changes for v6.2"); they aren't in this
version.
