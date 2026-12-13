# Scavenger hunt

Turn one phone, or several around the house, into a scavenger hunt. The phone
speaks each clue. Players solve it, dial the answer and hear the next one. A
step can also make a phone ring, so players have to work out where that phone
is and get there to answer it.

> **Beta.** The scavenger hunt is new and still changing: try your hunt
> before the players arrive.

Everything is set up in the web interface under **Settings → Scavenger hunt**.
No audio files to record: you type what the phone says, and the board has your
VoIP server (or a script on your computer) speak it.

## What you need

- An Analog Redial board with the scavenger hunt in its firmware.
- **Text-to-speech**, which turns the typed text into speech: either your
  [VoIP provisioner](https://github.com/InaccurateLabs/Analog-Redial/blob/main/server/voip-provisioner/README.md)
  installed with `--with-tts` and the board set up with it on its **VOIP** tab,
  or the script on your computer described under [The audio](#the-audio).
- **For a hunt over several phones:** the other boards on the same network (or
  the second line of a two-line board), each with firmware that has the
  scavenger hunt. They don't need text-to-speech: they get the audio from the
  board the hunt is set up on.

## How a hunt works

A hunt is a list of steps. A step is one thing a phone says: a question, a
"correct, now go to the next phone", or the ending. Each step has these parts:

| Part | What it does |
|---|---|
| **Ring a phone first** (optional, not on step 1) | The step comes as a call: that phone rings, and whoever answers hears the step. |
| **Wait** | How long after the step before finished the phone rings: seconds or minutes (30 seconds, 0.5 minutes, 5 minutes), up to an hour. 0 rings at once. Blank uses the hunt's usual wait (below). |
| **Rings up to** | How many times the phone rings (15 seconds apart) if nobody answers: 1 to 5, 3 by default. |
| **What the phone says** | Up to 240 characters. |
| **Answer** (optional) | The number the players dial next, usually the answer to the question. |
| **Dial it on** | Which phone the answer works on: the phone the step is heard on (the default), this phone, another phone on the network (listed by name), or any phone in the hunt. |

How the steps follow each other:

- **Step 1** starts when someone dials its **Number to start** on the phone
  picked beside it. Use **0**: while the hunt is on, dialling 0 plays step 1
  instead of the operator message, so "pick up and dial the operator" is all
  the instructions anyone needs.
- **A step with an answer** is finished when the answer is dialled. The next
  step plays straight away on that phone, or, if the next step rings, its phone
  rings after the wait (the phone the answer was dialled on gives a short
  tone).
- **A step without an answer** is finished as soon as it has been spoken. The
  next step should ring: "Good job, I'll call you soon", then the garage phone
  rings.
- **The last step** is the one nothing follows: "You did it!"

A step's title on the page says how it arrives and where its answer is
dialled, and warns when a step can't be reached.

**Saving.** All the steps are one form: **Save all** at the bottom saves every
step you changed. **Move up**, **Move down** and **Delete** save your other
edits first. To add a step, fill in the empty box at the end and save. If a
step can't be saved, it keeps what you typed and says why in its own box; the
other steps are saved.

### Settings

| Setting | What it does |
|---|---|
| **Hunt on** | The hunt's numbers only answer while this is ticked. Turning it on starts the hunt from the beginning. Turn it off afterwards and 0 is the operator again. |
| **Clues in order** | On (the default): a step's answer only works once that step has been reached, so nobody can skip ahead by guessing. |
| **Start over after this many hours** | 24 by default. If nobody finds a new step for this long, the hunt goes back to the start, ready for the next group. 0 means never. |
| **Usual wait before a phone rings** | How long after the step before a ringing step's phone starts ringing, unless the step sets its own wait: time for the players to set off. 30 seconds by default. |
| **Offer a repeat** | On (the default): every step that has an answer ends with "To hear that again, dial 2." (the **repeat sentence**, which you can reword), and the phone then waits 5 seconds: dial 2 to hear it again, any other digit to dial as usual. Dial tone comes back if nothing is dialled. It works on a phone that just rang, too. |
| **Number to hear the last clue again** | Optional. Dialling it plays the last step heard on this phone again, any time during the hunt. Pick something easy to remember (737 spells REP), and tell the players. |
| **Wrong answer** | What a wrong number says while the hunt is on ("That's not it. Think again."). It also plays when an answer is dialled before its step has been reached. Leave it blank for the usual wrong-number message. |

**The phone's other dial codes keep working** during a hunt: players can set a
timer, check the weather or call another phone between clues. Only 0 changes,
if the hunt starts with it, and only while the hunt is on.

**Start over now** puts the hunt back at the first step. **Found so far**
shows how far the players are. **Delete all clues** empties the hunt.

## A hunt on several phones

Set the whole hunt up on one phone, the main one. The others only need to be
switched on and on the same network: they appear by name in each step's
**Ring a phone first** and **Dial it on** lists.

1. Send the players to another phone with a step that rings it, or with an
   answer dialled on it: "Go to the garage phone and dial 1234" is **Answer**
   1234, **Dial it on** garage.
2. Make the audio (see below), so there is something to send.
3. Press **Send to the other phones** on the **Phones in this hunt** card. It
   lists every phone the steps name, and after a few seconds says how each one
   got on ("got it: 2 clues dialled there, 3 audio files fetched"). Press
   **Refresh** to see the latest.
4. After changing a step or its audio, send again. The card says "Changed
   since it was last sent" until you do.

Each phone gets the whole hunt and the audio of the steps that start there. From
then on the phones share their progress: a step found on one counts on all of
them, so **Clues in order** works across the house, and **Start over now** on
any phone starts them all over. Turning the hunt on or off on the main phone
does the same on the others, without sending again.

On the other phones the Scavenger hunt page shows the hunt read-only: which
steps are dialled there, which ones ring there, and a link to the main phone.
**Leave this hunt** makes a phone forget it. A phone that has steps of its own
refuses a hunt sent from another one: delete its steps first.

### The audio

Saving has the VoIP server speak the new text straight away. The status line
at the top of the Scavenger hunt page shows the progress, and a step says
"(no audio yet)" until its audio is in. If the
server was busy or unreachable, press **Make missing audio** later. Only text
that changed is made again.

**No server?** The page's **Make the audio on your computer** card shows a
ready-to-paste command, `python3 firmware/bringup/gen_prompt.py --sync <phone address>`,
which makes the missing clips on a laptop (the open Kokoro voice, set up by the
script the first time) and uploads them to the phone. It works on macOS, Linux
and Windows, and also makes the phone's spoken prompts. Add
`--only hunt_3.wav` for one step, or `--all` to make every clip again.

## Examples

### 1. A quiz chain on one phone

Players answer questions by dialling the answer. Everything happens on one
phone. **Number to start**: 0.

| Step | What the phone says | Answer |
|---|---|---|
| 1 | "This is the operator. Your first question: in what year did Elvis Presley die? Dial the year." | 1977 |
| 2 | "Correct! Next: how many players does a soccer team have on the field?" | 11 |
| 3 | "Right again. Last one: how many days are in a leap year?" | 366 |
| 4 | "You did it! Your prize is in the freezer, behind the peas." | |

**Choosing numbers.** An answer needs at least two digits (only the start
number may be 0). It can't be the same as one of the board's other dial
codes, and it can't start with 555, with 9 (Bluetooth dial-out keeps it), or
with the timer and alarm codes 846 and 256, which read the digits dialled
after them. It may start the same way as another code: 12 works alongside
the weather's 1212. When the digits dialled so far already make a complete
number but a longer one starts the same way, the phone waits 4 seconds for
more digits before playing the shorter one (Settings → Phone → **Pause that
ends a number**, 2 to 10 seconds). On a touch-tone phone, # after
the number plays it at once. The page says what's wrong when you save a
number that doesn't fit.

### 2. Two phones: the garage rings

The kitchen phone sends the players to the garage, where the phone rings with
the next question. Set up on the **kitchen** board, **Number to start** 0:

| Step | Ring first | What the phone says | Answer, dialled on |
|---|---|---|---|
| 1 | | "Operator here. To begin: how many legs do two spiders have?" | 16, the phone it's heard on |
| 2 | | "Good work. Now find the next phone. It lives where the car sleeps. Get there before it stops ringing!" | |
| 3 | garage, 30 seconds | "You made it to the garage. There's an old licence plate on the wall: dial the year on it." | 1985, the phone it's heard on |
| 4 | | "That's the one! Your prize is in the glovebox." | |

Step 2 has no answer, so once it has been spoken the garage phone rings after
step 3's wait. Whoever answers hears step 3; dialling 1985 there plays step 4.
Press **Send to the other phones** once the steps and their audio are ready,
so the garage phone knows 1985.

### 3. The phone calls you back

One phone, but the next question arrives as an incoming call.

| Step | Ring first | What the phone says | Answer |
|---|---|---|---|
| 1 | | "Welcome, agent. Hang up and wait for my call." | |
| 2 | this phone, 10 seconds | "This is headquarters. Your mission: find the red envelope. Then dial the number written inside it." | 5150 |
| 3 | | "Mission accomplished." | |

A step that rings the phone it was set off from waits until the handset is put
down, then rings after the wait. So "hang up and wait for my call" works as
you'd expect.

### 4. A hunt across the house

Several phones, and each answer is dialled where the clue sends the players.
Set up on the kitchen board, **Number to start** 0 on the kitchen phone.

| Step | Ring first | What the phone says | Answer, dialled on |
|---|---|---|---|
| 1 | | "Your hunt begins. Go to the phone where the tools live, count the bicycles there, and dial the number of wheels." | 24, garage |
| 2 | | "Twelve bikes, twenty-four wheels! Now run upstairs before the bedroom phone stops ringing." | |
| 3 | bedroom, 20 seconds | "Upstairs at last. The clock on the wall has stopped. Go to the living room phone and dial the time it shows, hours then minutes, 24-hour style." | 1430, living room |
| 4 | | "Half past two! The treasure is behind the sofa." | |

**Send to the other phones** gives the garage, bedroom and living room phones
their part: 24 works only on the garage phone, 1430 only in the living room.
Players can't skip ahead: with **Clues in order** on, 1430 says "try again"
until the bedroom phone has rung.

### 5. For younger players

No answers to work out: every step ends with "dial ... for the next clue",
and the hunt is in the places the clues describe.

| Step | What the phone says | Answer |
|---|---|---|
| 1 | "Hello! Go and look inside the washing machine. Then come back and dial 1-1." | 11 |
| 2 | "Well done! Now look under the big chair, then dial 2-2." | 22 |
| 3 | "Brilliant! Your surprise is in the bath." | |

Answers need at least two digits, and with **Clues in order** on, dialling 22
early just says "try again".

## Tips

- **Test it first.** Set it up, then play through on the phone before the
  players arrive. **Start over now** afterwards.
- **Rings and the wait.** A phone that's already off the hook when its ring
  is due doesn't ring: if someone is holding its handset with dial tone, they
  hear the step straight away. If they're in a call, the ring waits until
  they hang up.
- **Quiet hours** don't silence hunt rings: turn the hunt off if one could
  ring at night.
- **Several phones:** send the hunt again after every change, and check the
  **Phones in this hunt** card says "got it" for each one before the players
  start.
- **When it's over,** untick **Hunt on**. The steps stay for next time.
