# Scavenger hunt

Turn one phone, or several around the house, into a scavenger hunt. Each clue
is spoken by the phone. Players solve a clue, dial the answer and hear the next
one. A clue can also make another phone ring, so players have to work out where
that phone is and get there to answer it.

Everything is set up in the web interface under **Settings → Games →
Scavenger hunt**. No audio files to record: you type each clue, and the board
has your VoIP server speak it.

## What you need

- An Analog Redial board with the scavenger hunt in its firmware.
- **Text-to-speech on your VoIP provisioner**, which turns the typed clues into
  speech ([VoIP provisioner](https://github.com/InaccurateLabs/Analog-Redial/blob/main/server/voip-provisioner/README.md),
  installed with `--with-tts`), and the board set up with it on its **VOIP**
  tab.
- **For a hunt over several phones:** the other boards on the same network (or
  the second line of a two-line board), each with firmware that has the
  scavenger hunt. They don't need text-to-speech: they get the audio from the
  board the hunt is set up on.

## How a hunt works

A hunt is a list of clues. Each clue has four parts:

| Part | What it does |
|---|---|
| **The clue says** | The words the phone speaks. Up to 240 characters. |
| **Number to dial** (optional) | Dialling this number plays the clue. Usually it's the answer to the clue before. |
| **Dial it on** | Which phone the number works on: this phone, another phone on the network (listed by name), or any phone in the hunt. |
| **Then ring this phone** (optional) | After this clue plays, that phone rings, and whoever answers hears the **next** clue in the list. Pick it from the list of phones. |

So each clue is reached one of two ways: by **dialling its number**, or by
**the ring** that the clue before it sets off. A clue reached by a ring doesn't
need a number of its own. Give it one anyway if you like, as a fallback for
when nobody gets to the phone before it stops ringing.

**The first clue** usually uses **0** as its number. While the hunt is on,
dialling 0 plays the first clue instead of the operator message, so "pick up
and dial the operator" is all the instructions anyone needs.

### Settings

| Setting | What it does |
|---|---|
| **Hunt on** | The hunt's numbers only answer while this is ticked. Turning it on starts the hunt from the beginning. Turn it off afterwards and 0 is the operator again. |
| **Clues in order** | On (the default): a clue's number only works once the clue before it has been heard, so nobody can skip ahead by guessing. Clues already found can always be heard again. |
| **Start over after this many hours** | 24 by default. If nobody finds a new clue for this long, the hunt goes back to the start, ready for the next group. 0 means never. |
| **Seconds before a phone rings** | How long after a "ring" clue the other phone starts ringing: time for the players to set off. 30 by default. The phone then rings six times, 15 seconds apart, before it gives up. |
| **Offer a repeat** | On (the default): every clue ends with "To hear that again, dial 2." (the **repeat sentence**, which you can reword), and the phone then waits 5 seconds: dial 2 to hear the clue again, any other digit to dial as usual. Dial tone comes back if nothing is dialled. The sentence is part of each clue's audio, so it works on a phone that just rang with a clue, too. |
| **Number to hear the last clue again** | Optional. Dialling it plays the last clue heard on this phone again, any time during the hunt. Pick something easy to remember (737 spells REP), and tell the players. |
| **Wrong answer** | What a wrong number says while the hunt is on ("That's not it. Think again."). It also plays when a clue's number is dialled before its turn. Leave it blank for the usual wrong-number message. |

**The phone's other dial codes keep working** during a hunt: players can set a
timer, check the weather or call another phone between clues. Only 0 changes,
if the first clue uses it, and only while the hunt is on.

**Start over now** puts the hunt back at the first clue. **Found so far**
shows how far the players are. **Delete all clues** empties the hunt.

## A hunt on several phones

Set the whole hunt up on one phone, the main one. The others only need to be
switched on and on the same network: they appear by name in each clue's
**Dial it on** and **Then ring** lists.

1. For each clue, pick the phone its number is dialled on. "The garage phone,
   dial 1234" is **Number to dial** 1234, **Dial it on** garage.
2. Press **Send to the other phones** on the **Phones in this hunt** card. It
   lists every phone the clues name, and after a few seconds says how each one
   got on ("got it: 2 clues dialled there, 3 audio files fetched"). Press
   **Refresh** to see the latest.
3. After changing a clue, send again. The card says "Changed since it was last
   sent" until you do.

Each phone gets the whole hunt and the audio of the clues it plays. From then
on the phones share their progress: a clue found on one counts on all of them,
so **Clues in order** works across the house, and **Start over now** on any
phone starts them all over. Turning the hunt on or off on the main phone does
the same on the others, without sending again.

On the other phones the Games page shows the hunt read-only: which clues are
dialled there, which ones ring there, and a link to the main phone. **Leave
this hunt** makes a phone forget it. A phone that has clues of its own refuses
a hunt sent from another one: delete its clues first.

### The audio

Saving a clue has the server speak it straight away. The status line at the
top of the Games tab shows the progress, and each clue says "(no audio yet)"
until its audio is in. If the server was busy or unreachable, press
**Make missing audio** later. Only clues whose words changed are made again.

## Examples

### 1. A quiz chain on one phone

Players answer questions by dialling the answer. Everything happens on one
phone.

| Clue | Number to dial | Then ring | The clue says |
|---|---|---|---|
| 1 | 0 | | "This is the operator. Your first question: in what year did Elvis Presley die? Dial the year." |
| 2 | 1977 | | "Correct! Next: how many players does a soccer team have on the field?" |
| 3 | 11 | | "Right again. Last one: how many days are in a leap year?" |
| 4 | 366 | | "You did it! Your prize is in the freezer, behind the peas." |

**Choosing numbers.** A clue's number needs at least two digits (only the
first clue may be 0). It can't clash with the board's other dial codes or
start the same way as one: 21 is refused because of 211, and 88 because of
888. It can't start with 555, or with 9, which Bluetooth dial-out keeps. The
page says what's wrong when you save one that doesn't fit; reword the
question so the answer fits ("how many legs do two spiders have?" instead of
one spider).

### 2. Two phones: the garage rings

The last clue on the kitchen phone sends players to the garage, where the phone
rings with the next clue.

On the **kitchen** board:

| Clue | Number to dial | Dial it on | Then ring | The clue says |
|---|---|---|---|---|
| 1 | 0 | this phone | | "Operator here. To begin: how many legs do two spiders have?" |
| 2 | 16 | this phone | garage | "Good work. Now find the next phone. It lives where the car sleeps. Get there before it stops ringing!" |
| 3 | | | | "You made it to the garage. Look under the workbench for your next clue." |

After clue 2 plays, the kitchen board waits 30 seconds and asks the garage
board to ring. Whoever answers in the garage hears clue 3. The garage board
needs nothing set up for this: it fetches clue 3's audio from the kitchen
board when it's asked to ring.

To give slow runners a second chance, also give clue 3 a number, say 2468,
dialled on the garage phone, press **Send to the other phones**, and write
"dial 2468 if you missed the call" on a note by the garage phone.

### 3. The phone calls you back

One phone, but the next clue arrives as an incoming call.

| Clue | Number to dial | Dial it on | Then ring | The clue says |
|---|---|---|---|---|
| 1 | 0 | this phone | this phone | "Welcome, agent. Hang up and wait for my call." |
| 2 | | | | "This is headquarters. Your mission: find the red envelope. Then dial the number written inside it." |
| 3 | 5150 | this phone | | ... |

Here clue 1's **Then ring** is this phone itself. When a hunt clue rings the
phone it was dialled from, the phone waits
until the handset is put down, then rings after the delay. So "hang up and wait
for my call" works as you'd expect. Clue 2 is what plays when the player picks
up.

### 4. A hunt across the house

Several phones, and each answer is dialled where the clue sends the players.

| Clue | Number to dial | Dial it on | Then ring | The clue says |
|---|---|---|---|---|
| 1 | 0 | kitchen (this phone) | | "Your hunt begins. Go to the phone where the tools live, count the bicycles there, and dial the number of wheels." |
| 2 | 24 | garage | bedroom | "Twelve bikes, twenty-four wheels! Now run upstairs before the bedroom phone stops ringing." |
| 3 | | | | "Upstairs at last. The clock on the wall has stopped. Go to the living room phone and dial the time it shows, hours then minutes, 24-hour style." |
| 4 | 1430 | living room | | "Half past two! The treasure is behind the sofa." |

All the clues are typed in on the kitchen board, then **Send to the other
phones** gives the garage, bedroom and living room phones their part: 24
works only on the garage phone, 1430 only in the living room. Players can't
skip ahead: with **Clues in order** on, 1430 says "try again" until someone
has heard clue 3 upstairs.

### 5. For younger players

No answers to work out: every clue ends with "dial 1 for the next clue", and
the hunt is in the places the clues describe.

| Clue | Number to dial | Then ring | The clue says |
|---|---|---|---|
| 1 | 0 | | "Hello! Go and look inside the washing machine. Then come back and dial 1-1." |
| 2 | 11 | | "Well done! Now look under the big chair, then dial 2-2." |
| 3 | 22 | | "Brilliant! Your surprise is in the bath." |

Numbers need at least two digits (only the first clue may be 0), and with
**Clues in order** on, dialling 22 early just says "try again".

## Tips

- **Test it first.** Set it up, then play through on the phone before the
  players arrive. **Start over now** afterwards.
- **Rings and the delay.** A phone that's already off the hook when its ring
  is due doesn't ring: if someone is holding its handset with dial tone, they
  hear the clue straight away. If they're in a call, the ring waits until they
  hang up.
- **Quiet hours** don't silence hunt rings: turn the hunt off if one could
  ring at night.
- **Several phones:** send the hunt again after every change, and check the
  **Phones in this hunt** card says "got it" for each one before the players
  start.
- **When it's over,** untick **Hunt on**. The clues stay for next time.
