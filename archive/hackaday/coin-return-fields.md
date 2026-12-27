# Hackaday.io page for Coin Return: the other fields

The project description is in [coin-return-description.md](coin-return-description.md): paste that whole file into Details. These go in the page's other boxes.

**Name:** Coin Return: make an old payphone take coins again

**Summary** (140 characters at most):

> An open source board that reads a payphone's coin switches and fires its coin relay, so a real payphone collects or returns your coins.

**Tags:** `payphone`, `telephony`, `retro`, `esp32`, `esp32-c6`, `i2c`, `high voltage`, `boost converter`, `kicad`, `esp-idf`

**Cover image:** `docs/pics/coin_board_mounted.jpeg` in Coin-Return (the board in the phone). Hackaday crops the cover wide, so a landscape photo of the whole payphone would be better.

**Links:** https://github.com/InaccurateLabs/Coin-Return · https://github.com/InaccurateLabs/Analog-Redial · https://youtu.be/cJAOSn4Oe7c · https://youtu.be/RSWKeqNtufQ

## Components

| Qty | Part | What it's for |
|---:|---|---|
| 1 | Analog Redial board, v6 or later | Dial tone, calls, messages, web page, coin credit |
| 1 | TCA9534A I/O expander | Reads the coin switches and drives the relay circuit over I²C |
| 1 | MC34063 | First boost stage: 5 V to 20 V |
| 1 | UC3843 | Second boost stage: 20 V to 52-119 V |
| 1 | 220 µF 200 V capacitor | Stores the energy for the relay pulse |
| 1 | Panasonic TX2-5V relay | Picks the polarity: collect or return |
| 1 | ADS1115 module (optional) | Measures the high voltage and the coil current |
