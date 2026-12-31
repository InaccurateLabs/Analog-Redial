[Home](../README.md) · [1 · Get a board](board.md) · **2 · Parts & assembly** · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md)

# Build a v7 board, step by step

> **v7 is beta hardware. [v6](build-v6.md) is the current board and the one we recommend.** You're welcome to build a v7 yourself if you want wired Ethernet and don't mind being an early tester. The first board works with one phone line, the microSD card and Ethernet; what hasn't been checked is listed in the [v7 board reference](hardware-smd7.md#what-has-been-tested). Read [the notes in the KiCad folder](https://github.com/InaccurateLabs/Analog-Redial/tree/main/hardware/kicad/Analog%20Redial%20v7) before ordering one.

From a board that arrives from the fab with its surface-mount parts on to a board ready to flash. It's the [v6 build](build-v6.md) with these differences:

- **Wired Ethernet is an option:** a 2×4 socket (J5) and a small [adapter board](#7-the-ethernet-adapter-optional) with a W5500 module on it.
- **The fab can fit more for you:** the 470 µF capacitors, the TVS diode and the DC jack have footprints that take a surface-mount part or a through-hole one.
- **3-wire phones:** a place for a bell capacitor on each line (C29, C30).
- **Tip and Ring pins** beside each phone jack, for wiring a phone without a plug.
- **v7 has its own firmware** (`smd7`). Never put v6 firmware on it.
- **Bluetooth is the [BT401 board](bt401.md) only.** The older BM64 board doesn't work on v7.

> ⚠️ **This board makes real telephone-line voltages:** about 48 V DC off-hook and about 60 V AC while ringing, with peaks near 90 V. Never connect its jacks to house or telco wiring, and don't touch the jacks, the Tip/Ring pins, the bell capacitors or the SLIC pins while it's powered.

## 1. Choose your build

| Choice | Options |
|--------|---------|
| **Lines** | one (line 0) or two: the second line needs U3, J8 and C17, with nothing else to set |
| **Ethernet (J5)** | fit the socket and build the adapter if you want a wired connection. Without them the board uses Wi-Fi, as v6 does |
| **Extra I/O (J10)** | fit it if you'll use the pin outputs |
| **Accessory header (J11)** | fit it for the [Coin Return board](https://github.com/InaccurateLabs/Coin-Return) or another I²C add-on |
| **3-wire phone** | fit C30 (line 0) or C29 (line 1) only if your phone needs a bell capacitor ([step 7](#step-7-c30-and-c29-bell-capacitors-3-wire-phones-only)) |
| **Module** | genuine ESP32-C6-DevKitC-1, 32 pins (recommended), or a 30-pin clone with JP2/JP3 moved (step 1). 16 MB recommended; [what 8 MB gives up](bom.md#flash-size-16-mb-or-8-mb) |

The board's silkscreen says "Line 0" and "Line 1", and so does this page. The web pages call them Line 1 and Line 2.

## 2. Tools

- Soldering iron with a fine tip, and solder
- Flush cutters
- Multimeter (continuity and DC volts): not optional, see [section 5](#5-check-before-power)
- A craft knife, for the clone's solder jumpers only
- A 2 A USB-C charger, or a regulated 5-6 V DC supply (never 9 V or 12 V)
- An analog telephone with an RJ11/RJ12 cord

## 3. Components needed

Links for the parts v7 shares with earlier boards are in the [parts list](bom.md).

| Ref | Part | Qty | Needed for | Notes |
|-----|------|-----|------------|-------|
| **U1** | ESP32-C6-DevKitC-1 (32-pin) or a 30-pin clone | 1 | every build | 16 MB recommended. 8 MB works, best with a microSD card: [what it gives up](bom.md#flash-size-16-mb-or-8-mb) |
| **U4** | Silvertel AG1171 SLIC | 1 | every build | line 0 |
| **J9** | RJ12 jack, Amphenol 87180-062LF | 1 | every build | line 0 |
| **C16** | 470 µF 16 V electrolytic: 8 mm radial with 3.5 mm pitch, or 8 × 10.5 mm SMD | 1 | every build | line 0, polarized. Skip if the fab fitted it |
| **U3** | AG1171 SLIC | 1 | two lines | line 1 |
| **J8** | RJ12 jack | 1 | two lines | line 1 |
| **C17** | 470 µF 16 V, as C16 | 1 | two lines | line 1, polarized. Skip if the fab fitted it |
| **D12** | P6KE82**A** (through-hole) or SMBJP6KE82A (SMD) TVS diode | 1 | optional, recommended | line protection, polarized. Skip if the fab fitted it |
| **J1** | DC barrel jack, 5.5 × 2.1 mm through-hole, or DC-050-20 (SMD) | 1 | optional, recommended | Skip if the fab fitted it |
| **J5** | 2×4 socket, female, 2.54 mm | 1 | Ethernet | takes the adapter board's pins. A socket here leaves no bare 5 V pins on the board |
| **J10** | JST XH 7-pin, vertical, **B7B-XH-A** | 1 | extra I/O | mates with an XHP-7 housing and SXH-001T-P0.6 crimps |
| **J11** | JST XH 5-pin, right-angle, **S5B-XH-A** | 1 | payphone / I²C add-ons | mates with XHP-5. Pin 1 is +5 V ([pinout](hardware-smd7.md#8-j11-ic-accessory-header)) |
| **J2** | 1×8 pin header, 2.54 mm | 1 | optional | for the Bluetooth board; pin 1 is 3.3 V |
| **C30**, **C29** | 1-2 µF, 250 V or higher, non-polarized film capacitor | 1 per line | 3-wire phones | C30 is line 0, C29 is line 1 |
| **J3**, **J4** | 1×2 pin header | 2 | optional | rarely useful: see the [v7 reference](hardware-smd7.md#9-mcu-module-variants) |
| | microSD card | 1 | optional | FAT-formatted |

There's no J7 audio monitor header on v7, and no R6, R7, C10 or C11.

The Ethernet adapter's own parts are in [section 7](#7-the-ethernet-adapter-optional).

## 4. Before you start

Look the board over: the fab has placed the codec, U6, the resistors and small capacitors, the microSD socket and the regulator. **Check whether C16, C17, D12 and J1 are already fitted.** If they are, skip their steps: each position takes one part, never both kinds.

Find U1's outline, the two SLIC outlines, J5, J10 and J11, and on the back the two solder jumpers **JP2** and **JP3**, labelled "Wide esp32 short / cut".

<table>
  <tr>
    <td width="50%"><img src="pics/V7_board_top.png" alt="The v7 board design from above, with its through-hole parts fitted"></td>
    <td width="50%"><img src="pics/build-v7/v7_board_back.png" alt="The back of the v7 board design, with JP2 and JP3 between the module's rows of pins"></td>
  </tr>
  <tr>
    <td align="center">The v7 design from above, parts fitted. J5 is at the bottom right</td>
    <td align="center">The back. JP2 and JP3 are between the module's rows</td>
  </tr>
</table>

## Steps

Lowest parts first, tallest last, so the board sits flat when it's upside-down on the bench during soldering. For each part: push it in from the top, check it's flat and the right way round, solder one pin, check again, then solder the rest and trim the leads. Photos marked "v6" show the same step on a v6 board.

### Step 1: JP2 and JP3 (30-pin clone only)

Skip this with the genuine 32-pin module.

On the back, each jumper has three pads, with pads 1 and 2 joined by a thin trace. For a clone, **cut the trace between pads 1 and 2** with a craft knife, check with the meter that they no longer connect, then **bridge pads 2 and 3** with a blob of solder. Do both, JP2 and JP3. Never leave both sides bridged: that shorts a signal to a USB data line.

JP3 carries the codec's clock, so a clone has no sound without it. JP2 connects GPIO3 to J10.

<table>
  <tr>
    <td width="50%"><img src="pics/v6_esp32_solder_jumpers.png" alt="JP2 and JP3 before"></td>
    <td width="50%"><img src="pics/build-v6/v6_bridged.png" alt="JP2 and JP3 after the rework"></td>
  </tr>
  <tr>
    <td align="center">Before (v6): 1-2 joined, as made</td>
    <td align="center">After (v6): 1-2 cut, 2-3 bridged</td>
  </tr>
</table>

### Step 2: D12, line TVS diode (optional, recommended)

Skip this if the fab fitted it.

**Polarized:** the band on the diode goes to the band end of the silkscreen. For the through-hole part, bend the leads to the hole spacing and lay it flat. Clip the leads after soldering them on the back of the board.

![D12 at the left edge of a v6 board, band toward the top, leads not trimmed yet](pics/build-v6/03-d12-module.jpg) *D12 at the left edge, leads not trimmed yet (v6; this board had its module fitted first)*

### Step 3: U1, the ESP32-C6 module

<table>
  <tr>
    <td width="50%"><img src="pics/build-v6/v6_realESP32.jpg" alt="Genuine 32-pin ESP32-C6-DevKitC-1"></td>
    <td width="50%"><img src="pics/build-v6/v6_cloneESP32.jpg" alt="Clone 30-pin ESP32-C6"></td>
  </tr>
  <tr>
    <td align="center">Option A (v6): genuine DevKitC-1, 32 pins</td>
    <td align="center">Option B (v6): 30-pin clone from the back, pins through and ready to solder</td>
  </tr>
</table>

#### Option A: genuine ESP32-C6-DevKitC-1 (32 pins)

1. Seat it as the silkscreen outline shows. The footprint takes both modules: the left row of holes is shared, and on the right there are two rows, one for each module's width, so the pins only drop in where they fit.
2. Solder one pin at each far corner. Check the module sits flat and square against the board, and reheat a corner to adjust if not.
3. Solder the rest.
4. Check that every pin is soldered, on the top side and the bottom side.

#### Option B: 30-pin clone

Step 1 (JP2, JP3) must be done first. No pin has to be removed from the clone.

1. Seat it as the silkscreen outline shows: **the module's top two pins hang off the top edge of the board.** On the right, its pins drop into the row of holes that matches its width.
2. Solder one pin at each far corner, check it's flat and square, then solder the rest.
3. Check that every pin is soldered, on the top side and the bottom side.

### Step 4: headers and the DC jack (all optional)

- **J5**, a 2×4 socket, for the Ethernet adapter. **It must stand straight**, because the adapter plugs down into it: solder one pin, check it from two sides, then do the rest.
- **J2**, 1×8 pins, for the BT401 Bluetooth board. Pin 1 matches the silkscreen and carries **3.3 V**. Pin 4 is labelled "15" on the board but isn't connected.
- **J1**, the DC jack, if the fab didn't fit it. The through-hole jack has chunky pins, so use a hot iron and give the solder a moment to flow into the slots.
- **J10**, 7 pins, extra I/O. The holes take either a standard 2.54 mm pin header or the JST XH header (B7B-XH-A).
- **J11**, 5 pins, the I²C accessory header: a standard 2.54 mm pin header or the right-angle JST XH (S5B-XH-A), which faces off the right-hand edge of the board.

<table>
  <tr>
    <td width="50%"><img src="pics/build-v7/16-finished.jpg" alt="A v7 board with J5, a black 2×4 socket, at the right-hand end below the ESP32 module"></td>
    <td width="50%"><img src="pics/build-v6/v6_dc_jack.jpg" alt="DC jack and connectors on a v6 board"></td>
  </tr>
  <tr>
    <td align="center">J5, the black 2×4 socket at the right-hand end</td>
    <td align="center">DC jack, J11 (white, beside the module) and J2 (black) on a v6</td>
  </tr>
</table>

### Step 5: RJ12 jacks and 470 µF capacitors

Place your RJ12 jacks: J9 for line 0, and J8 too for two lines. They snap in; check they sit flat before soldering, then **check that every pin is soldered**: a missed one leaves a line that rings or powers up but never goes off-hook.

Then the 470 µF capacitors, if the fab didn't fit them: C16 for line 0 and C17 for line 1. **They're polarized:** the negative side (the stripe, and the shorter lead) faces the white marking on the board. The outlines are labelled "line 0" and "Line 1"; for a one-line board use line 0, the one on the right.

![C16 fitted in the right-hand of the two 470 µF outlines on a v6 board; J9 at the front left](pics/build-v6/16-finished.jpg) *J9 at the front left, and C16 in the outline marked "line 0" (v6)*

**Wiring a phone without a plug:** each jack has two holes labelled **Tip** and **Ring** on the back of the board. Solder wires or a 2-pin header there. They carry the same voltages as the jack.

### Step 6: U4, AG1171 SLIC for line 0 (and U3 for line 1)

A 14-pin module that stands upright. **Note which way it faces before soldering:** the module's circuit board goes on the RJ12 side of the pin holes, as in the picture. Desoldering a 14-pin module is miserable. Solder one end pin, check it stands straight and square, then the other end, then the rest. For two lines, fit U3 in the "Line 1" outline the same way.

![U4, the line 0 SLIC, fitted along the left half of a v6 board](pics/build-v6/08-u4.jpg) *U4 fitted in the "Line 0" outline (v6)*

### Step 7: C30 and C29, bell capacitors (3-wire phones only)

Most phones, including nearly all North American ones, use two wires and need nothing here. Some European phones have a third wire for the bell: such a phone dials and talks but never rings unless there's a capacitor for it.

Fit a **1-2 µF, 250 V or higher, non-polarized** film capacitor, never an electrolytic: **C30** for line 0, **C29** for line 1. The holes are a 2.54 mm pair, so a larger capacitor needs its leads bent or short insulated wires. The phone's bell wire goes to pin 2 of the RJ12.

## 5. Check before power

1. **Bridges:** look for solder joining neighbouring pins, above all on the RJ12 jacks, J5, the JST headers and the module.
2. **Polarity:** C16/C17 stripes to the negative pads; D12's band at the silkscreen band.
3. **Shorts:** with the meter on continuity, +5 V to GND and 3.3 V to GND both read open. J10 pins 1 (+5 V) and 6 (+3.3 V) to pin 7 (GND) are easy places to probe.
4. **J5:** its two "5V" pins to its two "GND" pins read open.
5. **JP2/JP3** (clone): one side of each bridged, never both.

![The back of a finished one-line v6 board, every joint soldered and the leads trimmed](pics/build-v6/15-back-soldered.jpg) *The back of a finished one-line board (v6): check every joint before power*

## 6. First power-on

Nothing plugged into the phone jacks, J5 or J11 yet.

- Power from USB-C (or the DC jack with a regulated 5-6 V, 2 A supply). The module's LED comes on, and nothing gets warm. If anything does, unplug and go back to [section 5](#5-check-before-power).
- Measure +5 V and 3.3 V (J10 pins 1 and 6): both within a few percent. On the DC jack, +5 V reads a few tenths of a volt below the supply.
- Then plug in a phone. It does nothing yet: there's no firmware.

![A finished one-line v7 board: the module, U4, J9 and J5 fitted by hand; the 470 µF capacitors and the DC jack placed by the fab](pics/build-v7/16-finished.jpg) *A finished one-line v7 board. On this one the fab fitted the 470 µF capacitors, D12 and the DC jack*

## 7. The Ethernet adapter (optional)

The adapter is a small board, [`W5500_adapter_board_v1`](https://github.com/InaccurateLabs/Analog-Redial/tree/main/Ethernet/W5500_adapter_board_v1), that holds a W5500 Ethernet module and its own 3.3 V regulator. It plugs down onto J5.

<table>
  <tr>
    <td width="50%"><img src="pics/build-v7/w5500_adapter_top.png" alt="The adapter from above: the two rows of module holes at the top and bottom, and an arrow showing the RJ45 port faces right"></td>
    <td width="50%"><img src="pics/build-v7/w5500_adapter_bottom.png" alt="The adapter's underside: the 2×4 position J1, the regulator U2 and the small parts"></td>
  </tr>
  <tr>
    <td align="center">Top: the module goes here, its RJ45 port the way the arrow points</td>
    <td align="center">Underside: J1 (drawn with a socket; fit pins) and the surface-mount parts</td>
  </tr>
</table>

| Ref | Part | Qty | Notes |
|-----|------|-----|-------|
| **U1** | W5500 module: WIZnet **WIZ850io**, or a clone with the same two rows of 6 pins | 1 | on the top |
| **J1** | 2×4 pin header, male, 2.54 mm | 1 | on the **underside**, pins pointing down |
| | 1×6 socket, female, 2.54 mm | 2 | optional, to plug the module in instead of soldering it |
| U2, C1, C2, C4, C5, R1 | regulator and small parts | | surface-mount, on the underside: placed by the fab. Values and part numbers are in the [adapter's README](https://github.com/InaccurateLabs/Analog-Redial/blob/main/Ethernet/W5500_adapter_board_v1/README.md) |

1. **Check your module against the board first.** Sellers' pin drawings are often seen from below. The first pin of each row is GND, which beeps to the RJ45's metal shell: those two pins go in the square holes.
2. **Solder J1 on the underside**, pins pointing down (the top says "Pins go DOWN"). The easy way to get it straight is to plug the header into J5 and set the adapter on top.

![The adapter's underside as it arrives: U2, the capacitors and R1 placed by the fab](pics/build-v7/w5500-adapter-underside.jpg) *The adapter's underside as it arrives*
3. **Solder the module (or its two sockets) on the top**, RJ45 facing the way the arrow points.

<table>
  <tr>
    <td width="50%"><img src="pics/build-v7/w5500-module-and-adapter.jpg" alt="A finished adapter with its W5500 module, beside a bare adapter board"></td>
    <td width="50%"><img src="pics/build-v7/w5500-adapter-soldered.jpg" alt="The underside of a finished adapter: the module's two rows of pins soldered, and the 2×4 pins pointing down"></td>
  </tr>
  <tr>
    <td align="center">A finished adapter, beside a bare board</td>
    <td align="center">Its underside: the module's pins soldered, J1's pins pointing down</td>
  </tr>
</table>
4. With the meter, check that J1's 5V and GND pins aren't shorted, and that the module's 3V3 and GND pins aren't either.
5. **Turn the power off**, then plug the adapter into J5. The RJ45 faces off the right-hand end of the main board, and the adapter's edge lines up with the board's edge. "5V" on the adapter goes to "5V" on J5. **Turned round, or shifted by a row, it would short the 5 V supply or put 5 V on the ESP32's pins,** so look before you power it.

The adapter sits over the right-hand side of the ESP32 module and the inner end of J11, and covers the module's right-hand button. Check that nothing on its underside touches the module or J11.

![The Ethernet adapter plugged into J5 of a v7 board, its RJ45 port facing off the right-hand end](pics/build-v7/17-ethernet.jpg) *The adapter on J5*

## 8. Flash it and check it

Follow [3 · Flash & test](flashing.md), and give the board type the first time, because a new board can't say what it is:

```bash
cd firmware/bringup
./flash_board.py --board smd7
```

**Never flash `smd6` on a v7,** even though the two look alike: the v6 firmware drives a pin that is the microSD card switch on v7. Later flashes recognize a v7 by themselves.

Then, on the console:

| Type | You should see |
|------|----------------|
| `line_exp` | U6, the I/O expander, answers. v7 needs it even with one line |
| `sd_test` | with a card in: the card writes and reads back |
| `eth` | with the adapter and a cable: "cable connected", an address, and "in use: eth". "no module found at boot" means the adapter wasn't seen: power off and check that it's seated on J5 |

**On a cable, the board needs no Wi-Fi.** It takes an address from your router, its setup network closes, and its web page is at that address or at `http://<name>.local`. If Wi-Fi is set up too, it stays connected as a standby.

Last, plug in a phone: lift the handset for a dial tone, and run the ring test on the Diagnostics page.

---

**Next: [3 · Flash & test](flashing.md)**, then [4 · Set up & use](setup.md). Pinouts and the reasons behind v7's changes are in the [v7 board reference](hardware-smd7.md).
