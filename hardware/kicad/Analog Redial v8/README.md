# Analog Redial v8

> ⛔ **In progress: don't order it.** The schematic is a first draft and there is no PCB layout yet, only the board outline and mounting holes. Nothing has been built, and there is no v8 firmware. Build **v6** (`../Analog Redial v6/`) instead.

v8 is meant to be ordered fully assembled. It keeps v7's phone lines, codec, microSD, Bluetooth, Ethernet and accessory headers, and replaces the plug-in ESP32 board with a module soldered straight to the PCB.

## What changes from v7

- **ESP32-S3-WROOM-1-N16R8 (U1)** instead of the ESP32-C6 DevKit: 16 MB of flash and 8 MB of extra memory (PSRAM). The wide clone footprint, its jumpers (JP2, JP3) and headers J3 and J4 are gone.
- **USB-C on the board (J12)** for power, flashing and the console, with ESD protection (U10) and its own diode (D15) onto +5 V.
- **3.3 V switching regulator (U8, TPS62A02A)**, which runs at a fixed 2.4 MHz. Use the A version: the others slow down at light load, which can reach the audio band.
- **A separate linear regulator (U9) for the codec's analog supply**, so U8's switching noise stays out of the audio.
- **RESET and BOOT buttons (SW1, SW2) and a status LED (D14)**, which used to be on the DevKit.
- **No I/O expander (U6):** the S3 has enough pins to drive both phone lines itself.
- **R22 and R23** hold the first line's F/R and RM low while the ESP32 starts or is being flashed, as R18 and R19 do for the second line.
- **RJ12 jacks J8 and J9** are the R-RJ11R06P-A000 (LCSC C2902699). The pins are in the same places as the Amphenol jack's, with larger holes. It is about 2.5 mm longer, so place it that much further in for the same overhang.
- **R17** is 10 kΩ.

## ESP32-S3 pins

| Function | GPIO |
|---|---|
| Line 0: F/R, RM, SHK, PD | 4, 5, 6, 7 |
| Line 1: F/R, RM, SHK, PD | 15, 16, 17, 18 |
| I²S: MCLK, BCLK, LRCK, DOUT, DIN | 38, 39, 40, 41, 42 |
| I²C: SDA, SCL | 8, 9 |
| SPI bus: MOSI, CLK, MISO | 11, 12, 13 |
| microSD: chip-select, card-detect | 10, 44 |
| Ethernet chip-select | 14 |
| Bluetooth UART: TX, RX | 47, 3 |
| J10: IO1 (analog input), EXP_1, EXP_2, EXP_3 | 1, 2, 21, 48 |
| Status LED | 43 |
| BOOT button | 0 |
| USB D−, D+ | 19, 20 |
| Leave open | 35, 36, 37 (used by the PSRAM), 45, 46 (boot mode) |

Most of these can be swapped to make routing easier. Keep USB on 19 and 20, BOOT on 0, IO1 on GPIO 1-10, and nothing but the LED on 43, which prints text at boot.

## One line or two

Both use the same PCB. For one line, leave out U3, J8, C14, C15, C16, C18, R12, R13, D2, D4, D5, D8 and D9.

## Still to decide

- **DC jack voltage:** U8 is rated for 5.5 V in normal use and 6.5 V at most, but U7 only cuts off at 5.7-6.1 V. For a 5 V-only jack, change R20 from 47 kΩ to 43 kΩ, which cuts off at about 5.5 V.

## Layout notes

- Put U1's antenna at the board edge, with no copper under or beside it, away from the phone lines.
- Keep C33, U8, L1 and C34 tight together over solid ground, away from the codec, the phone lines and the antenna. Keep the U8-L1 connection small.
- Keep D15 and U10 close to J12, and C31 and C32 next to U1 pin 2.
- The `PhoneLine` net class carries over from v7 (0.8 mm clearance).
