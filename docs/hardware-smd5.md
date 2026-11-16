[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md)

# Board reference: v5 (SMD5)

> **v5 is built and working.** The first boards (a genuine DevKitC-1 and a 30-pin
> clone, both with the BM64 companion) came up on the bench: audio path, microSD,
> Wi-Fi, over-the-air updates and Bluetooth. v4 remains the board with the longest
> track record. Everything here that isn't listed as new against v4 carries over from
> v4 unchanged.

> ⚠️ **v5 boards with the 30-pin clone module: read before soldering.** On a v5 board the clone's
> **bottom-right 5V pin** is wired to **GND** (the footprint is wrong for the clone's pinout). If you fit a
> clone, **take that pin out**: cut it off the module, or leave it unsoldered, so it doesn't connect to the
> board at all. The **bottom-left 5V pin** is then the module's only 5 V connection, and it is enough. Left
> in, the pin shorts the 5 V rail to ground. With the power off, check with a meter that the 5 V pin has no
> continuity to ground. The genuine 32-pin DevKitC-1 is not affected. **v5.1** (and v6) have the footprint
> fixed, so nothing needs removing there.

Design reference for the v5 board: a 2-layer, ESP32-C6-based
analog-phone-line gateway carrying one or two POTS lines through Silvertel
AG1171 SLICs and an Everest ES8388 stereo codec, plus an optional Bluetooth
companion.

KiCad projects: [`hardware/kicad/Analog Redial v5`](https://github.com/InaccurateLabs/Analog-Redial/tree/main/hardware/kicad/Analog%20Redial%20v5)
(the boards as fabbed) and [`Analog Redial v5.1`](https://github.com/InaccurateLabs/Analog-Redial/tree/main/hardware/kicad/Analog%20Redial%20v5.1)
(the same board with the clone 5V-pin footprint fixed, plus small silkscreen and fab-file updates; not built
yet). Everything on this page applies to both. Its custom symbols and
footprints (SLICs, RJ12 jacks, ESP32-C6 modules, BM64) are maintained
separately and shared across boards:
[InaccurateLabs/MajorHack-Kicad-Libraries](https://github.com/InaccurateLabs/MajorHack-Kicad-Libraries) —
grab that too if you want to open the schematic for editing, not just view
or order it.

## What's new against SMD4

| Change | Why |
|--------|-----|
| **Expansion header (J2)** | 8 pins: 3.3 V, a serial port, a control pin and line 0's audio; currently used for the Bluetooth board — see §9 |
| **Dedicated 3.3 V LDO (U5)** for the BM64 | Keeps the module's radio bursts off the DevKit's own regulator |
| **MFB on GPIO15** with a 100 kΩ pull-down | The BM64's power button needs firmware control and must idle low |
| **SHK divider 15 kΩ → 100 kΩ** | Fixes SMD4's as-built off-hook level, which sat below the ESP32's input-high threshold |
| **Dual MCU footprint** | Takes the genuine 32-pin DevKitC-1 *or* a 30-pin AliExpress clone — see §10 |
| **C10/C11 → 5 mm disc footprint, DNP** | Drops an Extended part; fit 1 µF only if you want the J7 monitor header |
| **Board grew to 115 × 54 mm** | 5 mm longer than SMD4 — **needs its own enclosure**, an SMD4 case won't fit |

## 1. Board overview

| Item | Detail |
|------|--------|
| MCU carrier | **ESP32-C6-DevKitC-1** — a complete dev board (own USB-C port, reset button, onboard 3.3 V regulator), header/socket-mounted rather than a soldered module |
| Codec | **ES8388** stereo codec, QFN-28, I²C address **0x10** (CE tied to GND) |
| SLIC | 1–2× **Silvertel AG1171**, SIL package, hand-soldered |
| Storage | Internal SPI flash (SPIFFS) always; optional **microSD** (SPI) on single-line builds |
| Power input | **USB-C** (via the DevKit's own port) **or** a **DC jack**, diode-ORed onto one +5 V rail |
| Expansion header | **J2**, currently used for the optional Bluetooth board — see §9 |
| Copper | **2 layers** (`F.Cu`, `B.Cu`) |
| Board size | **115 × 54 mm** |
| Connectors | RJ12 ×1–2 (phone lines), USB-C, DC jack, microSD (optional), expansion header **J2** (optional) |

Reference designators below follow the current schematic: **U1** = the
ESP32-C6-DevKitC-1 carrier, **U3**/**U4** = the two AG1171 SLICs, **J8**/**J9**
= their RJ12 jacks, **J1** = the DC jack, **D1** = the power diode-OR diode,
**J5** = the line-1/microSD jumper header, **Card1** = the microSD socket,
**J2** = the expansion header (currently used for the Bluetooth board), **U5** = its 3.3 V LDO.

## 2. Schematic and layout

The schematic and top copper layer are below; open the KiCad project
(above) for the bottom layer, the 3D view, or to trace any net not called
out here.

**Schematic:**

![SMD5 schematic](pics/smd5_schematic.png)

**PCB layout, top copper/silkscreen:**

![SMD5 PCB](pics/V5_board_front.png)

## 3. Power tree

Two 5 V sources feed one board-level **+5 V** rail through a diode-OR, so
either input works alone and neither can back-feed the other:

```text
USB-C (DevKit's own port) ──► DevKit onboard 5V/3.3V reg ──► DevKit 3V3 pin
                                                                    │
J1 (DC jack) ──[D1, Schottky, cathode → +5V]──┐                    │
                                               ▼                    ▼
                                        board +5V rail ──────► ES8388, I²C
                                               │                pull-ups
                                               ├──────────────► U3/U4 +VPWR (SLICs)
                                               └──────────────► U5 (BM64 LDO) ──► +3V3_BM
```

- **USB-C** power comes in through the DevKit module's own USB-C connector
  and is regulated by the DevKit's own onboard supply — nothing on the
  carrier PCB does that conversion.
- **DC jack (J1)** is an alternative 5 V input, isolated from USB-C by a
  series Schottky diode (**D1**, same SS14 class used elsewhere on this
  design), cathode toward +5 V. Whichever source is present (or higher)
  supplies the rail; the diode blocks reverse current into the other source.
- **The jack takes a regulated 5–6 V supply only.** Nothing on the board
  reduces a higher voltage, so a 9 V or 12 V adapter overvolts the SLICs and
  the LDOs (the XC6206's absolute maximum is about 6.5 V). Label the jack
  "DC 5-6V ONLY" on the silkscreen.
- The diode drops roughly 0.3–0.5 V. If the DC supply needs to clear the
  DevKit onboard regulator's minimum input headroom after that drop, spec
  the DC brick a bit above 5 V (5.5–6 V) rather than exactly 5 V — check the
  specific DevKit module's onboard regulator datasheet for its minimum input.
- **No separate 3.3 V LDO for the main board logic.** The carrier PCB's
  3.3 V rail (ES8388 + its I²C pull-ups, and any other 3.3 V logic on the
  PCB) is drawn directly from the DevKit module's own 3.3 V output pin.
  **SMD5 adds a second, dedicated 3.3 V LDO (U5)** off the raw +5 V rail,
  purely for the BM64 — see §9.
- The raw **+5 V** rail (before the DevKit's regulator) also feeds each
  AG1171's **+VPWR**, with local bulk capacitance at each SLIC.
- The DevKit module's own **EN/RESET** is left unconnected on the carrier —
  the module already has its own pull-up and reset button onboard.

## 4. J5: line-1 SLIC vs. microSD (jumper-selected)

GPIO18–21 are wired to the microSD socket directly; line 1's SLIC control
signals (F/R, RM, PD, SHK) are brought out to a second row on header **J5**
(2×4, 0.1"). Bridging shunts across each pair on **J5** routes those four
GPIOs to line 1's SLIC instead of the microSD card:

| J5 pin | Signal | J5 pin | Signal |
|---|---|---|---|
| 1 | GPIO21 (SD CS) | 2 | Line 1 PD |
| 3 | GPIO20 (SD MOSI) | 4 | Line 1 RM |
| 5 | GPIO19 (SD CLK) | 6 | Line 1 SHK |
| 7 | GPIO18 (SD MISO) | 8 | Line 1 F/R |

Bridge 1-2, 3-4, 5-6, 7-8 to enable line 1 and disable the microSD socket;
leave all four open (no jumper block populated) to use the microSD socket
instead. Without a jumper installed, line 1 has no GPIO path at all — see
[§7, build variants](#7-build-variants) for how this pairs with which
hardware gets stuffed.

## 5. ES8388 codec

One stereo codec serves both phone lines over a single I²S bus: line 0 uses
the codec's left channel, line 1 uses the right channel — each with its own
dedicated ADC input and DAC output, so both lines' receive audio digitizes
simultaneously every I²S frame. I²S (MCLK/BCLK/LRCK/DIN/DOUT) and I²C
(SDA/SCL, address `0x10`) wiring is standard and visible in the schematic
above — unchanged from SMD4.

I²S: 48 kHz, 16-bit stereo, ESP32 as master, codec as slave — one LRCK frame
carries one line-0 sample and one line-1 sample. No on-chip crystal; MCLK
comes entirely from the ESP32 I²S master.

**Single-ended inputs only.** Each line's receive audio lands on its own
dedicated ADC pin (LIN1 for line 0, RIN1 for line 1) — the codec's second
ADC input pair (LIN2/RIN2) isn't used for audio on this board.

### Grounding (DGND / AGND / HPGND)

All three of the codec's ground pins, plus its exposed pad, tie to the same
board **GND** plane — they are not isolated nets on this PCB. The split
exists inside the package so digital switching noise doesn't ride on
sensitive analog references; on the PCB, route each bypass cap's ground
terminal to the nearest matching pin for the shortest loop, then stitch the
pins together at the codec.

Any monitor header on the codec's second output pair returns to the same
GND plane, at or near HPGND — do not float a monitor jack on a separate
ground island.

## 6. AG1171 SLIC & RJ12 wiring

> **Never connect the RJ12 jacks to a wall jack or a telephone-company line.**
> Each one is a telephone-company side (FXS) interface, not a line input: it
> supplies about 48 V DC off-hook and about 60 V AC while ringing (peaks near 90 V), which can injure
> someone and damage the telephone network. The board is only for connecting to
> phones directly.

Each SLIC (**U4** = line 0, **U3** = line 1) interfaces one RJ12 jack (**J9**
line 0, **J8** line 1) with the following support network.

| Signal | Wiring |
|--------|--------|
| **+VPWR** | Board **+5 V** rail, with local **470 µF** electrolytic bulk capacitance per SLIC plus a 100 nF bypass close to the SLIC's power pins |
| **PD** (power-down) | Driven from an ESP32 GPIO through a series diode only (1N4148W-class, cathode toward the PD pin) — **no pull-up or pull-down resistor**. Per the AG1171 datasheet, PD should never be pulled to a logic high; GPIO low = power-down, GPIO high (diode blocks, PD floats) = run |
| **SHK** (hook status) | AG1171 SHK is a ~3.3 V logic output with an internal 3.3 kΩ pull-up (datasheet: VOH 2.8 V min) — **not** 5 V, whichever rail the SLIC runs from. **SMD5 uses a 10 kΩ / 100 kΩ divider**, giving ~2.9 V off-hook — comfortably above the ESP32-C6's 2.475 V input-high threshold (0.75 × VDD). This fixes SMD4's as-built 10 kΩ / 15 kΩ divider, which landed at ~1.9 V and only worked on some pads by luck |
| **F/R** (ring cadence), **RM** (ringing mode) | Driven directly as 3.3 V ESP32 GPIO outputs — no level shifting needed, since these are ESP32-driven control inputs on the SLIC, not SLIC-driven signals |
| **VIN** (needs external drive) | Fed from the codec's DAC output for that line through a coupling capacitor |
| **VOUT** (SLIC-driven) | Feeds the codec's ADC input for that line through a coupling capacitor and series resistor |
| **Tip/Ring** | Straight from the RJ12 jack to the SLIC, with a surge clamp hanging off it — the AG1171 datasheet's own Figure 4 protection circuit. Each line has a 4-diode bridge (M7/1N4007-class, D4–D11) that steers every tip and ring conductor two ways: down to GND (D4–D7) if it goes below ground, and up to a shared `/P6K` bus (D8–D11) if it goes too far positive. **One** unidirectional TVS (**D12**, P6KE82A, cathode on `/P6K`, anode on GND) clamps that bus for both lines — the datasheet's "only one needed per line card". The bridge isn't in series with the line, and it isn't there for wiring polarity |

```text
+5V ──► +VPWR (SLIC)      470µF + 100nF locally at each SLIC

ESP32 GPIO ── PD net ──►|──► PD pin      (diode only — cathode toward PD, no pull-up)

ESP32 GPIO ◄── SHK ── 10k ──┬── (from SLIC SHK pin, ~3.3 V logic)
                           100k   ← SMD5's fixed value
                             │
                            GND

ESP32 GPIO ─────────────► F/R    (output — ring cadence)
ESP32 GPIO ─────────────► RM     (output — ringing mode)

Codec DAC out ──[coupling cap]──► SLIC VIN
SLIC VOUT ──[coupling cap + series R]──► Codec ADC in

Tip/Ring ◄──► RJ12 jack
              │
              ├── [M7 ×2 per conductor] ──► GND      (clamps below ground)
              └── [M7 ×2 per conductor] ──► /P6K ──[D12 P6KE82A]──► GND   (one TVS, both lines)
```

**SHK divider: fixed on SMD5**, unlike SMD4. SMD4's as-built 15 kΩ
pull-down makes the off-hook level ~1.9 V, below the ESP32-C6's guaranteed
input-high threshold of 2.475 V — SMD5 uses 100 kΩ instead (≈2.9 V
off-hook), designed in rather than needing a rework. See
[`hardware-smd4.md`](hardware-smd4.md) §7 for the full story if you're
comparing against an SMD4 board.

**Mounting:** the AG1171 is a through-hole SIL module — hand-soldered even
on this SMD board.

## 7. Build variants

One PCB, two stuffing options, selected by which SLIC/jack/socket parts are
populated and whether **J5**'s jumpers are bridged:

| Build | Populate | Leave unpopulated | J5 jumpers | Firmware |
|-------|----------|--------------------|------------|----------|
| **A — Dual line** | **U4**/**J9** (line 0, always), **U3**/**J8** (line 1) | **Card1** (microSD) | **Bridged** (1-2, 3-4, 5-6, 7-8) — routes GPIO18–21 to line 1's SLIC | Settings → General → Board hardware: **A second phone line** |
| **B — Single line + microSD** | **U4**/**J9** (line 0 only), **Card1** | **U3**, **J8** (line 1) | **Open** (no jumper block) — routes GPIO18–21 to the microSD socket | Settings → General → Board hardware: **A microSD card (one phone line)** |

Line 0 (**U4**/**J9**) is wired to its own fixed GPIOs and is present on
every build. Line 1 and microSD are mutually exclusive: whichever one you
want, populate its parts and set **J5** to match. Card-detect (microSD pin
9 → GPIO3) means firmware checks for a card before touching the SPI bus, so
a missing card is reported cleanly instead of a failed mount attempt.

## 8. 2-layer PCB notes

This board routes on 2 copper layers (`F.Cu`/`B.Cu`) rather than 4. Standard
2-layer tradeoffs apply and are worth keeping in mind when reviewing or
modifying the layout:

![SMD5 PCB bottom](pics/V5_board_rear.png)


- **No dedicated ground/power plane** — GND is a deliberately-poured zone on
  one side with stitching vias tying the two layers together, rather than a
  continuous internal plane. Worth confirming a continuous GND pour exists
  under the audio path (SLIC VIN/VOUT, ES8388 analog pins) specifically,
  since a broken return path there shows up as noise/crosstalk rather than a
  dead short.
- **Current-carrying nets** — the +5 V feed to the AG1171s' VPWR doesn't have
  a plane to spread heat or voltage drop across; size that trace with normal
  2-layer current-carrying practice rather than assuming a plane will help.
- **EMI/crosstalk** is generally higher on 2 layers than 4 for the same
  routing density, since there's no plane between signal layers to shield
  one from another. Not disqualifying for this design — control signals and
  audio-band I²S are not high-speed enough to be fussy about it — just worth
  a visual check on the copper pour rather than assuming it's a wash.

## 9. Expansion header (J2): currently used for the Bluetooth board

**SMD5 addition.** An 8-pin, 2.54 mm header that brings out power, a serial
port, one control pin and line 0's audio, so a small board can plug straight
on. Today that's the Bluetooth board (a BM64 carrier, `Bluetooth/BM64/BM64_Board_v1/`
in the repository), but nothing about it is Bluetooth-specific: use it for
anything that fits these signals.

| J2 pin | Signal | What it is | Notes for your own use |
|--------|--------|------------|------------------------|
| 1 | `+3V3_BM` | 3.3 V from **U5**, a dedicated XC6206 LDO off the +5 V rail (not the DevKit's 3.3 V) | Up to about 200 mA (the XC6206's rating), minus what U5's own drop allows from the 5 V rail |
| 2 | GPIO17 (U0RXD) | ESP32-C6 input: the board **receives** serial data here | 3.3 V logic. A UART at any baud the firmware sets, or a plain GPIO |
| 3 | GPIO16 (U0TXD) | ESP32-C6 output: the board **transmits** serial data here | 3.3 V logic |
| 4 | GPIO15 | Control pin, with a **100 kΩ pull-down** on the main board | GPIO15 is an ESP32-C6 strapping pin: it must be low at power-up, which the pull-down sees to. Fine as an output (power button, reset, enable) or an input |
| 5 | Line 0 microphone out | Line 0's SLIC `VOUT` (the handset's microphone) through **C22**, 1 µF | Analog audio, AC-coupled: what the person on line 0 says |
| 6 | Audio ground reference | GND through **C24**, 1 µF | AC ground for a differential microphone input (`-` side) |
| 7 | Line 0 earpiece in | Into line 0's SLIC `VIN` through **C23** 1 µF and **R16** 1 kΩ | Analog audio, AC-coupled: what you feed here is heard in line 0's earpiece, mixed with the board's own audio. The 1 kΩ limits fault current into the SLIC |
| 8 | GND | Ground | |

**Orientation matters.** Pin 1 is +3.3 V and pin 8 is GND, so a board mated
rotated 180° shorts the regulator's output straight to ground. Mark pin 1 on
both silkscreens and dry-fit before applying power.

**The serial pins are free when nothing is fitted.** With no Bluetooth module
chosen in Settings → General → Board hardware, the firmware doesn't start its
link on GPIO16/17. (On SMD4 they were on headers J3/J4. On SMD5, J3/J4 carry
different signals: see [§10](#j3-and-j4-on-smd5).)

### How the Bluetooth board uses it

Two modules work. The **BM64** carrier (about $14) plugs into the header. The
cheaper **DFRobot DFR0781 (BT401)** module (about $3.50) works hand-wired to it,
pin for pin as in [its notes](https://github.com/InaccurateLabs/Analog-Redial/blob/main/Bluetooth/DFR0781_BT401/BT401_NOTES.md);
an [adapter board](https://github.com/InaccurateLabs/Analog-Redial/tree/main/Bluetooth/DFR0781_BT401/DFR0781_BT401_board_v1) for it, plugging in like the BM64 carrier, is designed but not yet built or tested. No extra parts are needed: J2.7 straight to its DACL pad, J2.5 to its MIC pad. It has a text command set
with call control and no setup step; the firmware switches its DAC off whenever
there's no Bluetooth audio, so it doesn't load line 0's earpiece input. The status LED shows pairing and connection
state once one is fitted: see [the status light reference](setup.md#7-the-status-light).

| J2 pin | BM64 pin | Job |
|--------|----------|-----|
| 1 | `BAT_IN` | Module power |
| 2 | `HCI_TXD` | Module → board: events |
| 3 | `HCI_RXD` | Board → module: commands |
| 4 | `MFB` | Power button / UART wake |
| 5 | `MIC_P1` | Handset microphone → the paired phone |
| 6 | `MIC_N1` | Microphone `-` side |
| 7 | `AOHPL` | The paired phone's audio → earpiece |
| 8 | GND | |

Audio never passes through firmware: both directions are analog, between the
module and line 0's SLIC. The ESP32 only carries control over the serial link.

**SMD5 and later only.** On SMD4 the same signals take hand-wiring and board
modifications, which is why [`hardware-smd4.md`](hardware-smd4.md) doesn't
describe it.

## 10. MCU module variants

> ⚠️ **v5 boards with the 30-pin clone module: read before soldering.** On a v5 board the clone's
> **bottom-right 5V pin** is wired to **GND** (the footprint is wrong for the clone's pinout). If you fit a
> clone, **take that pin out**: cut it off the module, or leave it unsoldered, so it doesn't connect to the
> board at all. The **bottom-left 5V pin** is then the module's only 5 V connection, and it is enough. Left
> in, the pin shorts the 5 V rail to ground. With the power off, check with a meter that the 5 V pin has no
> continuity to ground. The genuine 32-pin DevKitC-1 is not affected. **v5.1** (and v6) have the footprint
> fixed, so nothing needs removing there.


The footprint accepts two modules, and they are **not** pin-compatible:
pad positions 12/13 and 19/20 swap between vendors.

| Pad | Genuine ESP32-C6-DevKitC-1 | 30-pin AliExpress clone |
|-----|---------------------------|--------------------------|
| 12 | `GPIO2` (I²S MCLK) | `GPIO12` / USB D− |
| 13 | `GPIO3` (microSD card-detect) | `GPIO13` / USB D+ |
| 19 | `GPIO12` / USB D− | `GPIO2` |
| 20 | `GPIO13` / USB D+ | `GPIO3` |

Two 3-pad solder jumpers take care of the only two nets affected:
**JP3** routes `I2S_MCLK` and **JP2** routes the microSD card-detect to
either pad 12/13 (genuine module, bridged by default) or pad 19/20 (clone).
Set correctly, both land on the module's GPIO2/GPIO3, so both variants use
the normal `CONFIG_BOARD_TYPE_SMD5` build with native USB working.

| Jumper | Net | Default (pads 1–2 bridged) | Clone (cut 1–2, bridge 2–3) |
|--------|-----|---------------------------|------------------------------|
| **JP3** | `I2S_MCLK` | pad 12 | pad 19 |
| **JP2** | `SD_CD` | pad 13 | pad 20 |

<table>
  <tr>
    <td width="50%"><img src="pics/v6_esp32_solder_jumpers.png" alt="The Analog Redial v5 board: solder jumpers for the 30-pin clone module"></td>
    <td width="50%"><img src="../docs/assets/photo-placeholder.svg" alt=" (photo coming soon)"></td>
  </tr>
  <tr>
    <td align="center">v5 board: modification needed for the cheap 30-pin esp32-c6-devkit</td>
    <td align="center">add photo of finished rework</td>
  </tr>
</table>

Bridge one side only: both sides together short GPIO2 to a USB data line.
<a id="j3-and-j4-on-smd5"></a>**J3 and J4** (2-pin headers, signal and GND) are wired to pads 20 and 19, so
what they carry depends on the module:

| Header | Pad | Genuine DevKitC-1 | 30-pin clone, jumpers on the clone side |
|---|---|---|---|
| **J3** | 20 | `GPIO13` / USB D+ | `GPIO3`, microSD card-detect (via JP2) |
| **J4** | 19 | `GPIO12` / USB D− | `GPIO2`, I²S MCLK (via JP3) |

With the genuine module they are the live USB data lines, so leave them unconnected
unless you mean to wire USB there. With a clone they are in use by the board, so
don't connect anything; the clone's USB lines (pads 12/13) reach only the
cut side of JP2/JP3 and come out on no header.

(`CONFIG_BOARD_TYPE_SMD5_CHEAP` remains for a clone board with the jumpers
left at the default, which costs native USB.)

> ⚠️ **Clone module: no USB console unless JP2 and JP3 are moved.** With the jumpers left in the factory
> position, a clone board runs the `smd5_cheap` firmware, which uses the clone's GPIO12 and GPIO13 (its native USB
> pins) for the codec clock and the microSD card-detect. The USB serial port then **disappears about a second
> after every boot**, and there is no console over USB. The module's *other* USB-C port (the UART one, with its own
> USB-serial chip) doesn't fix that: it shares GPIO16/17 with the Bluetooth header, so a Bluetooth board fills it
> with binary data. Use the web UI over Wi-Fi, or **move JP2 and JP3 to the clone side and flash `--board smd5`**,
> which gives a USB console. To flash a board in this state, hold **BOOT**, tap **RESET**, release **BOOT**: the
> chip's built-in downloader appears as a serial port. That is for flashing only; it is not a console.
 Full detail, including the
symptoms of getting it wrong, is in
[`archive/hardware/smd5.md`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/archive/hardware/smd5.md).

## 11. Board size & connectors

| Item | Detail |
|------|--------|
| Board size | **115 × 54 mm**, 2-layer — **5 mm longer than SMD4** (110 × 54 mm), so an SMD4 enclosure will not fit |
| Phone lines | RJ12 ×1 (single-line build) or ×2 (dual-line build), **J9**/**J8** |
| Power | USB-C (via the DevKit module's own port) and DC jack (**J1**), diode-ORed |
| Storage | microSD, optional, single-line build only |
| Expansion header | **J2**, currently used for the optional Bluetooth board — §9 |
| J3, J4 | 2-pin headers on module pads 20/19; what they carry depends on the module (§10) |

---

## See also

| Doc | What's in it |
|-----|--------------|
| [`hardware-smd4.md`](hardware-smd4.md) | The v4 board, the one with the longest track record |
| [`build-v5.md`](build-v5.md) | Building a v5 board, step by step |
| [`building.md`](building.md) | Hand-solder order, pre-power checks, first power-on |
| [`hardware-smd6.md`](hardware-smd6.md) | v6, built and working (microSD and J10 not checked yet): two lines and microSD together, J10, J11 |
| [`hardware-coin-board.md`](hardware-coin-board.md) | The payphone coin board, built and working on one payphone: coin switches and the coin relay, on v6's J11 |
| [`bom.md`](bom.md) | Parts list / shopping checklist |
| [`archive/hardware/smd5.md`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/archive/hardware/smd5.md) | Dev notes: jumper plan, MCU footprint details, open questions |
| [KiCad project](https://github.com/InaccurateLabs/Analog-Redial/tree/main/hardware/kicad/Analog%20Redial%20v5) | The real source of truth for anything not covered above |
