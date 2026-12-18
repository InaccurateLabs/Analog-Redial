# W5500 adapter board v1

> ⛔ **In progress: not built, don't order it.** The schematic is done; the PCB has only a
> board outline and still needs placing and routing.

A small carrier for a W5500 Ethernet module (a WIZnet **WIZ850io** or one of its clones: the
small board with an RJ45 and two rows of 6 pins). It plugs onto the Ethernet header **J5** on
Analog Redial **v7** and sticks off the board's right-hand end.

| Part | What | Footprint |
|---|---|---|
| J1 | 2×4 socket to the main board's J5, on the carrier's **underside** | PinSocket 2×04, 2.54 mm |
| U1 | The W5500 module, on top (two 1×6 sockets, or soldered) | `Custom:WIZ850io_Socket` |
| U2 | AP2112K-3.3 regulator, 5 V → 3.3 V (LCSC C23380830, Tech Public) | SOT-23-5 |
| C1, C2 | 10 µF, regulator input and output | 0805 |
| C3, C4 | 10 µF and 100 nF at the module's 3V3 pins | 0805, 0603 |
| R1, C5 | 10 kΩ and 100 nF: power-up reset on RSTn | 0603 |
| R2, D1 | 1 kΩ and a power LED (optional) | 0603 |
| H1 | M2.5 hole for a standoff to the main board, so plugging a cable in doesn't push on the header | 2.7 mm |

J1, as on the main board's J5:

| Pin | Signal | | Pin | Signal |
|---|---|---|---|---|
| 1 | GND | | 2 | GND |
| 3 | SCLK | | 4 | ETH_CS |
| 5 | MOSI | | 6 | MISO |
| 7 | +5 V | | 8 | +5 V |

The module's INT and NC pins aren't connected (the firmware polls the W5500).

## Before ordering

- **Check U1's footprint against your module.** The seller's pin drawing is a bottom view.
  From the top, with the RJ45 end away from you, the J1 row (GND, GND, MOSI, SCLK, CS, INT)
  should be on the right and the J2 row (GND, 3V3, 3V3, NC, RST, MISO) on the left. A quick
  check: the first pin of each row is GND, which beeps to the RJ45's metal shield.
- **J1 goes on the underside** (flip it to B.Cu): flipped, its pin 1 lands on the main board's
  J5 pin 1.

## Files

| File | What it is |
|---|---|
| `W5500_adapter_board_v1.kicad_pro` / `.kicad_sch` / `.kicad_pcb` | the KiCad project |

Plan and reasoning: [`archive/ethernet.md`](../../archive/ethernet.md).
