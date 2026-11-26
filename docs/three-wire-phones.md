[Home](../README.md) · [1 · Get a board](board.md) · [2 · Parts & assembly](bom.md) · [3 · Flash & test](flashing.md) · [4 · Set up & use](setup.md) · [Troubleshooting](troubleshooting.md) · **Three-wire phones**

# Three-wire phones (the bell wire)

Some older European telephones have **three** wires to the wall instead of two: the two line
wires, plus a **bell wire**. This page explains what that third wire is for, why such a phone
stays silent on a plain two-wire line, and how to make one ring and work on an Analog Redial board.

> **Status:** the wiring below follows how these phones are built, but it hasn't yet been tried
> with a real three-wire phone on a board. Check each wire with a meter before you rely on it.

> **Never connect an Analog Redial board to a wall jack or a telephone-company line.** Each RJ12
> is the telephone-company side of a line: about 48 V DC when a phone is lifted and about 60 V AC
> while it rings (peaks near 90 V). Connect phones to it, and nothing else.

## What the third wire is

A normal analog phone needs two wires, called **A and B** in the UK and **La and Lb** in Germany
(tip and ring on the Analog Redial). The third wire only carries the ringing signal to the bell.

It exists because of how the bell is connected. A bell is a coil, and a coil would pass the
line's DC current and make the line look permanently off-hook, so every bell is wired in
series with a **DC-blocking capacitor**. Older designs put that capacitor in each phone.
The UK's plug-and-socket system of the early 1980s moved it into the master socket instead and
added a third wire to carry the ringing to every phone on the line. The phone then connects its
bell between that **bell wire** and the **A wire**, and has no capacitor of its own.

The reason was pulse dialling. With the capacitor in each phone, the pulses from one phone
made the bells of the others on the line tinkle. When a phone in the new system is lifted, it
connects the bell wire to A, which short-circuits every bell on the line and stops the tinkle.

The same idea appears elsewhere. The German TAE socket has a pin called **W** for an
external bell, though that use is obsolete. One report of a 1986 Swiss PTT telephone says its
ringer only works when its a wire is joined to W. Swiss and German wiring differs from the
UK's, so work from your own phone's markings or schematic, not from this page.

| System | Line wires | Third wire | Where the capacitor is |
|--------|-----------|------------|------------------------|
| UK plug and socket (1980s) | A and B | Bell wire | In the master socket, between B and the bell wire |
| German TAE (older sets) | La and Lb | W | Depends on the set |
| Swiss PTT (1986 example) | a and b | W | Depends on the set: check |

## Why it doesn't ring on a two-wire line

A phone built for the three-wire arrangement expects the capacitor to be outside it. Plug it into
a two-wire line and its bell is connected from the bell wire to A, but the bell wire goes nowhere
and there's no capacitor. The bell circuit is never completed, so it doesn't ring.
(US phones put the capacitor inside the phone, so they ring on two wires.)

## Making it work on an Analog Redial

The Analog Redial's line is an ordinary two-wire telephone line, so the job is to make the
phone behave like a two-wire phone. Do that in a small adapter between the phone and the board's
RJ12 jack. The line uses **pin 3 (ring)** and **pin 4 (tip)**; the other four pins are unused.

1. **Connect the line wires.** Join the phone's two line wires (A and B, or La and Lb) to **tip and
   ring**. This alone gives dial tone, speech and pulse dialling.
2. **Put the missing capacitor back.** Connect the **bell wire** through a capacitor to the *other*
   line wire from the one the phone's bell uses. In the UK arrangement the bell sits between the
   bell wire and A, so the capacitor goes from the bell wire to **B**. The bell and the capacitor
   then form a series path across the line.
3. **Check the result with a meter.** The bell and capacitor in series should read as an open
   circuit across tip and ring (the capacitor blocks DC). If you read a few thousand ohms, the
   bell is directly across the line and the board will think the phone is off-hook.

**Does the phone already have a capacitor?** Measure with the phone unplugged and the handset on
its hook. From the bell wire to the wire the bell connects to (A in the UK arrangement), a few
thousand ohms means the bell coil is there and **no capacitor is in the circuit**: you need to
add one. An open circuit means a capacitor (or something else) is already in series, and the
third wire is just a link, so wire it as the phone's own diagram says.

**The capacitor.** It must be **non-polarised** and rated for **at least 250 V**: the bell
sees the 48 V line plus ringing. A value of roughly **1 to 2 µF** is typical. A film capacitor
is the safe choice, and an easy one to buy: 1 µF polyester film capacitors rated 250 V DC
usually have leads 15 mm apart and a body about 18 mm long (for example the EPCOS B32522,
KEMET R60 and Würth 890273425007CS series: check the datasheet for the size of the one you pick). Ceramic capacitors rated
250 V mostly come in values well under 1 µF in small packages (the largest I found were about
220 nF), which is too small for a bell, so a film capacitor is the practical choice.

**The capacitor also sets how loud the bell is.** At the board's 20 Hz ring, a 1 µF capacitor has an
impedance of about 8,000 ohms and a 2 µF one about 4,000 ohms, which is more than the bell coil
itself. A bigger capacitor lets more ringing current through the bell, so if a bell rings weakly,
try a larger value before anything else.

If the phone doesn't have a bell wire at all, or its bell is already wired across the two
line wires through a capacitor, none of this applies: connect the two line wires.

## Getting it to ring well

- **How hard the board rings.** The line chip rings about **60 V AC** into a single phone, and
  still gives more than 40 V into three phones with electronic ringers. Old bells were built for
  75 to 90 V, so a heavy bell can ring weakly, and a bell with a 4,000 ohm coil (a UK plug-and-socket
  phone's bell) rings more weakly than a 1,000 ohm one.
- **The frequency matters most.** The board rings at 20 Hz by default. A bell is tuned to a frequency:
  Settings → Diagnostics → **Ring frequency test** steps through frequencies, and you save the
  one where the bell rings loudest. Phones from different countries and party lines can ring best at
  different frequencies.
- **The mechanics.** A clapper that doesn't swing freely, or gongs that are out of line, will ring
  weakly whatever the electronics do. See [A phone won't ring](troubleshooting.md#a-phone-wont-ring).
- **Answering while it rings.** The board detects a lifted handset by the line current, so lifting
  during ringing answers the call as normal.

## The rest of the phone

- **Pulse dialling** works as it does on any rotary phone. The board reads the pulses.
- **A carbon microphone** needs the line's DC current to work, which the board supplies (about 30 mA).
  Old carbon capsules are often noisy or faint, and replacing one with an electronic capsule
  is a common fix.
- **Acoustic shock.** Conversion guides for old phones recommend fitting a small rectifier unit
  across the earpiece, to protect the ear from sudden loud clicks.

## Sources

- [Converting old telephones to the UK plug and socket system](https://www.britishtelephones.com/pstconv1.htm) (British Telephones), a model-by-model wiring guide for UK and some other phones. It is about UK wiring, not Swiss.
- [UK plug and socket telephones (PST)](https://www.britishtelephones.com/pst1.htm), how the master socket, bell capacitor and extension sockets work.
- [Bell wire](https://support.aa.net.uk/Bell_wire) (Andrews & Arnold), why the bell wire exists and what happens without it.
- [TAE connector](https://en.wikipedia.org/wiki/TAE_connector) (Wikipedia), the German socket and its W pin.
- [A 1986 Swiss PTT telephone](https://public.beuth-hochschule.de/hamann/telefon/WoodKey.html), a hobbyist page with its plug wiring.
- The Silvertel AG1171 datasheet (section 3.3, Ringing), for the line chip's ringing voltage, loop current and ring-trip behaviour.
