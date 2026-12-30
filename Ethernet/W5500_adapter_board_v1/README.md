# W5500 adapter board v1

> **Built and working on the first v7 board** (100 Mbit/s). Only one has been tried, so check U1's footprint against your module before ordering (see [Before ordering](#before-ordering)).

A small carrier that adds wired Ethernet to Analog Redial **v7**. It holds a W5500 Ethernet module (a WIZnet **WIZ850io** or one of its clones: the small board with an RJ45 and two rows of 6 pins), plugs onto the main board's Ethernet header **J5**, and lines up with the main board's right-hand end, with the RJ45 facing outward. Build steps: [Build a v7 board, section 7](../../docs/build-v7.md#7-the-ethernet-adapter-optional).

## How it works

- **SPI, shared with the microSD card.** The W5500 sits on the same SCLK, MOSI and MISO lines as the card, with its own chip-select (ETH_CS, GPIO15 on the main board). The card keeps its own chip-select (GPIO21), so both can be used at the same time.
- **Its own 3.3 V.** The module draws about 150 mA, more than the main board's 3.3 V regulator should supply on top of its own load, so the carrier takes +5 V from J5 and makes 3.3 V with U2, an AP2112K-3.3 LDO. The main board's +5 V comes through a diode and can be about 4.5 V; the AP2112K needs only about 0.3 V of headroom.
- **Power-up reset.** R1 and C5 hold the module's RSTn low for a moment after power-up (about 1 ms), then R1 pulls it high. The firmware doesn't drive reset.
- **No interrupt line.** The module's INT pin isn't connected: the firmware polls the W5500.
- **J1 is on the underside.** A 2×4 pin header is fitted on the bottom of the carrier, pins pointing down, and plugs into a socket at J5; the module sits on top.

## J1 pinout

The same as the main board's J5:

| Pin | Signal | | Pin | Signal |
|---|---|---|---|---|
| 1 | GND | | 2 | GND |
| 3 | SCLK | | 4 | ETH_CS |
| 5 | MOSI | | 6 | MISO |
| 7 | +5 V | | 8 | +5 V |

## Bill of materials

| Ref | Qty | Part | Package | Source |
|---|---|---|---|---|
| U2 | 1 | AP2112K-3.3TRG1, 3.3 V 600 mA LDO (Tech Public) | SOT-23-5 | LCSC [C23380830](https://www.lcsc.com/product-detail/C23380830.html) (JLCPCB Extended) |
| C1, C2 | 2 | 10 µF 25 V X5R ceramic (Samsung CL21A106KAYNNNE): U2's input and output | 0805 | LCSC [C15850](https://www.lcsc.com/product-detail/C15850.html) (Basic) |
| C4, C5 | 2 | 100 nF 50 V X7R ceramic (Yageo CC0603KRX7R9BB104): C4 at the module's 3V3 pins, C5 the reset capacitor | 0603 | LCSC [C14663](https://www.lcsc.com/product-detail/C14663.html) (Basic) |
| R1 | 1 | 10 kΩ 1% (UNI-ROYAL 0603WAF1002T5E): reset pull-up | 0603 | LCSC [C25804](https://www.lcsc.com/product-detail/C25804.html) (Basic) |
| J1 | 1 | 2×4 pin header (male), 2.54 mm, on the **underside**, pins down. Its mate on the main board's J5 is a 2×4 female socket (Würth 61300821821) | 2×4 THT | [DigiKey](https://www.digikey.com/en/products/detail/w%C3%BCrth-elektronik/61300821821/16579774) |
| U1 | 1 | W5500 module: WIZnet WIZ850io or a clone with the same pinout | 2× 1×6, 2.54 mm | WIZnet distributors, or AliExpress ("W5500 WIZ850io") |
| (U1) | 2 | 1×6 female socket, 2.54 mm (optional: to plug the module in instead of soldering it) | 1×6 THT | any 2.54 mm single-row socket |

JLCPCB can fit U2, C1, C2, C4, C5 and R1 (all on the underside, with J1, so order bottom-side assembly). J1 and the module (or its sockets) are through-hole parts to solder by hand.

**On the main board** (v7), J5 takes the 2×4 2.54 mm **socket** (female), so no bare 5 V pins stand on the board when the adapter is off.

![A finished adapter with its W5500 module, beside a bare adapter board](../../docs/pics/build-v7/w5500-module-and-adapter.jpg)

![The adapter plugged into J5 of a v7 board](../../docs/pics/build-v7/17-ethernet.jpg)

## Before ordering

- **Check U1's footprint against your module.** The seller's pin drawing is a bottom view. From the top, with the RJ45 end away from you, the J1 row (GND, GND, MOSI, SCLK, CS, INT) should be on the right and the J2 row (GND, 3V3, 3V3, NC, RST, MISO) on the left. A quick check: the first pin of each row is GND, which beeps to the RJ45's metal shield.
- **J1 goes on the underside:** flipped, its pin 1 lands on the main board's J5 pin 1.

## Files

| File | What it is |
|---|---|
| `W5500_adapter_board_v1.kicad_pro` / `.kicad_sch` / `.kicad_pcb` | the KiCad project |

Plan and reasoning: [`archive/ethernet.md`](../../archive/ethernet.md).
