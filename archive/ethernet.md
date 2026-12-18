# Wired Ethernet: plan

**Status: plan, nothing built.** Written 2026-12-14 after PR #2 (a W5500
build by graciadotgg) showed it works, but in a way that changed every v6
board. This note covers how to add it so boards without Ethernet don't
change at all.

## Decisions so far

- **Ethernet on new boards only** (v7 onwards, whichever spin gets the
  header). Existing v5/v6 boards stay Wi-Fi only: their SPI lines only go to
  the microSD socket, so adding Ethernet there means hand-wiring.
- **No BM64 on new boards.** The BT401 is the Bluetooth module from here on.
  The two boards sold with a BM64 keep it: the v5/v6 builds (`smd5`, `smd6`)
  keep the BM64 driver and keep getting updates. The new board's build has no
  BM64 option, which frees **GPIO15** (the BM64's MFB pin; the BT401 doesn't
  use it).
- **16 MB modules only.** The 8 MB images have only tens of KB left in their
  app slot; the Ethernet driver stays out of every 8 MB build.

## Hardware

The ESP32-C6 has no Ethernet MAC, so Ethernet means an SPI chip. The **W5500**
is the one ESP-IDF supports best (`esp_eth`, `ETH_W5500_DEFAULT_CONFIG`),
it's what PR #2 used, and cheap modules with the RJ45 and magnetics on them
are easy to find.

### Layout: a header on the board, the module on a carrier

The Analog Redial board gets only a header. The W5500 module sits on a small
**carrier board** that plugs into it and holds the 3.3 V regulator, so
Ethernet takes no board area beyond the header.

**The module** (chosen 2026-12-15): the small W5500 board with two rows of 6
pins on opposite sides and the RJ45 on top. Its pinout, **seen from the
bottom** in the seller's diagram:

| Left row | Right row |
|---|---|
| GND | GND |
| GND | 3V3 |
| MOSI | 3V3 |
| SCLK | NC |
| CS | RST |
| INT | MISO |

The diagram is a bottom view: from the top, left and right swap. Check the
footprint against the real module before ordering carriers (the classic
mistake is a mirrored carrier).

### Main board header

2×4, 2.54 mm, GND at one end and +5 V at the other. 5 V, not 3.3 V: the carrier makes its own 3.3 V, so the
W5500's ~130 mA never loads U5 or the DevKit.

| Pin | Signal | Board net | Notes |
|---|---|---|---|
| 1 | GND | GND | Ground pair at one end: both pads on the same pour. |
| 2 | GND | GND | |
| 3 | SCLK | GPIO19 | microSD bus clock, shared, next to ground. Keep the stub from the bus short. |
| 4 | CS | GPIO15 | Active low. **10 kΩ pull-up to 3.3 V on the main board** (see below), so the W5500 stays deselected whenever the firmware isn't driving it. |
| 5 | MOSI | GPIO20 | microSD bus data out, shared. |
| 6 | MISO | GPIO18 | microSD bus data in, shared. The W5500 only drives it while its CS is low. |
| 7 | +5 V | +5V | 5 V pair at the other end, sharing the carrier's ~150 mA. Feeds its 3.3 V regulator; not U5's 3.3 V and not the DevKit's. |
| 8 | +5 V | +5V | |
| 9 (2×5 only) | INT | solder jumper, open | Not used: the driver polls. For a later board with a spare pin. |
| 10 (2×5 only) | RST | solder jumper, open | Not used: the carrier's RC resets the chip at power-up. Same. |

- The microSD card keeps its own CS on **GPIO21** and its card detect (GPIO7 on
  v7); only SCLK, MOSI and MISO are joined to the header.
- SCLK, MOSI and MISO are the microSD card's bus (SPI2), shared: ESP-IDF's
  SPI master gives each device its own CS and locks the bus per transaction.
  Only CS (GPIO15, free now that new boards drop the BM64) is a new pin.
- Two grounds are enough for a carrier plugged straight in (no ribbon cable).
- **Orientation:** turned 180°, the carrier's 5 V pins would land on GND (a
  short on the 5 V supply); shifted a row, 5 V would reach GPIO pins. In
  practice it can't happen: the carrier sticks off the right-hand end of the
  board, so it only fits one way. Still mark pin 1 and label the GND and 5 V
  ends on both boards.
- **RST and INT aren't on the header.** v7 has no spare pin for them (as of
  2026-12-15: U6 P4 is Line 0's PD, P5-P7 and GPIO3 go to J10, card detect is
  GPIO7). The carrier resets the chip at power-up
  (below), the driver can reset it over SPI, and ESP-IDF 5.2.8's W5500 driver
  polls when there's no interrupt (`poll_period_ms`).
- **Option, if there's room: 2×5** with pin 9 INT and pin 10 RST, each joined to
  a spare pin on the main board only through a solder jumper, open by
  default. A later board with spare pins could use them; the carrier works
  either way.
- Place it at the board's right-hand edge (the carrier sticks off that end), close to the microSD's SPI lines (short stubs off
  the bus), away from the tip/ring copper and the RJ12 jacks (CLAUDE.md's
  phone-line clearances), with the pinout on the silkscreen.

### GPIO15 on new boards

On v5/v6 GPIO15 is the BM64's MFB, with a 100 kΩ pull-down (MFB must idle
low) and on J2 pin 4. New boards drop the BM64 (the BT401 adapters leave J2
pin 4 unconnected, checked on both versions), so:

| Part | v5/v6 | New boards | Why |
|---|---|---|---|
| 100 kΩ pull-down on GPIO15 | Fitted | **Replace with a 10 kΩ pull-up to 3.3 V** (same spot) | A pull-down would hold the W5500's CS low during boot and whenever Ethernet is set to None: the W5500 would then drive MISO and corrupt the microSD card's reads. The pull-up keeps it off the bus, and keeps GPIO15 from floating without the carrier. |
| J2 pin 4 | GPIO15 (BM64 MFB) | **Not connected**, marked NC | Keeps the Ethernet CS off the Bluetooth header, so a BM64 carrier plugged into a new board can't get its power button toggled, and shortens the CS line's stub. |
| MFB net / BM64 parts | Used | Removed | No BM64 on new boards. |

**GPIO15 pulled high at boot: tested 2026-12-15** on a v6 (phone.local,
MAC 98:a3:16:96:91:f0) with a 10 kΩ from GPIO15 to 3.3 V (the board's 100 kΩ
pull-down still fitted, so the pin sat at about 3 V):

- Normal boot, several times (power-up, esptool reset, console resets): all
  subsystems up, microSD mounted, Wi-Fi connected.
- Download mode: `esptool read_mac` and `espefuse summary` reached the chip.
- USB console: `board_info` answered.
- eFuses: `JTAG_SEL_ENABLE = False` (and DIS_PAD_JTAG, DIS_USB_JTAG = False).
  GPIO15 is a strapping pin only for choosing the JTAG source when that eFuse
  is burned, so on these chips its level at boot doesn't matter. A module with
  that eFuse burned would be unusual; `espefuse summary` shows it.

### Carrier board

- **The board:** `Ethernet/W5500_adapter_board_v1/` (KiCad project, started
  2026-12-16: schematic done, PCB has only an outline). The module is
  `Custom:WIZ850io` / `Custom:WIZ850io_Socket` in the shared library: the module
  is a WIZnet **WIZ850io** clone (same pinout), rows 20.32 mm apart, outline
  23 × 28.4 mm.
- **5 V → 3.3 V regulator: AP2112K-3.3** (SOT-23-5, 600 mA, about 0.3 V
  dropout at full load, stable with ceramic capacitors; LCSC C23380830, the
  Tech Public AP2112K-3.3TRG1; the Diodes original is C51118). Not an
  AMS1117: the main board's +5 V comes through the SS34 diode, so it can be about 4.5 V,
  and an AMS1117 needs about 1.1 V of headroom. EN tied to VIN. 10 µF on its
  input and output, plus 10 µF and 100 nF next to the module's 3V3 pins.
  Dissipation: (4.5-5 - 3.3) V × 0.15 A ≈ 0.2-0.25 W; give its GND pin some
  copper. A SOT-223 alternative with low dropout: AP7361C-33E.
- **Both module 3V3 pins** to the regulator output, **both module GND pins**
  (each side) to ground: they're for current and a solid connection, not
  separate supplies.
- **RST:** 10 kΩ pull-up to 3.3 V and about 100 nF to GND, a clean power-up
  reset. If the 2×5 header is used, also take RST to pin 10.
- **INT:** not connected (or to pin 9 on a 2×5 header). NC stays unconnected.
- **Mechanics:** plugging in a network cable pushes hard on the module, so
  don't rely on the header pins: a mounting hole and standoff to the main
  board or the case, and the RJ45 lined up with a case opening.
- Optional: a power LED; a 0 Ω resistor or jumper in the 5 V feed to measure
  the current.
- The SPI lines are 3.3 V on both sides: no level shifting.

### Bus sharing with the microSD card

Card and Ethernet share SPI2. Things to get right:

- The card mounts first (it starts at 400 kHz, then goes to 20 MHz). PR #2
  moved `sdcard_init()` before `wifi_init()` for this. Do that only on a board
  with Ethernet turned on.
- Both on one bus means a long card write (a call recording) can delay an
  Ethernet transfer, and the other way round. RTP is 20 ms packets, so a few
  ms of waiting is fine. Measure it with recording on.
- W5500 SPI clock: start at 20 MHz, the same as the card.

## Firmware

### Build and settings

- **A new board type** for the new spin (`CONFIG_BOARD_TYPE_SMD7`,
  `build.smd7/`, `smd7/16MB` release images). v7 already needs its own build
  for its pin changes. The pin map has no BM64 pins and defines
  `BOARD_ETH_CS GPIO_NUM_15`.
- **A Kconfig option** (`CONFIG_AR_ETHERNET`), on in the new board's 16 MB
  build, off everywhere else. The driver, its web settings and its console
  commands are only compiled in when it's on.
- **A runtime setting**, Settings → Hardware → **Ethernet: None / W5500 module**,
  next to the Bluetooth module choice. Default None. With None the firmware
  never touches GPIO15 and never probes, so a board without the module
  behaves exactly like today.
- Optional auto-detect at boot, like the Bluetooth detection: probe the W5500's
  version register once (it reads 0x04); found → offer to turn it on. Probing
  is safe on the new board because nothing else is on GPIO15.

### One network layer

Today most code assumes Wi-Fi (`WIFI_STA_DEF`). Change that once:

- `net_active_ip()` / `net_active_netif()` (PR #2's `wifi_get_active_ip_info()`
  is the right shape): VoIP's same-network check, homecall, the web UI's
  address, the provisioner, the hunt and every "my IP" log line use it.
- **Ethernet first, Wi-Fi as the fallback.** When the cable has link and an
  address, Ethernet is the default route. Wi-Fi stays configured.
- **Wi-Fi radio off** once Ethernet has been up for a while (say 30 s), and
  back on if Ethernet loses link. This frees the Wi-Fi buffers (tens of KB of
  heap), more than Ethernet uses. A setting: "Turn Wi-Fi off while Ethernet
  works" (default on).
- **Address changes** (switching interface, DHCP renew to a new address):
  re-register SIP, re-announce mDNS and homecall (PR #2's homecall fix), and
  tell the other hunt phones.
- **mDNS on whichever interface is active**, so `name.local` keeps working.
- **No DHCP server** (a direct cable to another board, or a switch with
  nothing else): fall back to a link-local address (169.254.x.x, ESP-IDF's
  AutoIP) after about 30 s, so two boards on one cable still find each
  other. Link-local avoids PR #2's hard-coded 10.0.0.x, which can clash with a
  real network.

### Web page and console

- Settings → Hardware: the Ethernet choice.
- Settings → Network (or General): Ethernet status (link, speed, address, MAC,
  DHCP or link-local) next to Wi-Fi's, and the "Wi-Fi off while Ethernet works"
  setting.
- Console: `eth_status` (PR #2 has one).
- `/api/status`: `net: "eth" | "wifi"`.

### Memory

| | Cost | Saving |
|---|---|---|
| Flash | Driver + settings: estimate 40-60 KB | 16 MB builds have over 1 MB free |
| RAM | Ethernet task, RX/TX buffers: estimate 10-15 KB | Wi-Fi off: more than that |

Measure both on the first build: `idf.py size`, and the lowest free heap
during a VoIP call with the web page open (the heap has been the tight
resource; see the auto-update heap note in memory).

## What to take from PR #2

Credit graciadotgg as co-author in the commits that reuse it.

- The homecall re-announce when the address changes: good on every board, can
  go in on its own now.
- `wifi_get_active_ip_info()` and its use in `voip.c`.
- The W5500 bring-up sequence and the link up/down handling in `wifi.c`, as a
  starting point for a separate `eth` component.

Not taken: the pin changes for every v6, the sdkconfig changes for other
builds, the fixed 10.0.0.x fallback, OSC, the weather and Bluetooth changes.

## Tests (first board)

1. Without the module, Ethernet None: everything as on v6 (calls, microSD,
   BT401, J10 including GPIO3).
2. Module fitted, setting None: GPIO15 never toggles (logic probe), no change.
3. Ethernet on: DHCP address, `name.local`, web page, OTA update over the
   cable.
4. Unplug the cable: Wi-Fi comes back within seconds, SIP re-registers, a hunt
   ring between boards still arrives. Plug it back: back to Ethernet.
5. VoIP call over Ethernet with a call recording to microSD: no audio gaps
   (`audiostat`), RTP jitter on the Call diagnostics card.
6. Two boards on one cable, no router: link-local addresses, homecall
   between them.
7. Lowest free heap during a call with the web page open, Wi-Fi off and on.
8. Polling cost: `audiostat`'s slowest frame (PR #1's counters) with Ethernet
   on and idle.

## Open questions

- 2×4 or 2×5 header (2×5 only if the board has room for the INT/RST jumpers).
- Where the carrier sits in the case, and its RJ45 opening.
- PoE: out of scope for now (needs an isolated PoE module and a different
  power path). The W5500 module approach doesn't stop adding it later.
- Does anyone want Ethernet on an existing v6 by hand-wiring? Possible with
  the same firmware if they use GPIO15 for CS and have no BM64. Not
  documented or supported unless someone asks.
