# AI phone: a voice assistant on the home server, reached by dialing a code

Dial a code on an Analog Redial phone and talk to a language model that runs on your own server: no cloud, no
API credits, and the call never leaves your network. Plan and reasoning: [archive/LOCAL_AI_PHONE.md](../../archive/LOCAL_AI_PHONE.md).

**Status (2026-12-24).** Built and tested end to end with a simulated phone: the models and speech services, the
agent (running as a container), the Asterisk files, and the board's new "local call targets" setting. **Not yet
tried on a real phone:** Asterisk needs its one-time install (needs root), and the new firmware hasn't been loaded
on a board. Home Assistant's house control is written and tested against a fake server, and waits for an access token.

## How a call works

```
 analog phone ─ Analog Redial board ──SIP/RTP (G.711, LAN only)──► Asterisk on the home server (extension 4000)
   dial code 275                                                        │ AudioSocket (8 kHz audio + key presses)
   "local call target"                                                  ▼
                                                                   the agent (a container, port 9100)
   speech to text ◄── what you said ──┤                                │
   (faster-whisper)                   │    language model (Ollama) ◄───┤  one persona per extension
                                      │         │                      │  (system prompt, voice, model)
   text to speech  ◄── what to say ───┘         └─ house commands ─────┘  to Home Assistant (optional)
   (Kokoro, in the agent)
```

Per turn: the agent listens until you stop talking (0.7 s of quiet), turns the audio into text, gives the text to the
model with the persona's instructions, and speaks the reply sentence by sentence as the model writes it, so the first
sentence plays while the rest is still being written. If you start talking while it speaks, it stops after about
0.4 s and listens. `#` hangs up, `*` starts the conversation over, ten minutes ends the call, and a second caller
while one call is going hears "I'm on another call right now". The board needs nothing special: to it, the agent is
a phone number it calls directly.

**Chatbot or commands?** Both, decided by the persona. Most personas only chat (the text goes to the model). A
persona with `house_control = true` first passes the text to Home Assistant's own conversation engine, which matches
"turn off the kitchen light" to your devices, acts and answers; anything it doesn't understand goes to the model.
Only Home Assistant knows your devices, so house control exists only where Home Assistant is set up and the agent has a
token. Mabel, for instance, has it off.

## What runs where

All on the home server, in Docker, each service reachable from that machine only (loopback), following the server's
`~/docker/<project>/` layout.

| Service | Folder (on the server) | Address | Notes |
|---|---|---|---|
| Ollama (language models) | `~/docker/ollama/` | `127.0.0.1:11434` | GPU, shared with other services; one model loaded, one request at a time |
| Speech to text | `~/docker/ai-phone/stt/` | `127.0.0.1:8190` | faster-whisper on the CPU, OpenAI-style `/v1/audio/transcriptions` |
| The agent | `~/docker/ai-phone/agent/` | `127.0.0.1:9100` (Assistant), `9101` (Mabel) | Kokoro text to speech runs inside it, on the CPU |
| Asterisk | the server's own install | UDP 5060 | Receives the board's call and hands it to the agent ([install](#asterisk-one-time-needs-root)) |

The compose files are in this folder (`ollama/`, `stt/`, `agent/`); copy each to `~/docker/<name>/` and run
`docker compose up -d` (the agent: `docker compose up -d --build`).

## Set it up

Short version: `./setup.sh` in this folder does everything below except Asterisk; the step-by-step guide for
newcomers is [docs/ai-phone.md](../../docs/ai-phone.md).

Needs Docker with the NVIDIA container runtime (for the GPU) and Docker Compose.

```sh
mkdir -p ~/docker/ollama/models && cp server/ai-phone/ollama/* ~/docker/ollama/
cd ~/docker/ollama && docker compose up -d && ./pull-models.sh      # the models are 2-5 GB each

mkdir -p ~/docker/ai-phone/stt/hf-cache && cp server/ai-phone/stt/docker-compose.yml ~/docker/ai-phone/stt/
cd ~/docker/ai-phone/stt && docker compose up -d
for m in base.en small.en; do curl -X POST http://127.0.0.1:8190/v1/models/Systran/faster-whisper-$m; done

mkdir -p ~/docker/ai-phone/agent/models ~/docker/ai-phone/agent/secrets && cp -r server/ai-phone/agent/* ~/docker/ai-phone/agent/
cp kokoro-v1.0.onnx voices-v1.0.bin ~/docker/ai-phone/agent/models/   # Kokoro's model files (see firmware/bringup/gen_prompt.py)
cd ~/docker/ai-phone/agent && docker compose up -d --build
```

Create `hf-cache` yourself, as the user that runs Docker: if Docker creates it, it belongs to root and the model
download fails with a server error. Ports 8000, 8001 and 9000 were already in use on this server, hence 8190 and 9100.

**Keeping it up to date:**

```sh
cd ~/docker/ollama && docker compose pull && docker compose up -d        # Ollama itself
docker exec ollama ollama pull qwen3:8b                                    # a model, to its newest version
cd ~/docker/ai-phone/stt && docker compose pull && docker compose up -d   # speech to text
cd ~/docker/ai-phone/agent && docker compose up -d --build                 # the agent, after changing its code or personas
docker logs -f ai-phone-agent                                              # what it is doing (no transcripts)
```

## Personas

A persona is a TOML file in `agent/personas/`: a system prompt, a voice, a model, and a few limits. Each one has its
own port, and its own Asterisk extension sends calls there, so the extension dialed decides who answers. Shipped:
**Assistant** (port 9100, extension 4000, house control on) and **Mabel**, a 1925 switchboard operator (port 9101,
extension 4001, house control off). Edit a file and `docker compose up -d --build` to change it.

```toml
name = "Mabel"
port = 9101               # the AudioSocket port Asterisk sends this extension's calls to
voice = "bf_emma"         # any Kokoro voice: af_*, am_*, bf_*, bm_*
model = "qwen3:8b"
house_control = false
greeting = "Number, please?"
max_minutes = 10
endpoint_ms = 800         # how long a pause means "your turn" (default 700)
prompt = """You are Mabel, a switchboard operator in 1925. ..."""
```

The agent adds the telephone rules to every prompt (short spoken answers, no lists or markdown, say it again if you
didn't understand). To add a persona: a new file, a new port, and a new extension in the Asterisk file.

## Asterisk (one time, needs root)

Asterisk 22 on this server already has the AudioSocket modules. `asterisk/install.sh` adds a LAN-only endpoint
(recognized by the boards' address, G.711 u-law only) and one extension per persona, as two separate files with one
`#include` line in each of `pjsip.conf` and `extensions.conf` (it keeps `.bak` copies and `--remove` undoes it):

```sh
sudo server/ai-phone/asterisk/install.sh 192.168.1.0/24      # the address or subnet your boards are on
```

It prints the existing address-matched endpoints first so you can check nothing overlaps. It has been run on the home server. To change a persona's extension or port, edit `ai-phone-extensions.conf` here and
run the installer again.

## On the board: local call targets

New firmware (Settings → VOIP → **Local call targets**): up to four rows, each a name, the server's address (an IP
address, or a name such as `server.local`), a port (default 5060), the extension to ask for, and a dial code.
Suggested: address of this server, extension `4000`, dial code `275` ("ASK" on the keypad); and `4001` / `276` for Mabel.
Dialing the code places a direct call, with no registration and no VoIP server, like a board-to-board call, and a
rotary dial or keypad works during it (digits reach the agent as key presses: `#` hangs up). The line needs a
board-to-board number (boards choose one themselves). The codes can't start with 9 or 555 and can't clash with other
codes; the page says what clashes. The calls count as calls for the payphone coin rule.

Until the new firmware is on a board, one board can be pointed at this server's Asterisk in its SIP server setting for
a first test, which only needs the endpoint's address match to include that board.

## Home Assistant

House control: the agent sends the caller's words to Home Assistant's conversation API, which understands commands
for the devices you have exposed to Assist. The agent needs a **long-lived access token**: Home Assistant → your
profile (bottom left) → Security → Long-lived access tokens → Create. Save it where only you can read it, then point
`token_file` in `agent.toml` at it:

```sh
install -m 600 /dev/null ~/docker/ai-phone/agent/secrets/ha_token && nano ~/docker/ai-phone/agent/secrets/ha_token
# in agent.toml:  token_file = "/secrets/ha_token"      then: docker compose up -d --build
```

The token never goes in this repository. With no token, house control is simply off. (Separately, Home Assistant can
use the same Ollama server for its own Assist chat: Settings → Devices & services → Ollama → Add conversation agent.
Set **Keep alive** to 300 seconds there: its default is to keep the model in GPU memory forever. Context window 4096,
"Think before responding" off.)

## Sharing the GPU

Ollama has no priority setting, and the GPU shares its time between programs rather than ranking them. So the model
is kept small and short-lived, set in `ollama/docker-compose.yml`:

| Setting | Value | Why |
|---|---|---|
| `OLLAMA_MAX_LOADED_MODELS` | 1 | one model in GPU memory at a time |
| `OLLAMA_NUM_PARALLEL` | 1 | one request at a time (one call at a time) |
| `OLLAMA_CONTEXT_LENGTH` | 4096 | a phone conversation is short; a long context costs GPU memory |
| `OLLAMA_KEEP_ALIVE` | 5m | the model leaves the GPU 5 minutes after the last call |

The agent starts loading the model as soon as a call connects and plays the greeting meanwhile, so only the very
first question after a long idle can be slow (up to a few seconds more; the model loads from disk). Speech to text and
text to speech run on the CPU, which has room. If another service is busy on the GPU during a call, the replies are
slower; it shouldn't slow that service.

## How fast it is

Measured 2026-12-24 on the home server (12-core Ryzen, Quadro RTX 4000 8 GB shared) with `agent/tools/call_sim.py`,
a stand-in for Asterisk that speaks to the agent and times the reply. Six questions in one call, `qwen3:8b`, warm
(the numbers are from the end of the caller's speech to the first audio of the reply):

| | Time |
|---|---|
| Fastest / slowest | 1.7 s / 2.9 s |
| **Median** | **2.0 s** |
| Parts, typical | wait for you to stop 0.7, speech to text 0.3-0.7, model's first sentence 0.2-0.6, voice's first sentence 0.5-1.0 |
| Talking over the agent | it stops 0.36 s after the caller starts |
| First question after the model was idle | up to about 4.6 s (it was still loading) |

The test speech is clean synthetic speech sent straight to the agent; a real handset and phone line will be noisier,
and real calls add the board's and Asterisk's small delays. Individual models (`bench/llm_bench.py`, cold start and
four questions each, 4096 tokens of context):

| Model | On the GPU | Speed | First sentence (median) | Load from unloaded |
|---|---|---|---|---|
| `qwen3:4b-instruct` | 3.2 GB | 99 tokens/s | 0.11 s | 1.3 s |
| `llama3.2:3b` | 2.6 GB | 127 tokens/s | 0.28 s | 2.9 s |
| `gemma3:4b` | 2.9 GB | 89 tokens/s | 0.17 s | 15.6 s |
| `llama3.1:8b` | 5.6 GB, 14% on the CPU | 46 tokens/s | 0.52 s | 5.0 s |
| `qwen3:8b` | 6.0 GB, 18% on the CPU | 36 tokens/s | 0.50 s | 15.8 s |

The first load of a model after it was downloaded took 29 s (the disk was busy), so "load from unloaded" is 1-30 s
depending on whether the file is in the disk cache. Speech is about 4 tokens a second, so even the 8B models are far
faster than needed: the model is not the slow part of a call.

**Quality.** With the "Mabel" test persona all of `qwen3:4b-instruct`, `gemma3:4b`, `llama3.1:8b` and `qwen3:8b` stayed in
character and short, for example "My stars, dear, I've never heard of a 'smartphone' before. Is it a kind of telephone
that can do many things?" Facts were fine on easy questions. The personas use `qwen3:8b` (being tried; the 4B is
about half a second faster and uses half the GPU memory: change `model` in a persona file). `qwen3:8b` fills most of
the free GPU memory while loaded (6.7 GB of 8 GB with the other services); if Immich's machine learning starts
failing during a call, use the 4B. `gemma3` can't call tools in Ollama, as far as I know. `bench/persona_test.py`
reruns the comparison.

## Testing without a phone

```sh
python3 agent/tools/call_sim.py --port 9100 --script "wait|say:What is the capital of France?|wait|dtmf:#"
python3 agent/tools/call_sim.py --port 9100 --script "wait|ask:Tell me a long story.|barge:3:Stop. What is two plus two?|dtmf:#"
python3 -m unittest discover agent/tests        # the pure parts: voice detection, sentence splitting, framing, personas, Home Assistant
```

`call_sim.py` plays Asterisk: it connects over AudioSocket, speaks (with the text-to-speech service), listens, presses
keys, and prints the delays; the replies are saved as WAV files. Run it on the server (it uses the existing
`redial-tts` service for the caller's voice).

## What's left

1. **Run `asterisk/install.sh`** (root), then load the new firmware on a board, add the target and dial 275.
2. **Home Assistant token** for house control; then try "turn on the porch light" on the Assistant extension.
3. Tuning with a real phone: the voice-detection levels (`agent/vad.py`) and the interruption threshold are set for
   a quiet digital line; an analog handset's noise and echo may need them adjusted.
4. Later: other voices (Kokoro has many; Ollama's own speech models, Phonon, run on Apple Silicon Macs only for now),
   caller memory, a switchboard persona that connects you to the others, speech-to-text on the GPU.

## Files

| Path | What |
|---|---|
| `agent/` | the agent: `agent.py` (calls), `audiosocket.py`, `vad.py`, `text.py` (sentence splitting), `stt.py`, `llm.py`, `tts.py`, `ha.py`, `persona.py`; `agent.toml`, `personas/`, `Dockerfile`, `docker-compose.yml`; `tests/`, `tools/call_sim.py` |
| `asterisk/` | `ai-phone-pjsip.conf`, `ai-phone-extensions.conf`, `install.sh` |
| `ollama/` | Ollama container (GPU, loopback only, the settings above) and `pull-models.sh` |
| `stt/` | speech-to-text container |
| `bench/` | `llm_bench.py` (cold start and speed of a model) and `persona_test.py` (a persona against general questions) |
