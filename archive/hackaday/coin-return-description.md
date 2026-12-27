**Coin Return makes an old payphone take coins again, and give them back.** It's an add-on board for [Analog Redial](https://github.com/InaccurateLabs/Analog-Redial), my open source phone system for old analog phones. Lift the handset and the phone asks for 10 cents. Drop in a dime and it gets counted, and you get dial tone. If your call is answered, the dime drops into the coin box. If nobody picks up, hang up and it comes back out of the coin return... just like it did on the street.

Everything's open under the MIT license: the KiCad files, the firmware, and a build guide with photos.

**Watch it work:** https://youtu.be/cJAOSn4Oe7c

**The main board it plugs into:** https://youtu.be/RSWKeqNtufQ

See full details at https://github.com/InaccurateLabs/Coin-Return

![The Coin Return v1 board, with its connectors labelled](https://inaccuratelabs.github.io/Coin-Return/docs/pics/Coin_Return_v1_annotated.jpg)

### Why I built it

Analog Redial could already make a payphone work as a regular phone: dial tone, ringing, calls. But the best part of a payphone is the coins! On my GTE / Quadrum payphone, the phone company's equipment used to decide what happened to them, and that's long gone. The coin switches and the coin relay are still in there, so all they need is something to read the switches and fire the relay.

The catch is that the relay needs a lot more than the 5 V an ESP32 board runs on. Mine takes **87 volts** to move the flap all the way. So this board makes its own high voltage, and only when it needs it.

### What you can do with it

- **Charge for calls.** Set your own price. The phone asks for the money in a spoken message, and you write the words.
- **Let the phone talk back.** Each coin can play its own clip. By default a nickel says "Feed me." and a dime says "Yum yum."
- **Choose which dial codes are free.** Jokes and songs can be free, while the weather costs a dime.
- **Pick when the coins are kept:** when the call is answered (like a real payphone), when you hang up, or as each one drops.
- **See what's in the coin box.** The web page counts the nickels, dimes and quarters and keeps a log.
- **Do everything Analog Redial does.** Dial codes, an answering machine, VoIP, Home Assistant, and Bluetooth to your cell phone.

### How it works

![Coin Return block diagram](https://inaccuratelabs.github.io/Coin-Return/docs/pics/coin-return-overview.png)

1. **A coin drops** and briefly closes a switch: one each for nickels, dimes and quarters. The board reads the switches, and Analog Redial adds up the credit. The coin waits in a hopper inside the phone.
2. **The board charges up.** To collect or return the coins, it boosts 5 V to 20 V, then up to the relay's voltage, and stores that in a capacitor.
3. **The relay fires.** A 100 ms pulse swings the flap under the hopper. One polarity sends the coins to the coin box, and the other sends them to the return chute.
4. **The high voltage switches off,** and the capacitor drains.

An optional ADS1115 module measures the voltage and the coil current, so the firmware can tell whether the relay really fired. The web page even plots the current during the pulse.

The cable between the two boards carries only 5 V, 3.3 V, ground and I²C. The high voltage stays on the Coin Return board and the short wires to the relay. Any other 3.3 V I²C controller could run the board too, if you write the software.

### ⚠️ High voltage: please read this

**This board makes up to 119 V DC and stores it in a large capacitor. That can injure or kill you.** The capacitor stays charged for a while after you unplug the board. Read the [safety section](https://github.com/InaccurateLabs/Coin-Return/blob/main/docs/hardware-coin-board.md#safety-first-high-voltage) before you build or power one.

The high voltage is off by default: without the J14 jumper, the board only makes about 19 V. There's also a bench test mode that keeps the relay from firing by itself while you work on it.

### Will it work with my payphone?

- **GTE / Quadrum 120B style: yes.** This is the phone I built it for, and the only one it's been tested on so far.
- **Other phones with plain coin switches and a coin relay: probably.** Jumpers set the voltage for your relay: about 19 V for 12-24 V relays, or 52 to 119 V for high-voltage ones.
- **"Smart" payphones (Protel, Elcotel and others): not as they are.** They count coins with their own controller, which has to be removed or bypassed first.
- **Older Western Electric 3-slot phones don't need this board to count coins.** Each coin rings a bell or a gong inside the phone, and Analog Redial can count them by listening. That's in the beta firmware now.

If you try it on another phone, let me know what you find!

### What's next

**v1 is built and working,** and it's the one to build today. **v2** is ordered but not tested yet. It's meant to add ground start as an option, for coin-first payphones that want a coin before they give you dial tone. The firmware for that isn't written yet.

### What it costs

About **$40 a board** if you order five from JLCPCB, including the parts you solder yourself. That's an estimate, not a quote. You also need an Analog Redial board, v6 or later, and of course a payphone.

### Use of AI tools

As with Analog Redial, I wrote a lot of the firmware and docs with Claude Code.

### Build one yourself

- **Coin Return** (hardware, build guide, phone wiring): https://github.com/InaccurateLabs/Coin-Return
- **Analog Redial** (the main board and all the firmware): https://github.com/InaccurateLabs/Analog-Redial
- **3D-printed bracket** for mounting it in a GTE / Quadrum phone, and **printable instruction cards** for the phone's windows: both are in the Coin Return project
