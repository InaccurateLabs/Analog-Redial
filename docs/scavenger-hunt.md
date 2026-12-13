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

A hunt is a list of steps, and everything in a step happens on one phone:

| Part | What it does |
|---|---|
| **Phone** | The phone this step happens on: this phone, or another phone on the network (listed by name). |
| **Starts by ringing it** (not on step 1) | The phone rings, and whoever answers hears the step. **Wait**: how long after the step before is done (seconds or minutes, up to an hour; blank means 30 seconds). **Rings up to**: how many times it rings, 15 seconds apart, if nobody answers (1 to 5, 3 by default). |
| **Starts right after the step before, in the same call** (not on step 1) | No ring and no number: as soon as the step before is done, the phone goes straight on to this one. Only for a step on the same phone as the one before. |
| **Starts by dialling** | Dialling this number on the phone plays the step. Step 1 always starts this way; use **0** and "pick up and dial the operator" is all the instructions anyone needs. |
| **It says** | Up to 240 characters. |
| **It's a question** (optional) | The phone waits for the **Answer** in the same call. A wrong answer hears the wrong-answer message, then the question again. The right one hears **When right** ("Correct." if you leave it blank), and the step is done. |

A step that isn't a question is a **clue**: it's done once it has been spoken,
and the players go and do what it says.

**What happens next.** When a step is done for the first time, the next step
can start. If it starts by ringing, its phone rings after its wait. If it
starts right after, it plays straight away in the same call. If it starts by
dialling, its number works from then on (and says "try again" before that,
with **Clues in order** on). A clue that another step follows in the same call
doesn't end with the repeat sentence.

**Hanging up before answering** leaves the question unanswered: dialling its
number again asks it again, and a step that rang rings again after its wait.
In a run of steps that follow one another in the same call, the run's number
(or its ring) picks up at the step where the players hung up.

A step's title on the page sums it up ("Step 3: maxphone rings, a question
(answer 1000)").

**Saving.** All the steps are one form: **Save all** at the bottom saves every
step you changed. **Move up**, **Move down** and **Delete** save your other
edits first. To add a step, fill in the empty box at the end and save. If a
step can't be saved, it keeps what you typed and says why in its own box; the
other steps are saved.

### Settings

**Hunt on**, at the top of the page, switches the whole hunt on or off at
once. The hunt's numbers only answer while it's on, and turning it on starts
the hunt from the first step. Turn it off afterwards and 0 is the operator
again.

| Setting | What it does |
|---|---|
| **Clues in order** | On (the default): a step's number only works once the step before it is done, so nobody can skip ahead by guessing. Steps already done can always be heard again. |
| **Start over after this many hours** | 24 by default. If nobody finds a new step for this long, the hunt goes back to the start, ready for the next group. 0 means never. |
| **Offer a repeat** | On (the default): every clue ends with "To hear that again, dial 2." (the **repeat sentence**, which you can reword), and the phone then waits 5 seconds: dial 2 to hear it again, any other digit to dial as usual. Dial tone comes back if nothing is dialled. It works on a phone that just rang, too. |
| **Number to hear the last clue again** | Optional. Dialling it plays the last step heard on this phone again, any time during the hunt. Pick something easy to remember (737 spells REP), and tell the players. |
| **Wrong answer** | What a wrong answer to a question says ("That's not it. Think again."), before the question is asked again. It also plays for a wrong number while the hunt is on, and for a step's number dialled before its turn. Leave it blank: a wrong answer just hears the question again, and a wrong number gets the usual message. |

**The phone's other dial codes keep working** during a hunt: players can set a
timer, check the weather or call another phone between clues. Only 0 changes,
if step 1 starts with it, and only while the hunt is on.

**Start over now** puts the hunt back at the first step. **Found so far**
shows how far the players are. **Delete all clues** empties the hunt.

## A hunt on several phones

Set the whole hunt up on one phone, the main one. The others only need to be
switched on and on the same network: they appear by name in each step's
**Phone** list.

1. Pick each step's phone. "Go to the garage phone and dial 1234" is a step
   whose **Phone** is garage, starting by dialling 1234.
2. Make the audio (see below), so there is something to send.
3. Press **Send to the other phones** on the **Phones in this hunt** card. It
   lists every phone the steps name, and after a few seconds says how each one
   got on ("got it: 2 clues dialled there, 3 audio files fetched"). Press
   **Refresh** to see the latest.
4. After changing a step or its audio, send again. The card says "Changed
   since it was last sent" until you do.

Each phone gets the whole hunt and the audio of its own steps. From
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
"(no audio yet)" until its audio (and its "When right") is in. If the
server was busy or unreachable, press **Make missing audio** later. Only text
that changed is made again.

**No server?** The page's **Make the audio on your computer** card shows a
ready-to-paste command, `python3 firmware/bringup/gen_prompt.py --sync <phone address>`,
which makes the missing clips on a laptop (the open Kokoro voice, set up by the
script the first time) and uploads them to the phone. It works on macOS, Linux
and Windows, and also makes the phone's spoken prompts. Add
`--only hunt_3.wav` for one step (`hunt_3c.wav` is its "When right"), or
`--all` to make every clip again.

## Examples

### 1. A quiz on one phone

All on this phone. Step 1 starts by dialling 0.

| Step | Starts by | It says | Question: answer / when right |
|---|---|---|---|
| 1 | dialling 0 | "This is the operator. In what year did Elvis Presley die? Dial the year." | 1977 / "Correct!" |
| 2 | right after step 1 | "Next: how many players does a soccer team have on the field?" | 11 / "Right again." |
| 3 | right after step 2 | "You did it! Your prize is in the freezer, behind the peas." | |

One call runs through the whole quiz. Hanging up halfway is fine: dialling 0
again carries on with the question that wasn't answered.

**Choosing numbers.** A step's number needs at least two digits (only 0 may be
shorter). It can't be the same as one of the board's other dial codes, and it
can't start with 555, with 9 (Bluetooth dial-out keeps it), or with the timer
and alarm codes 846 and 256, which read the digits dialled after them. It may
start the same way as another code: 12 works alongside the weather's 1212.
When the digits dialled so far already make a complete number but a longer one
starts the same way, the phone waits 4 seconds for more digits before playing
the shorter one (Settings → Phone → **Pause that ends a number**, 2 to 10
seconds). On a touch-tone phone, # after the number plays it at once. Answers
to questions are any digits: they're heard in the call, not dialled from dial
tone.

### 2. Two phones: the garage rings

Set up on the **kitchen** board:

| Step | Phone | Starts by | It says | Question |
|---|---|---|---|---|
| 1 | kitchen | dialling 0 | "Operator here. How many legs do two spiders have?" | 16 / "Good work. Now find the next phone, where the car sleeps. Get there before it stops ringing!" |
| 2 | garage | ringing, 30 seconds | "You made it. There's an old licence plate on the wall: dial the year on it." | 1985 / "That's the one! Your prize is in the glovebox." |

After the right answer in the kitchen, the garage phone rings 30 seconds
later. Press **Send to the other phones** once the steps and their audio are
ready, so the garage phone has its step.

### 3. The phone calls you back

| Step | Phone | Starts by | It says | Question |
|---|---|---|---|---|
| 1 | this phone | dialling 0 | "Welcome, agent. Hang up and wait for my call." | |
| 2 | this phone | ringing, 10 seconds | "This is headquarters. Find the red envelope and dial the number inside it." | 5150 / "Mission accomplished." |

Step 1 is a clue, so it's done once spoken; step 2 rings the same phone. A
phone that rings while its handset is still up waits until it's put down, then
rings after the wait, so "hang up and wait for my call" works as you'd expect.

### 4. A hunt across the house

Set up on the kitchen board.

| Step | Phone | Starts by | It says | Question |
|---|---|---|---|---|
| 1 | kitchen | dialling 0 | "Your hunt begins. Go to the phone where the tools live and dial 24." | |
| 2 | garage | dialling 24 | "Count the bicycles in here. How many wheels do they have?" | 24 / "Right! Now run upstairs before the bedroom phone stops ringing." |
| 3 | bedroom | ringing, 20 seconds | "The clock on the wall has stopped. Go to the living room phone and dial the time it shows, hours then minutes." | |
| 4 | living room | dialling 1430 | "Half past two! The treasure is behind the sofa." | |

**Send to the other phones** gives the garage, bedroom and living room phones
their steps. With **Clues in order** on, 1430 says "try again" until the
bedroom phone has rung.

### 5. For younger players

No questions: every clue says where to look and what to dial next.

| Step | Starts by | It says |
|---|---|---|
| 1 | dialling 0 | "Hello! Go and look inside the washing machine. Then come back and dial 1-1." |
| 2 | dialling 11 | "Well done! Now look under the big chair, then dial 2-2." |
| 3 | dialling 22 | "Brilliant! Your surprise is in the bath." |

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
