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

### Pins

| W5500 signal | Board signal | Notes |
|---|---|---|
| SCLK, MOSI, MISO | GPIO19, GPIO20, GPIO18 (the microSD bus) | Shared with the card. The C6 has one general-purpose SPI host (SPI2); ESP-IDF's SPI master gives each device its own CS and locks the bus per transaction. |
| CS | **GPIO15** | Free once the BM64 is gone. Keeps J15's GPIO3 for accessories. |
| RST | Not connected, or optional | The W5500 resets itself at power-up, and the driver can do a software reset over SPI. Optional: a solder jumper to a spare expander pin for a hard reset. U6 has no spare pin on v7 (P4-P5 J10, P6 J15, P7 SD_CD). |
| INT | Not connected | ESP-IDF 5.2.8's W5500 driver polls when there's no interrupt (`poll_period_ms`). Costs a short SPI read every few ms; measure it (see Tests). |
| 3.3 V, GND | Own regulator (below) | |

Only one new GPIO is needed (CS).

### Header or chip on the board

| Option | For | Against |
|---|---|---|
| **Header for a W5500 module** (recommended) | Optional: only people who want Ethernet buy the module. No 100 Mbit layout or magnetics on our board. Few parts. | A module hanging off the board; the case needs an opening for its RJ45. |
| W5500 + magjack on the board | Neat, one RJ45 next to the phone jacks | Every board pays for it, higher-speed layout, more JLCPCB parts, more board area |

**Header:** pick the module first (the common 2x5 "W5500 Ethernet module"
boards differ in pin order between sellers), then lay the header out to
match its pinout exactly, so it plugs straight in or sits on the board with a
2x5 socket. Put the pinout on the silkscreen. Keep the header near a board
edge, away from the tip/ring copper (see CLAUDE.md's phone-line clearances),
and out of the way of the RJ12 jacks, so nobody plugs a phone cable into it.

### 3.3 V supply

A W5500 draws about 130 mA at 100 Mbit. Don't take that from U5 (the
XC6206 that feeds the accessories and the BT401) or the DevKit's 3.3 V pin.
Give the header its own regulator from +5 V:

- An LDO rated 500 mA or more, e.g. AMS1117-3.3 (a JLCPCB Basic part; check
  stock and the current part number when ordering), with its input and output
  capacitors.
- Dissipation: (5 - 3.3) V × 0.15 A ≈ 0.25 W. Fine in SOT-223 with some copper.
- Fit it only when the header is used, or always: it's cheap either way.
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
   BT401, J10, J15).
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

- Which W5500 module (decides the header's pinout and the case opening)?
- PoE: out of scope for now (needs an isolated PoE module and a different
  power path). The W5500 module approach doesn't stop adding it later.
- Does anyone want Ethernet on an existing v6 by hand-wiring? Possible with
  the same firmware if they use GPIO15 for CS and have no BM64. Not
  documented or supported unless someone asks.
