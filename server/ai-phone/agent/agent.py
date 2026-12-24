#!/usr/bin/env python3
"""The AI phone agent: answers an Asterisk AudioSocket call and talks to the caller with a local model.

    agent.py [--config agent.toml] [--debug]

One listener per persona (personas/*.toml), each on its own loopback port, so the extension that was dialed decides
who answers. Per turn: listen until the caller stops talking, speech to text (faster-whisper), optionally Home
Assistant house control, then the persona's model through Ollama; the reply is spoken sentence by sentence while the
model is still writing, and the caller can talk over it. `#` hangs up, `*` starts the conversation over.
Design and measurements: server/ai-phone/README.md. Calls are never recorded, and what is said is only logged with --debug.
"""
import argparse
import asyncio
import collections
import functools
import logging
import time
import tomllib
from pathlib import Path

import audiosocket as asock
import llm
import persona as persona_mod
import stt
import text as txt
from ha import HomeAssistant
from vad import Burst, Vad, rms

log = logging.getLogger("agent")

PHRASES = {   # spoken in the persona's own voice; made once at start-up
    "stillthere": "Are you still there?",
    "goodbye": "Goodbye.",
    "timeup": "I'm afraid our time is up. Goodbye.",
    "restart": "All right, let's start over.",
    "busy": "I'm on another call right now. Please try again in a few minutes.",
    "error": "I'm sorry, I'm having trouble thinking right now. Please try again in a moment.",
}


class Agent:
    def __init__(self, cfg, personas, tts, debug=False):
        s = cfg["services"]
        self.ollama, self.stt_url, self.stt_model = s["ollama"], s["stt"], s["stt_model"]
        self.tts, self.personas, self.debug = tts, personas, debug
        self.ha = None
        h = cfg.get("home_assistant", {})
        if h.get("token_file") and Path(h["token_file"]).expanduser().exists():
            self.ha = HomeAssistant(h["url"], Path(h["token_file"]).expanduser().read_text().strip(),
                                    h.get("agent_id", "conversation.home_assistant"))
        self.busy = False
        self.phrases = {}

    def prepare(self):
        """Speaks each persona's fixed phrases once, so they cost nothing during a call."""
        for p in self.personas:
            t0 = time.monotonic()
            self.phrases[p.name] = {"greeting": self.tts.synth(p.greeting, p.voice, p.speed)}
            for key, words in PHRASES.items():
                self.phrases[p.name][key] = self.tts.synth(words, p.voice, p.speed)
            log.info("persona %s ready (voice %s, model %s, port %d, house control %s) in %.1fs", p.name, p.voice,
                     p.model, p.port, "on" if p.house_control and self.ha else "off", time.monotonic() - t0)

    async def handle(self, reader, writer, persona):
        call = Call(self, reader, writer, persona)
        try:
            await call.run()
        except Exception:
            log.exception("call failed")
        finally:
            writer.close()

    async def serve(self):
        servers = [await asyncio.start_server(functools.partial(self.handle, persona=p), "127.0.0.1", p.port)
                   for p in self.personas]
        log.info("listening on %s", ", ".join(f"127.0.0.1:{p.port} ({p.name})" for p in self.personas))
        await asyncio.gather(*(s.serve_forever() for s in servers))


class Call:
    PREROLL = 20            # frames kept from before speech is noticed: 400 ms

    def __init__(self, agent, reader, writer, persona):
        self.a, self.r, self.w, self.p = agent, reader, writer, persona
        self.loop = asyncio.get_running_loop()
        self.state = "START"
        self.vad = Vad(end_ms=persona.endpoint_ms)
        self.barge = Burst()
        self.preroll = collections.deque(maxlen=self.PREROLL)
        self.utt = None
        self.speech_frames = 0
        self.carry = False                 # the next utterance began while we were still talking
        self.hold_until = 0.0
        self.t_eos = 0.0
        self.utterance_done = asyncio.Event()
        self.interrupt = asyncio.Event()
        self.ended = asyncio.Event()
        self.want_end = self.want_restart = False
        self.clock = 0.0
        self.history = []
        self.stt_ms = 0.0
        self.silent_prompts = 0

    # ---- what arrives from the phone ----

    def on_audio(self, pcm):
        now = time.monotonic()
        level = rms(pcm)
        self.preroll.append(pcm)
        if self.state == "LISTENING" and now >= self.hold_until:
            ev = self.vad.feed(level)
            if ev == "start":
                self.utt, self.speech_frames = list(self.preroll), 0
            elif self.utt is not None:
                self.utt.append(pcm)
            if self.vad.speaking:
                self.speech_frames += 1
            if ev == "end":
                self.t_eos = now - self.p.endpoint_ms / 1000
                self.utterance_done.set()
            elif self.utt is not None and len(self.utt) > 750:      # 15 s: enough
                self.t_eos = now
                self.utterance_done.set()
        elif self.state == "SPEAKING":
            # Our own voice comes back faintly on a phone line, so it takes louder, longer speech to cut in.
            if self.barge.feed(level > self.vad.threshold(2.5)):
                log.info("caller talked over the reply")
                self.utt, self.speech_frames = list(self.preroll), 15
                self.vad.reset(speaking=True)
                self.carry = True
                self.state = "LISTENING"
                self.interrupt.set()

    def on_dtmf(self, key):
        log.info("key %s", key)
        if key == "#":
            self.want_end = True
        elif key == "*":
            self.want_restart = True
        else:
            return
        self.interrupt.set()
        self.utterance_done.set()

    async def read_loop(self):
        try:
            while True:
                kind, payload = await asock.read_frame(self.r)
                if kind == asock.SLIN:
                    self.on_audio(payload)
                elif kind == asock.DTMF:
                    self.on_dtmf(payload.decode(errors="replace"))
                elif kind == asock.HANGUP:
                    break
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        finally:
            self.ended.set()
            self.utterance_done.set()
            self.interrupt.set()

    # ---- what goes back ----

    async def play(self, pcm):
        """Sends int16 audio at real-time speed, staying about 60 ms ahead; stops at once on an interrupt."""
        data = pcm.tobytes()
        for i in range(0, len(data), asock.FRAME_BYTES):
            if self.interrupt.is_set() or self.ended.is_set():
                return
            now = self.loop.time()
            if self.clock < now - 0.1:
                self.clock = now
            if self.clock - now > 0.06:
                await asyncio.sleep(self.clock - now - 0.06)
            try:
                self.w.write(asock.frame(asock.SLIN, data[i:i + asock.FRAME_BYTES].ljust(asock.FRAME_BYTES, b"\0")))
                await self.w.drain()
            except ConnectionError:
                self.ended.set()
                return
            self.clock += asock.FRAME_S

    async def say(self, key):
        """A fixed phrase (the caller may talk over it)."""
        self.interrupt.clear()
        self.state = "SPEAKING"
        self.barge.reset()
        await self.play(self.a.phrases[self.p.name][key])
        self.state = "LISTENING" if not self.carry else self.state
        self.hold_until = time.monotonic() + 0.25

    async def speak_chunks(self, chunks):
        """Speaks text chunks as they arrive, one sentence ahead of the audio. Returns what was said."""
        self.interrupt.clear()
        self.barge.reset()
        spoken, audio_q = [], asyncio.Queue(maxsize=2)
        t_start = time.monotonic()
        marks = {}

        async def tts_worker():
            async for chunk in chunks:
                if self.interrupt.is_set():
                    break
                marks.setdefault("first_chunk", time.monotonic())
                if self.a.debug:
                    log.info("saying: %r", chunk)
                pcm = await asyncio.to_thread(self.a.tts.synth, chunk, self.p.voice, self.p.speed)
                marks.setdefault("first_tts", time.monotonic())
                if len(pcm):
                    await audio_q.put((chunk, pcm))
            await audio_q.put(None)

        async def player():
            while True:
                item = await audio_q.get()
                if item is None:
                    return
                if "first_audio" not in marks:
                    marks["first_audio"] = time.monotonic()
                    self.state = "SPEAKING"
                    ref = self.t_eos or t_start
                    log.info("turn: speech ended -> first audio %.0f ms (speech to text %.0f, model first sentence "
                             "%.0f, voice first sentence %.0f)", (marks["first_audio"] - ref) * 1000, self.stt_ms,
                             (marks["first_chunk"] - t_start) * 1000, (marks["first_tts"] - marks["first_chunk"]) * 1000)
                await self.play(item[1])
                if self.interrupt.is_set():
                    return
                spoken.append(item[0])

        worker, plr = asyncio.create_task(tts_worker()), asyncio.create_task(player())
        try:
            await plr
        finally:
            worker.cancel()
            try:
                await worker
            except asyncio.CancelledError:
                pass
            except Exception as e:
                log.warning("reply stopped: %s", e)
            await chunks.aclose()
        if self.state == "SPEAKING":
            self.state = "LISTENING"
            self.hold_until = time.monotonic() + 0.25
        return spoken

    # ---- one conversation ----

    async def llm_chunks(self):
        msgs = [{"role": "system", "content": self.p.system()}] + self.history[-12:]
        sp, thinking = txt.Splitter(), False
        stream = llm.stream_chat(self.a.ollama, self.p.model, msgs, self.p.temperature)
        try:
            async for piece in stream:
                if "<think>" in piece:
                    thinking = True
                if thinking:
                    if "</think>" in piece:
                        thinking, piece = False, piece.split("</think>", 1)[1]
                    else:
                        continue
                for chunk in sp.feed(piece):
                    yield chunk
            last = sp.flush()
            if last:
                yield last
        finally:
            await stream.aclose()          # the caller interrupted: stop the model writing

    async def one_chunk(self, text):
        yield text

    async def listen(self, timeout=20):
        """Waits for the caller to say something; returns (words, how long they spoke in ms)."""
        if not self.carry:
            self.utterance_done.clear()
            self.utt = None
            self.vad.reset()
            self.hold_until = time.monotonic() + 0.25
        self.carry = False
        self.state = "LISTENING"
        try:
            await asyncio.wait_for(self.utterance_done.wait(), timeout)
        except asyncio.TimeoutError:
            return None, 0
        self.utterance_done.clear()        # consumed: a stale flag would end the next utterance at once
        if self.ended.is_set() or self.want_end or self.want_restart or not self.utt:
            return None, 0
        pcm, speech_ms = b"".join(self.utt), self.speech_frames * 20
        self.utt, self.state = None, "THINKING"
        t0 = time.monotonic()
        words = await asyncio.to_thread(stt.transcribe, self.a.stt_url, self.a.stt_model, pcm)
        self.stt_ms = (time.monotonic() - t0) * 1000
        return txt.dedupe(words), speech_ms

    async def respond(self, words):
        self.history.append({"role": "user", "content": words})
        reply = None
        if self.p.house_control and self.a.ha:
            reply = await asyncio.to_thread(self.a.ha.command, words)
            if reply:
                log.info("Home Assistant handled it")
        spoken = await self.speak_chunks(self.one_chunk(reply) if reply else self.llm_chunks())
        if spoken:
            self.history.append({"role": "assistant", "content": " ".join(spoken)})
        elif not self.interrupt.is_set():
            self.history.pop()
            await self.say("error")
        self.history = self.history[-12:]

    async def run(self):
        if self.a.busy:
            await asyncio.wait_for(asock.read_frame(self.r), 5)
            self.state = "SPEAKING"
            await self.play(self.a.phrases[self.p.name]["busy"])
            self.w.write(asock.frame(asock.HANGUP))
            return
        self.a.busy = True
        reader = None
        try:
            kind, _ = await asyncio.wait_for(asock.read_frame(self.r), 5)
            if kind != asock.UUID:
                return
            log.info("call to %s", self.p.name)
            reader = asyncio.create_task(self.read_loop())
            self.warm = asyncio.create_task(asyncio.to_thread(llm.warm_up, self.a.ollama, self.p.model))
            await self.say("greeting")
            deadline = self.loop.time() + self.p.max_minutes * 60
            while not self.ended.is_set():
                if self.want_end:
                    await self.say("goodbye")
                    break
                if self.want_restart:
                    self.want_restart, self.history = False, []
                    await self.say("restart")
                    continue
                if self.loop.time() > deadline:
                    await self.say("timeup")
                    break
                words, speech_ms = await self.listen()
                if self.ended.is_set() or self.want_end or self.want_restart:
                    continue
                if words is None:
                    self.silent_prompts += 1
                    if self.silent_prompts >= 2:
                        await self.say("goodbye")
                        break
                    await self.say("stillthere")
                    continue
                self.silent_prompts = 0
                if self.a.debug:
                    log.info("heard: %r (%d ms of speech)", words, speech_ms)
                if not txt.worth_answering(words, speech_ms):
                    continue
                await self.respond(words)
            log.info("call ended")
            if not self.ended.is_set():
                self.w.write(asock.frame(asock.HANGUP))
                await self.w.drain()
        finally:
            self.a.busy = False
            if reader:
                reader.cancel()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", default=str(Path(__file__).with_name("agent.toml")))
    ap.add_argument("--debug", action="store_true", help="also log what was heard (not for everyday use)")
    args = ap.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    cfg_path = Path(args.config)
    cfg = tomllib.loads(cfg_path.read_text())
    base = cfg_path.parent
    personas = persona_mod.load_all(base / cfg["services"].get("personas_dir", "personas"))
    from tts import Kokoro
    agent = Agent(cfg, personas, Kokoro(base / cfg["services"].get("models_dir", "models")), args.debug)
    agent.prepare()
    asyncio.run(agent.serve())


if __name__ == "__main__":
    main()
