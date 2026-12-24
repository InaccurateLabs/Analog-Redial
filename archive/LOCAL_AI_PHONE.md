# Local AI phone: dial a code, talk to a model that runs at home

Status (2026-12-24): decided, and partly installed. The language model (Ollama), speech-to-text and text-to-speech
services run on the home server and are measured; the agent, the Asterisk extension, the Home Assistant link and the
board's local call targets are not built. How it works, how to run it and the measured speeds:
[server/ai-phone/README.md](../server/ai-phone/README.md). Wanted: a dial code that connects the phone to a
voice assistant running on a home server, with no paid API. Inspired by
[The Party Line](https://github.com/zachurban/The-Party-Line) (a rotary phone that calls AI characters
through OpenAI's Realtime API; its Intel NUC "backup design" does the same fully offline).

## Decisions (2026-12-24)

- **Our own agent** (option B), not Home Assistant's pipeline; Home Assistant only for house control. (AVA,
  [hkjarral/AVA-AI-Voice-Agent-for-Asterisk](https://github.com/hkjarral/AVA-AI-Voice-Agent-for-Asterisk), is an
  active, full Asterisk voice-agent platform with an Ollama pipeline and tools, about 1,300 stars; an earlier version
  of this note said no such thing existed, which was wrong. Its repository doesn't state a license, so we'd only
  borrow ideas. Revisit it if building our own drags.)
- **LAN only.** No AI calls through the internet VoIP server and no hosted models. The board gets a setting for
  local call targets (address, port, extension), each bound to a dial code.
- **One dial code per persona**, each its own extension: a general assistant, "Mabel" the 1925 switchboard
  operator, others. House control only on personas that turn it on, and only where Home Assistant is set up.
- **Ollama runs in Docker, loopback only, small and short-lived** on the shared GPU; no GPU priority exists.
- **Voices stay pluggable.** Kokoro now; Ollama's Phonon text-to-speech (announced 2026-10-24) is macOS-only so far.

## Where the model connects

Not on the board. The board stays a phone and carries the call; the speech and the model live on a server.

- The board has tens of KB of free heap during a call, and TLS to a web service already strains it. Speech
  recognition and a language model need a real computer.
- It already does what's needed: a SIP call with G.711 audio, and digits dialed mid-call reach the far end
  (touch-tone and rotary, checked with a packet capture 2026-12-22). So the assistant can sit behind an ordinary
  SIP number: **`555` + its extension works today, with no firmware change.**

Asterisk is the front door on the server side: it handles SIP, NAT, codecs and DTMF, and passes the call's audio to an
**agent**, a small program that turns speech into text, asks the model, and speaks the answer.

## What the home server already has (read-only look, 2026-12-24)

| Piece | State |
|---|---|
| CPU, RAM | Ryzen 9 9900X (12 cores / 24 threads), 29 GB, about 18 GB free |
| GPU | NVIDIA Quadro RTX 4000, 8 GB; Immich and Obico use about 2 GB, so about 6 GB is free |
| Asterisk | 22.5.2 on UDP 5060 and TLS 5061. AudioSocket should be there; check `module show like audiosocket` |
| Home Assistant | 2026.12.3 in Docker (host network). No Ollama, VoIP or Wyoming speech integrations yet; Assist uses its built-in conversation agent |
| Ollama | installed 2026-12-24: Docker, loopback only, four models downloaded (see the README) |
| Text to speech | Kokoro (af_sarah), already used for the voice pack and the provisioner's TTS |

The internet server (2 GB, Asterisk 20.6) is too small to host a model and shouldn't. The model stays at home.

## Options

| | How | For | Against |
|---|---|---|---|
| **A. Home Assistant** | HA's Voice over IP integration answers the call and runs an Assist pipeline: local speech-to-text and text-to-speech (Wyoming containers) and Ollama as the conversation agent | Nothing to write; Ollama can control exposed devices ("turn on the lights") | The integration was made for Grandstream adapters that call it directly; our board registers with a server first, so it needs Asterisk in between or a direct-call feature. Less control over personas, barge-in and memory |
| **B. Asterisk + agent** | An Asterisk extension sends the call over AudioSocket (TCP, 8 kHz PCM plus DTMF events) to a Python agent: voice activity detection, faster-whisper, Ollama, Kokoro | Full control; one place for personas, barge-in, limits; fits the stack we already run | We write the agent (a few hundred lines, plus tuning) |
| **C. On the board** | The ESP32 talks to the model itself | None | Not feasible: memory, no speech recognition, TLS |
| **D. B with A as a tool** | B, and the agent calls Home Assistant's conversation API when a request is about the house | Smart-home control from the phone | Later; needs A's pieces anyway |

Recommended: **B first, D later.** Try A in the browser before that (Phase 0): it's the cheapest way to pick a model.

## Call path and privacy

1. **Through the internet server** (what `555` + extension does now): the home Asterisk registers to the internet
   server as an extension, and everyone calls it as `555 4000`. Works from anywhere and for friends' circles, but
   a call from a home board then travels to the internet server and back, unencrypted (the v1 server has no audio
   encryption). The model is local; the audio isn't.
2. **Direct, on the LAN**: the board calls the home Asterisk (or the agent) by address, no internet. The firmware
   already does this for board-to-board calls (`voip_dial_local(line, ip, number)`), so a small "call this SIP
   address" dial code would let the AI stay entirely inside the house. Asterisk then accepts that endpoint only
   from the LAN.

Start with 1 (no firmware), move to 2 for privacy.

## The agent, per call

Loop on the call's 8 kHz audio:

1. **Listen**: voice activity detection; end of turn after about 0.7 s of quiet. Start answering while later
   sentences are still being generated.
2. **Transcribe**: faster-whisper (base or small, English) on the CPU.
3. **Think**: Ollama `/api/chat`, streaming, with a system prompt per extension (persona, "keep answers to one or
   two sentences, this is a phone").
4. **Speak**: Kokoro, sentence by sentence as the model produces them, sent back as 8 kHz PCM.
5. **Barge-in**: speech from the caller while it is talking stops the audio at once and starts a new turn.
6. **Keys**: `#` ends the call, `*` forgets the conversation so far; both arrive as AudioSocket DTMF events.
7. **Limits**: one call at a time (a second caller gets busy), 10 minutes then a goodbye, a short "hmm" or a soft
   tone while the model is slow, and no transcripts logged by default.

Latency, measured 2026-12-24 (details in [the README](../server/ai-phone/README.md)): the model is not the slow part.
`qwen3:4b-instruct` starts its first sentence in about 0.1 s and writes about 100 tokens a second; even the 8B model
manages 46. Speech to text (0.4-1.2 s) and text to speech (0.7-1.3 s for a sentence) plus the wait for you to stop
talking (0.6-0.7 s) make up most of the delay: expect **2-3.5 s from the end of speech to the first audio**
(estimated from the parts, not yet measured end to end). For comparison, The Party Line's offline build on a
CPU-only NUC measured about 3.1-3.8 s (median) with the model at 8 tokens a second.

Models to try (Ollama, 4-8B instruct, Q4): Qwen3-4B-Instruct-2507 (The Party Line's default), Llama 3.1 8B,
Gemma 3. An 8B at Q4 is about 5 GB, which is tight beside the other GPU users; a 4B leaves room for Whisper on the
GPU too. Choose by measured delay and by how well it keeps answers short.

## Phases

0. **Pick the model (an evening, no phone).** Install Ollama on the server (GPU), pull two or three models, add
   Home Assistant's Ollama integration and talk to Assist in the browser. Measure speed, try prompts. Optional: add
   the Wyoming speech containers to hear the whole pipeline.
1. **Agent MVP (one or two days).** Extension `4000` in the home Asterisk: `AudioSocket()` to the agent. Call it
   from a softphone first, then from a board as `555 4000` through the internet server. Streaming, barge-in, DTMF, limits.
2. **Make it good.** Personas (one extension each: assistant, storyteller, a "town" of characters like The Party
   Line), a short memory per caller keyed by the caller's number, a deterministic safety layer if it will be used
   as a companion (The Party Line's is worth reading), a "not a person" greeting.
3. **Firmware (about a day).** A built-in dial code, suggested **275 (ASK)**, that calls the AI: first as
   `555` + extension from Settings, then a "call a SIP address directly" target for the LAN (above). A web UI card
   for the address. The code goes in the Dial Codes table like 6478 and 863; no 9xx, and 275 starts no other code.
4. **House control (later).** The agent hands house requests to Home Assistant's conversation API (the Ollama
   agent with Device control on exposed entities) and speaks the result.

## Risks and open questions

- **GPU sharing.** Immich and Obico already use the GPU. A model resident in VRAM holds about 5 GB; Ollama unloads
  it after a few idle minutes, so the first call after a quiet spell is slow (load time). Consider keeping it loaded.
- **Asterisk modules.** Confirm AudioSocket is installed on the home Asterisk. `chan_websocket` (simpler, no
  timing to handle) only exists from Asterisk 22.6.0 / 21.11.0 / 20.16.0; the home Asterisk is 22.5.2, the internet
  one 20.6.
- **Home Assistant's VoIP integration** only runs if its port is free: Asterisk holds 5060 here, so it would need
  another port. Whether it accepts an INVITE from our board (or from Asterisk) is untested.
- **Quality.** Small local models are weaker than the hosted ones The Party Line uses; expect shorter, plainer
  answers and some wrong facts. Prompts matter more than the model size.
- **Abuse and load** if friends' circles can reach it: one call at a time and calling hours; or keep it LAN-only.
- **Phone-line honesty.** The caller should be told it's an AI; it must not offer emergency help (The Party Line says
  its phone "cannot call 911 or 988").

## References

- The Party Line: README, `docs/DESIGN.md`, `docs/BENCHMARKS.md` (Apache-2.0).
- Home Assistant: Voice over IP and Ollama integrations (home-assistant.io/integrations/voip, /ollama).
- Asterisk: AudioSocket and WebSocket channel drivers (docs.asterisk.org, Configuration, Channel Drivers).
