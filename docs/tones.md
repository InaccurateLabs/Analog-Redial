[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md) · **Tones and rings**

# Tones and rings

Every sound the board plays to a phone that isn't a recording: the call-progress tones, the bell, and the board's own signals. The **tone region** (Settings → Phone, which can follow the UI language) picks the frequencies and cadences of dial tone, ringback, busy and fast busy, and the ring pattern. It's one table in the firmware, [`tone_regions.h`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/firmware/components/tones/include/tone_regions.h), that you can edit to add a country.

Cadences read as **on / off** in seconds, repeating. "Cont." is continuous. **TBD** means we haven't looked it up or confirmed it yet.

The values come from the ITU Operational Bulletin No. 781 (2003) annex, "Tones used in national networks", cross-checked against a country-by-country summary. They are a good-faith reference for a hobby build, not a certified implementation, and national networks have changed since.

## North America (the default)

| Signal | Frequency | Cadence | Notes |
|---|---|---|---|
| Dial tone | 350 + 440 Hz in the standard; **350 + 450 Hz** here | Cont. | |
| Second dial tone (after dialing 9, for an outside line) | The dial tone's frequencies | Three 0.1 s pulses, then continuous | Bluetooth dial-out only |
| Ringback | 440 + 480 Hz | 2 / 4 | What the caller hears while the other phone rings |
| Busy | 480 + 620 Hz | 0.5 / 0.5 | |
| Fast busy (reorder) | 480 + 620 Hz | 0.25 / 0.25 | Also the end of a failed call |
| Wrong number: intercept tones | 955, 1405, 1798 Hz | Three tones back to back (0.33, 0.33, 0.36 s), then silence | Measured from a recording. The standard's Special Information Tones are 913.8 / 1370.6 / 1776.7 Hz, 0.274 / 0.274 / 0.380 s (Telcordia GR-506). Followed by a spoken message, then fast busy |
| Off-hook warning ("howler") | 1400 + 2060 + 2450 + 2600 Hz | 0.1 / 0.1 | Full volume on purpose; Telcordia GR-506 |
| Ring (the bell) | The board's Ring Hz setting | 2 / 4 | The ring frequency isn't regional |

## The board's own signals (not regional)

| Signal | Sound | When |
|---|---|---|
| Confirmation | 350 + 440 Hz, three 0.1 s beeps | A setting accepted by dialing a code |
| Answering-machine beep | 1000 Hz, 0.6 s | Before recording a message (dial 211) |
| Low power | 880 Hz sliding down to 220 Hz, 1.2 s, twice | First pickup after a brownout restart |
| Timer and alarm | The bell, in the card's own ring pattern | Settings → Dial Codes → Timer / Alarm |

## Other regions

How the regions differ from North America. Frequencies in Hz; cadences in seconds on / off.

| Region | Dial tone | Ringback | Busy | Fast busy (reorder) | Ring cadence | Wrong-number tones |
|---|---|---|---|---|---|---|
| **North America** | 350 + 450, cont. | 440 + 480, 2 / 4 | 480 + 620, 0.5 / 0.5 | 480 + 620, 0.25 / 0.25 | 2 / 4 | 3 rising tones (above) |
| United Kingdom | 350 + 450, cont. | 400 + 450, 0.4 / 0.2 / 0.4 / 2 | 400, 0.375 / 0.375 | 400, 0.4 / 0.35 / 0.225 / 0.525 | 0.4 / 0.2 / 0.4 / 2 | TBD |
| Australia / New Zealand | 400 + 425, cont. | 400 + 425, 0.4 / 0.2 / 0.4 / 2 | 425, 0.375 / 0.375 | 425, 0.375 / 0.375 | 0.4 / 0.2 / 0.4 / 2 | TBD |
| India | 400, cont. | 400, 0.4 / 0.2 / 0.4 / 2 | 400, 0.75 / 0.75 | 400, 0.25 / 0.25 | 0.4 / 0.2 / 0.4 / 2 | TBD |
| Germany | 425, cont. | 425, 1 / 4 | 425, 0.5 / 0.5 | 425, 0.25 / 0.25 | 1 / 4 | TBD |
| France | 440, cont. | 400, 1.65 / 3.35 | 440, 0.5 / 0.5 | 440, 0.25 / 0.25 | 1.5 / 3.5 | TBD |
| Italy | 425, 0.6 / 1 / 0.2 / 0.2 | 425, 1 / 4 | 425, 0.5 / 0.5 | 425, 0.2 / 0.2 | 1 / 4 | TBD |
| Spain | 425, cont. | 425, 1.5 / 3 | 425, 0.2 / 0.2 | 425, 0.2 / 0.2 | 1.5 / 3 | TBD |
| Japan | 400, cont. | 384 + 416, 1 / 2 | 400, 0.5 / 0.5 | 400, 0.25 / 0.25 | 1 / 2 | TBD |
| China | 450, cont. | 450, 1 / 4 | 450, 0.35 / 0.35 | 450, 0.7 / 0.7 | 1 / 4 | TBD |
| Generic European (ITU-T) | 425, cont. | 425, 1 / 4 | 425, 0.5 / 0.5 | 425, 0.25 / 0.25 | 1 / 4 | TBD |

Things we know are not settled:

- **Wrong number outside North America.** Most countries use a plain number-unobtainable tone or a recorded announcement rather than the three rising tones, so those regions skip the tones and go to the spoken message (or fast busy). The real tones for the UK, Germany and the others are TBD.
- **Fast busy and busy** are close in some countries (Spain, Italy), and the table's values for a few of them are less certain than the dial tones. Check one against a real phone before trusting it.
- **Ring cadence** in the table is for the bell. A region's ring pattern applies to the incoming-call ring; the timer and alarm have their own.
- Regions not listed (and the language mappings that don't pick one, such as English and French) use North America or the generic European row.

[Features](features.md) lists what plays when.
