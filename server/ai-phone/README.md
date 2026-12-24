# AI phone: a voice assistant on the home server, reached by dialing a code

Dial a code on an Analog Redial phone and talk to a language model that runs on your own server: no cloud, no
API credits, and the call never leaves your network. Plan and reasoning: [archive/LOCAL_AI_PHONE.md](../../archive/LOCAL_AI_PHONE.md).

**Status (2026-12-24).** The language model, speech-to-text and text-to-speech services are installed and measured.
The agent that ties them to a phone call, the Asterisk extension that feeds it, the board's "local call target"
setting and the Home Assistant link are **not built yet** (see [What's left](#whats-left)).

## How a call works

```
 analog phone ─ Analog Redial board ──SIP/RTP (G.711, LAN only)──► Asterisk on the home server
                                                                        │ AudioSocket (8 kHz audio + key presses)
                                                                        ▼
                                                                   the agent (to be written)
   speech to text ◄── what you said ──┤                                │
   (faster-whisper)                   │   language model (Ollama) ◄────┤  one persona per extension
                                      │        │                       │  (system prompt, voice)
   text to speech  ◄── what to say ───┘        └─ asks Home Assistant ─┘  for house commands (optional)
   (Kokoro)
```

Per turn: the agent listens until you stop talking, turns the audio into text, gives the text to the model with the
persona's instructions, and speaks the reply sentence by sentence as the model writes it, so the first sentence plays
while the rest is still being written. If you start talking while it speaks, it stops and listens. `#` ends the
call. The board needs nothing special: to it, the agent is just a phone number.

**Chatbot or commands?** Both, decided by the persona. Most personas only chat (the text goes to the model).
A persona with house control on first passes the text to Home Assistant, which matches "turn off the kitchen light"
to your devices and answers; anything else goes to the model. Only Home Assistant knows your devices, so house
control exists only where Home Assistant is set up.

## What runs where

All on the home server, in Docker, each service reachable from that machine only (loopback), following the
server's `~/docker/<project>/` layout.

| Service | Folder (on the server) | Address | Notes |
|---|---|---|---|
| Ollama (language models) | `~/docker/ollama/` | `127.0.0.1:11434` | Uses the GPU, shared with other services; one model loaded, one request at a time |
| Speech to text | `~/docker/ai-phone/stt/` | `127.0.0.1:8190` | faster-whisper on the CPU, OpenAI-style `/v1/audio/transcriptions` |
| Text to speech | the provisioner's `redial-tts` service | `127.0.0.1:8078` | Kokoro `af_sarah`; `POST /synthesize {"text": ...}` returns an 8 kHz phone WAV |
| Asterisk | the server's own install | UDP 5060 | The call's front door; the AI extensions are not added yet |
| The agent | `~/docker/ai-phone/agent/` | `127.0.0.1:9000+` | Not written yet |

The compose files are in this folder (`ollama/`, `stt/`); copy each to `~/docker/<name>/` and run `docker compose up -d`.

## Set it up

Needs Docker with the NVIDIA container runtime (for the GPU) and Docker Compose.

```sh
mkdir -p ~/docker/ollama/models && cp server/ai-phone/ollama/* ~/docker/ollama/
cd ~/docker/ollama && docker compose up -d && ./pull-models.sh      # the models are 2-5 GB each

mkdir -p ~/docker/ai-phone/stt/hf-cache && cp server/ai-phone/stt/docker-compose.yml ~/docker/ai-phone/stt/
cd ~/docker/ai-phone/stt && docker compose up -d
for m in base.en small.en; do curl -X POST http://127.0.0.1:8190/v1/models/Systran/faster-whisper-$m; done
```

Create `hf-cache` yourself, as the user that runs Docker: if Docker creates it, it belongs to root and the model
download fails with a server error. Ports 8000 and 8001 were already in use on this server, hence 8190.

**Keeping it up to date:**

```sh
cd ~/docker/ollama && docker compose pull && docker compose up -d        # Ollama itself
docker exec ollama ollama pull qwen3:4b-instruct                           # a model, to its newest version
cd ~/docker/ai-phone/stt && docker compose pull && docker compose up -d   # speech to text
docker exec ollama ollama list                                             # what's installed
```

## Sharing the GPU

Ollama has no priority setting, and the GPU shares its time between programs rather than ranking them. So the
model is kept small and short-lived, set in `ollama/docker-compose.yml`:

| Setting | Value | Why |
|---|---|---|
| `OLLAMA_MAX_LOADED_MODELS` | 1 | one model in GPU memory at a time |
| `OLLAMA_NUM_PARALLEL` | 1 | one request at a time (one call at a time) |
| `OLLAMA_CONTEXT_LENGTH` | 4096 | a phone conversation is short; a long context costs GPU memory |
| `OLLAMA_KEEP_ALIVE` | 5m | the model leaves the GPU 5 minutes after the last call |

The first call after the model has left takes longer to answer (see below): the agent starts loading it when the
call connects and plays a greeting meanwhile. Speech to text and text to speech run on the CPU, which has room.
If another service is busy on the GPU during a call, the replies are slower; it shouldn't slow that service.

## How fast it is

Measured on 2026-12-24 on the home server (12-core Ryzen, Quadro RTX 4000 8 GB shared, nothing else heavy running),
with `bench/llm_bench.py` (four short questions after a cold start) and 4096 tokens of context.

| Model | On the GPU | Speed | First sentence (median) | Load from unloaded |
|---|---|---|---|---|
| `qwen3:4b-instruct` | 3.2 GB | 99 tokens/s | 0.11 s | 1.3 s |
| `llama3.2:3b` | 2.6 GB | 127 tokens/s | 0.28 s | 2.9 s |
| `gemma3:4b` | 2.9 GB | 89 tokens/s | 0.17 s | 15.6 s |
| `llama3.1:8b` | 5.6 GB, 14% on the CPU | 46 tokens/s | 0.52 s | 5.0 s |
| `qwen3:8b` | 6.0 GB, 18% on the CPU | 36 tokens/s | 0.50 s | 15.8 s |

The first load of a model after it was downloaded took 29 s (the disk was busy with the other downloads), so
"load from unloaded" is 1-30 s depending on whether the file is in the disk cache. Speech is about 4 tokens a
second, so even the 8B model is far faster than needed: **the model is not the slow part of a call**.

| Stage | Time | Measured with |
|---|---|---|
| Wait for you to stop talking | 0.6-0.7 s | typical for voice detection (not measured here) |
| Speech to text | base.en 0.4-0.75 s, small.en 0.9-1.2 s | 4.5-6.6 s of clean synthetic phone-quality speech |
| Model, first sentence | 0.1-0.5 s | `llm_bench.py` |
| Text to speech, first sentence | 0.7-1.3 s for a 3-5 s sentence | the `redial-tts` service |
| **Expected, end of speech to first audio** | **about 2-3.5 s** | the sum; not measured end to end |

That is within the 3-5 s limit, but not by a wide margin, and real handsets will be noisier than the test audio.
Ways to shave it: a shorter first spoken chunk (split at the first comma), a shorter end-of-turn wait, text to
speech on the GPU.

**Quality.** With the "Mabel" test persona (1925 switchboard operator) all of `qwen3:4b-instruct`, `gemma3:4b` and
`llama3.1:8b` stayed in character and short, for example "My stars, dear, I've never heard of a 'smartphone'
before. Is it a kind of telephone that can do many things?" Facts were fine on easy questions. `qwen3:4b-instruct`
is the fast choice (small, can call tools). **Being tried (2026-12-24): `qwen3:8b`** (thinking off), about half a second
slower per reply and it fills most of the free GPU memory while loaded (6.7 GB of 8 GB used with the other
services); if Immich's machine learning starts failing while it is loaded, go back to the 4B. `llama3.1:8b` is the
other 8B option. `gemma3` can't call tools in Ollama, as far as I know, so it can't drive Home Assistant.
`bench/persona_test.py` reruns the comparison.

## Personas and dial codes

A persona is a system prompt, a voice and a few limits. Each one is its own Asterisk extension (the board has a
dial code for each), and the agent decides who it is by the extension's port. Planned examples: a general
assistant (house control on), Mabel the switchboard operator (house control off, 1925 manner), a storyteller.
Planned format, one small file each:

```toml
name = "Mabel"
extension = 4001
voice = "af_nicole"
model = "qwen3:4b-instruct"
house_control = false
greeting = "Number, please?"
prompt = "You are Mabel, a switchboard operator in 1925. ..."
```

## House control with Home Assistant

Home Assistant on this server has no Ollama or voice settings yet. To try it:

1. Settings → Devices & services → Add integration → **Ollama**. URL `http://127.0.0.1:11434` (Home Assistant runs on
   the host network, so it reaches the loopback address). **Leave the API key empty**: that field is for an Ollama
   server that requires authentication, and this one doesn't (it can't be reached from the network at all). It is not
   an ollama.com account key.
2. On the Ollama card, **Add conversation agent**: model `qwen3:8b` (or `qwen3:4b-instruct`). Set the context window
   to **4096** (Home Assistant's default is larger, and it overrides Ollama's setting, which costs GPU memory and
   pushes more of the 8B model onto the CPU), leave "think before responding" **off** (Qwen3 would otherwise write a
   long reasoning passage first), and turn on its **Assist / device control** option.
3. Settings → Voice assistants: add an assistant that uses that agent (no speech-to-text or text-to-speech for now:
   typing is enough to test). Settings → Voice assistants → Expose: choose which devices it may control.
4. Try it in the browser (the Assist button, top right): "turn on the porch light", "why is the sky blue?" The
   first message after the model has been idle takes up to 16 s while it loads.

Later the agent will send house requests to Home Assistant's conversation API with a long-lived access token that
stays in the agent's configuration on the server, never in this repository.

## Asterisk side (draft, not applied)

Asterisk 22.5.2 runs on this server; changing it needs root. A LAN-only endpoint and one extension per persona,
each handing the call to the agent over AudioSocket on its own port (the protocol carries only a call UUID, so the
port tells the agent who was dialed). Untested, from the AudioSocket documentation:

```
; pjsip: accept calls from the LAN only, G.711 u-law only
[ai-lan]
type=endpoint
context=ai-phone
disallow=all
allow=ulaw
direct_media=no
[ai-lan]
type=identify
endpoint=ai-lan
match=<your LAN subnet, e.g. 192.168.1.0/24>

; extensions
[ai-phone]
exten => 4000,1,Answer()
 same => n,AudioSocket(${SHELL(uuidgen | tr -d '\n')},127.0.0.1:9000)
 same => n,Hangup()
exten => 4001,1,Answer()
 same => n,AudioSocket(${SHELL(uuidgen | tr -d '\n')},127.0.0.1:9001)
 same => n,Hangup()
```

Check first that AudioSocket is loaded: `asterisk -rx "module show like audiosocket"`.

## What's left

1. **The agent**: voice detection and end-of-turn, the three services above, barge-in, `#` to hang up, one call at a
   time, a 10-minute limit, the greeting while the model loads, personas from files. Can be developed and tested
   on a computer with recorded audio before it touches a phone.
2. **Asterisk** extensions and the LAN endpoint (above), applied by someone with root.
3. **Board firmware**: Settings → local call targets (address, port, extension) and a dial code for each, so a call
   goes straight to the server on the LAN and never to the internet VoIP server. To test before that exists, point
   one board's SIP server setting at this server's Asterisk.
4. **Home Assistant** steps above, then the agent's house-control link.
5. Later: other voices (Kokoro has many; Ollama's own speech models, Phonon, run on Apple Silicon Macs only for now),
   caller memory, a switchboard persona that connects you to the others.

## Files

| Path | What |
|---|---|
| `ollama/docker-compose.yml` | Ollama container: GPU, loopback only, the settings above |
| `ollama/pull-models.sh` | downloads the four models that were compared |
| `stt/docker-compose.yml` | speech-to-text container |
| `bench/llm_bench.py` | cold start and per-question timing for a model: `python3 llm_bench.py qwen3:4b-instruct` |
| `bench/persona_test.py` | the persona and general-question comparison |
