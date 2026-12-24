# Talk to a local AI model (Ollama) from the phone

Pick up the phone, dial a number, and talk with a language model running on
your own server: ask it questions, have it tell a story, or give it a
character ("you are a 1950s switchboard operator"). The board needs no new
firmware for this. The phone call goes to your Asterisk server over VoIP, the
same as any other call, and a small program on the server does the listening,
thinking and speaking.

> **Superseded:** the working, tested version of this is the [AI phone guide](ai-phone.md), with a setup script. This page keeps the original recipe.
>
> **Status of this page:** a recipe, not yet tested end to end on an Analog Redial setup.
> Each piece (Asterisk AudioSocket, Whisper, Ollama, Kokoro) is standard; the
> bridge program below ties them together.

## How it works

```
phone ─ board ─(SIP/RTP, G.711)─ Asterisk ─(AudioSocket, 8 kHz PCM)─ bridge program
                                                                      ├─ Whisper: speech → text
                                                                      ├─ Ollama: text → reply
                                                                      └─ Kokoro: reply → speech
```

1. You dial **555 2400** on the phone. The board places a VoIP call to
   extension 2400 on your Asterisk server.
2. Asterisk answers and hands the call's audio to the bridge program with its
   **AudioSocket** application: a plain TCP stream of 8 kHz, 16-bit audio in
   both directions.
3. The bridge listens until you stop talking (about 0.7 seconds of quiet), turns
   what you said into text with **Whisper**, sends it to **Ollama**, turns the
   reply into speech with **Kokoro**, and sends the audio back down the call.

It's a conversation in turns, like a walkie-talkie: expect a pause of two to
five seconds after you finish speaking, depending on your server and the model.

**Why through Asterisk, not straight from the board?** The ESP32-C6 can't run
speech recognition or a language model. Asterisk already carries the board's
calls, so the board needs nothing new, any phone on your server can call the
same number, and changing the model never touches the firmware.

## What you need

- The board set up for VoIP with your Asterisk server ([VoIP setup](voip-setup.md)):
  dialling `555` + an extension already works.
- **Asterisk 18 or newer**, with `app_audiosocket` (in the standard build).
- **Ollama** with a model pulled. A small one answers fastest: `llama3.2:3b`
  or `qwen2.5:3b` on a CPU-only server; larger ones with a GPU.
- **Python 3.10+** on the same server, for the bridge.
- A few GB of disk for the models. A machine that runs the VoIP provisioner's
  text-to-speech runs this.

## 1. Install the pieces

Ollama and a model:

```bash
curl -fsSL https://ollama.com/install.sh | sh
ollama pull llama3.2:3b
```

The bridge's Python environment, with Whisper (the `faster-whisper` package)
and Kokoro:

```bash
sudo mkdir -p /opt/redial-llm && sudo chown $USER /opt/redial-llm
cd /opt/redial-llm
python3 -m venv venv
venv/bin/pip install faster-whisper kokoro-onnx numpy scipy soundfile
# Kokoro's model and voices (about 350 MB)
wget https://github.com/thewh1teagle/kokoro-onnx/releases/download/model-files-v1.0/kokoro-v1.0.onnx
wget https://github.com/thewh1teagle/kokoro-onnx/releases/download/model-files-v1.0/voices-v1.0.bin
```

If your server already runs the VoIP provisioner's text-to-speech
(`install.sh --with-tts`), it already has Kokoro and its model files. Point
`KOKORO_MODEL` and `KOKORO_VOICES` below at those instead of downloading them
again.

## 2. The bridge program

Save this as `/opt/redial-llm/llm_bridge.py`:

```python
#!/usr/bin/env python3
"""Phone <-> Ollama voice bridge for Asterisk's AudioSocket.

Asterisk connects once per call and streams 8 kHz signed 16-bit mono audio
in 20 ms frames. Each AudioSocket message is: 1 byte kind, 2 bytes length
(big-endian), payload. Kinds: 0x00 hang-up, 0x01 call UUID, 0x10 audio,
0xff error.
"""
import asyncio
import json
import struct
import urllib.request

import numpy as np
from scipy.signal import resample_poly
from faster_whisper import WhisperModel
from kokoro_onnx import Kokoro

LISTEN = ("127.0.0.1", 9092)
OLLAMA_URL = "http://127.0.0.1:11434/api/chat"
OLLAMA_MODEL = "llama3.2:3b"
WHISPER_MODEL = "base.en"          # tiny.en is faster, small.en more accurate
KOKORO_MODEL = "/opt/redial-llm/kokoro-v1.0.onnx"
KOKORO_VOICES = "/opt/redial-llm/voices-v1.0.bin"
VOICE = "af_sarah"
GREETING = "Hello, you've reached the operator. What can I do for you?"
SYSTEM = ("You are a friendly telephone operator on an old rotary phone. "
          "The caller hears you through a phone earpiece, so answer in one to "
          "three short spoken sentences. No lists, no markdown, no emoji.")

FRAME = 320                 # 20 ms of 8 kHz 16-bit audio
SPEECH_RMS = 500            # louder than this counts as speech (raise it on a noisy line)
END_SILENCE_S = 0.7         # this much quiet after speech ends a turn
MIN_SPEECH_S = 0.3          # ignore clicks and short noises
MAX_TURN_S = 20

print("loading models...", flush=True)
whisper = WhisperModel(WHISPER_MODEL, device="cpu", compute_type="int8")
kokoro = Kokoro(KOKORO_MODEL, KOKORO_VOICES)
print("ready", flush=True)


def transcribe(pcm8k: bytes) -> str:
    audio = np.frombuffer(pcm8k, dtype="<i2").astype(np.float32) / 32768.0
    audio16k = resample_poly(audio, 2, 1).astype(np.float32)
    segments, _ = whisper.transcribe(audio16k, language="en", beam_size=1)
    return " ".join(s.text.strip() for s in segments).strip()


def chat(history: list) -> str:
    body = json.dumps({"model": OLLAMA_MODEL, "messages": history, "stream": False}).encode()
    req = urllib.request.Request(OLLAMA_URL, data=body, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=120) as r:
        return json.load(r)["message"]["content"].strip()


def synthesize(text: str) -> bytes:
    samples, rate = kokoro.create(text, voice=VOICE, speed=1.0, lang="en-us")
    audio8k = resample_poly(samples, 8000, rate)
    audio8k = np.clip(audio8k * 0.9, -1.0, 1.0)
    return (audio8k * 32767).astype("<i2").tobytes()


class Call:
    def __init__(self, reader, writer):
        self.reader, self.writer = reader, writer
        self.frames = asyncio.Queue()
        self.closed = False
        self.talking = False        # we are speaking: drop what comes in

    async def read_loop(self):
        try:
            while True:
                kind, length = struct.unpack(">BH", await self.reader.readexactly(3))
                payload = await self.reader.readexactly(length) if length else b""
                if kind in (0x00, 0xFF):
                    break
                if kind == 0x10 and not self.talking:
                    await self.frames.put(payload)
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        self.closed = True
        await self.frames.put(None)

    async def say(self, pcm: bytes):
        """Sends audio at real-time pace, 20 ms per frame."""
        self.talking = True
        loop = asyncio.get_running_loop()
        start = loop.time()
        for i in range(0, len(pcm), FRAME):
            if self.closed:
                break
            frame = pcm[i:i + FRAME].ljust(FRAME, b"\0")
            self.writer.write(struct.pack(">BH", 0x10, FRAME) + frame)
            await self.writer.drain()
            await asyncio.sleep(max(0.0, start + (i // FRAME + 1) * 0.02 - loop.time()))
        await asyncio.sleep(0.3)    # let the echo of our own voice die away
        while not self.frames.empty():
            self.frames.get_nowait()
        self.talking = False

    async def listen(self) -> bytes:
        """One turn: returns the caller's speech, or b"" if they hung up."""
        speech, voiced, quiet = bytearray(), 0.0, 0.0
        while True:
            frame = await self.frames.get()
            if frame is None:
                return b""
            rms = float(np.sqrt(np.mean(np.frombuffer(frame, dtype="<i2").astype(np.float32) ** 2)))
            if rms > SPEECH_RMS:
                voiced += 0.02
                quiet = 0.0
            elif voiced > 0:
                quiet += 0.02
            if voiced > 0:
                speech += frame
            if voiced >= MIN_SPEECH_S and (quiet >= END_SILENCE_S or len(speech) >= MAX_TURN_S * 16000):
                return bytes(speech)
            if voiced > 0 and voiced < MIN_SPEECH_S and quiet >= END_SILENCE_S:
                speech, voiced, quiet = bytearray(), 0.0, 0.0   # just a click

    async def run(self):
        reader_task = asyncio.create_task(self.read_loop())
        history = [{"role": "system", "content": SYSTEM}]
        try:
            await self.say(await asyncio.to_thread(synthesize, GREETING))
            while not self.closed:
                heard = await self.listen()
                if not heard:
                    break
                text = await asyncio.to_thread(transcribe, heard)
                if not text:
                    continue
                print("caller:", text, flush=True)
                history.append({"role": "user", "content": text})
                reply = await asyncio.to_thread(chat, history)
                print("model: ", reply, flush=True)
                history.append({"role": "assistant", "content": reply})
                await self.say(await asyncio.to_thread(synthesize, reply))
        finally:
            reader_task.cancel()
            self.writer.close()


async def handle(reader, writer):
    print("call from", writer.get_extra_info("peername"), flush=True)
    await Call(reader, writer).run()
    print("call ended", flush=True)


async def main():
    server = await asyncio.start_server(handle, *LISTEN)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    asyncio.run(main())
```

Try it by hand first:

```bash
/opt/redial-llm/venv/bin/python /opt/redial-llm/llm_bridge.py
```

The first start downloads the Whisper model (about 150 MB for `base.en`).

## 3. The Asterisk extension

Add extension 2400 to the dialplan context your boards' lines use: `internal`
for boards set up by the VoIP provisioner, or `rotary` for ones set up with the
board's own Asterisk script (look for `context=` under the board's endpoint in
`pjsip.conf`). In `/etc/asterisk/extensions.conf`:

```
[internal]
exten => 2400,1,Answer()
 same => n,AudioSocket(7b3c1d52-9a4e-4f60-8c2d-5e1f0a9b6c37,127.0.0.1:9092)
 same => n,Hangup()
```

The long ID is just a label for the call; any UUID works. Then reload the
dialplan and check that AudioSocket is loaded:

```bash
sudo asterisk -rx "dialplan reload"
sudo asterisk -rx "module show like audiosocket"
```

If the module isn't listed, load it with
`sudo asterisk -rx "module load app_audiosocket.so"` (and add
`load = app_audiosocket.so` to `modules.conf` if your setup doesn't autoload
modules).

Pick a different extension if 2400 is already a phone on your server: it's
just a number.

## 4. Call it

Pick up the phone and dial **555 2400**. You should hear the greeting. Talk,
pause, and the reply comes back. Hang up to end the call. The bridge prints
what it heard and what the model said, which helps when tuning.

## 5. Run it as a service

`/etc/systemd/system/redial-llm.service`:

```ini
[Unit]
Description=Analog Redial phone to Ollama bridge
After=network.target ollama.service

[Service]
ExecStart=/opt/redial-llm/venv/bin/python /opt/redial-llm/llm_bridge.py
WorkingDirectory=/opt/redial-llm
Restart=on-failure
User=asterisk

[Install]
WantedBy=multi-user.target
```

```bash
sudo chown -R asterisk /opt/redial-llm
sudo systemctl daemon-reload
sudo systemctl enable --now redial-llm
journalctl -u redial-llm -f
```

## Tuning

| Problem | What to change |
|---|---|
| It cuts you off mid-sentence | Raise `END_SILENCE_S` (try 1.0) |
| It never notices you've stopped | Raise `SPEECH_RMS`: the line's background noise is above it. The bridge prints nothing until a turn ends, so add a `print(rms)` in `listen()` to see the levels |
| Replies take too long | A smaller model (`qwen2.5:1.5b`), `tiny.en` for Whisper, or a GPU. The model is usually the slow part |
| Replies are too long or full of lists | Tighten the `SYSTEM` prompt: "one sentence" works |
| It hears itself | Turn on echo cancellation on the board (Settings → Phone). The bridge already ignores audio while it's speaking |
| A different voice | Change `VOICE` (Kokoro's voices: `af_bella`, `am_adam`, `bf_emma`, ...) |
| A character | Change `GREETING` and `SYSTEM`. Several characters: run the bridge several times on different ports, each with its own extension |

## Security

The bridge only listens on `127.0.0.1`, so only Asterisk on the same machine
can reach it. Anyone who can call extension 2400 can talk to the model, which
is fine on a home server. If your Asterisk accepts calls from outside, keep
2400 out of any context outside callers land in.
