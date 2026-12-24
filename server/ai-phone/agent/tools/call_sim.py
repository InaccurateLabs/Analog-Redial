#!/usr/bin/env python3
"""Pretends to be Asterisk: connects to the agent over AudioSocket, "speaks" to it and listens to the reply, and
measures the delay a caller would feel. Needs no phone, no Asterisk and nothing but the standard library.

  call_sim.py --port 9000 --script "wait|say:What is the capital of France?|wait|dtmf:#"

Steps (separated by |):
  wait               let the agent finish talking (1.2 s with no audio from it); the first one waits for the greeting
  say:TEXT           say TEXT (made with the local text-to-speech service) and time how long the reply takes to start
  ask:TEXT           say TEXT and carry on without waiting for the reply (to talk over it next)
  barge:SECONDS:TEXT start TEXT SECONDS after the reply begins (talking over it); times how fast the agent stops
  dtmf:K             press a key
  silence:SECONDS    say nothing for a while
Needs the text-to-speech service (default http://127.0.0.1:8078/synthesize) for say: and barge:. Replies are saved to
--out (default /tmp/call_sim_N.wav).
"""
import argparse
import asyncio
import json
import struct
import time
import urllib.request
import wave

FRAME = 320
SYNC = 0.020


def frame(kind, payload=b""):
    return struct.pack(">BH", kind, len(payload)) + payload


def ulaw_to_pcm(data):
    out = bytearray()
    for u in data:
        u = ~u & 0xFF
        t = (((u & 0x0F) << 3) + 0x84) << ((u & 0x70) >> 4)
        s = (0x84 - t) if (u & 0x80) else (t - 0x84)
        out += struct.pack("<h", s)
    return bytes(out)


def synth(url, text):
    req = urllib.request.Request(url, json.dumps({"text": text}).encode(), {"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=60) as r:
        wav = r.read()
    pos = 12
    fmt, data = None, b""
    while pos + 8 <= len(wav):
        cid, n = wav[pos:pos + 4], struct.unpack("<I", wav[pos + 4:pos + 8])[0]
        body = wav[pos + 8:pos + 8 + n]
        if cid == b"fmt ":
            fmt = struct.unpack("<H", body[:2])[0]
        elif cid == b"data":
            data = body
        pos += 8 + n + (n & 1)
    return ulaw_to_pcm(data) if fmt == 7 else data


def save(path, pcm):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(8000)
        w.writeframes(pcm)


class Sim:
    def __init__(self, reader, writer, tts_url, out):
        self.r, self.w, self.tts, self.out = reader, writer, tts_url, out
        self.send_q = []                      # frames of speech waiting to go out
        self.rx = []                          # (time, pcm) audio frames from the agent
        self.t_speech_end = None
        self.closed = False
        self.n = 0

    async def feeder(self):
        """Sends a frame every 20 ms, speech if there is some, else faint line noise, like a phone line."""
        t = time.monotonic()
        i = 0
        while not self.closed:
            if self.send_q:
                f = self.send_q.pop(0)
                if not self.send_q:
                    self.t_speech_end = time.monotonic()
            else:
                f = struct.pack("<160h", *[((i * 7 + k * 13) % 41) - 20 for k in range(160)])
            i += 1
            try:
                self.w.write(frame(0x10, f))
                await self.w.drain()
            except ConnectionError:
                return
            t += SYNC
            await asyncio.sleep(max(0, t - time.monotonic()))

    async def receiver(self):
        try:
            while True:
                head = await self.r.readexactly(3)
                kind, n = struct.unpack(">BH", head)
                payload = await self.r.readexactly(n) if n else b""
                if kind == 0x10:
                    self.rx.append((time.monotonic(), payload))
                elif kind == 0x00:
                    print("   agent hung up")
                    break
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        self.closed = True

    def queue_speech(self, pcm):
        self.send_q += [pcm[i:i + FRAME].ljust(FRAME, b"\0") for i in range(0, len(pcm), FRAME)]
        self.t_speech_end = None

    async def wait_quiet(self, quiet=1.2, limit=60):
        """Until the agent has sent nothing for `quiet` seconds (and has sent something since we last looked)."""
        t0 = time.monotonic()
        while time.monotonic() - t0 < limit and not self.closed:
            last = self.rx[-1][0] if self.rx else 0
            if self.rx and time.monotonic() - last > quiet and not self.send_q:
                return
            await asyncio.sleep(0.05)

    async def step(self, s):
        kind, _, arg = s.partition(":")
        if kind == "wait":
            await self.wait_quiet()
        elif kind == "silence":
            await asyncio.sleep(float(arg))
        elif kind == "dtmf":
            self.w.write(frame(0x03, arg.encode()))
            await self.w.drain()
            print(f"   pressed {arg}")
            await asyncio.sleep(1.0)
        elif kind == "say":
            await self.say(arg)
        elif kind == "ask":
            pcm = await asyncio.to_thread(synth, self.tts, arg)
            print(f"   caller: {arg!r} (not waiting for the reply)")
            self.queue_speech(pcm)
            while self.send_q or self.t_speech_end is None:
                await asyncio.sleep(0.02)
        elif kind == "barge":
            secs, _, text = arg.partition(":")
            await self.barge(float(secs), text)

    async def say(self, text):
        pcm = await asyncio.to_thread(synth, self.tts, text)
        mark = len(self.rx)
        print(f"   caller: {text!r} ({len(pcm) / 16000:.1f} s)")
        self.queue_speech(pcm)
        while self.send_q or self.t_speech_end is None:
            await asyncio.sleep(0.02)
        t_end = self.t_speech_end
        t0 = time.monotonic()
        while len(self.rx) == mark and time.monotonic() - t0 < 30 and not self.closed:
            await asyncio.sleep(0.01)
        if len(self.rx) == mark:
            print("   NO REPLY within 30 s")
            return
        first = self.rx[mark][0]
        print(f"   >>> speech ended -> first reply audio: {(first - t_end) * 1000:.0f} ms")
        await self.wait_quiet()
        self.save_reply(mark)

    def save_reply(self, mark):
        self.n += 1
        pcm = b"".join(p for _, p in self.rx[mark:])
        path = f"{self.out}_{self.n}.wav"
        save(path, pcm)
        print(f"   agent spoke for {len(pcm) / 16000:.1f} s -> {path}")

    async def barge(self, after, text):
        pcm = await asyncio.to_thread(synth, self.tts, text)
        mark = len(self.rx)
        t0 = time.monotonic()
        while len(self.rx) == mark and time.monotonic() - t0 < 30:
            await asyncio.sleep(0.01)
        await asyncio.sleep(after)
        n_before = len(self.rx)
        print(f"   caller talks over the agent after {after} s: {text!r}")
        self.queue_speech(pcm)
        t_talk = time.monotonic()
        stopped = None
        while time.monotonic() - t_talk < 6:
            await asyncio.sleep(0.01)
            if len(self.rx) > 0 and time.monotonic() - self.rx[-1][0] > 0.15:
                stopped = self.rx[-1][0] - t_talk
                break
        if stopped is not None:
            print(f"   >>> agent went quiet {stopped * 1000:.0f} ms after the caller started talking "
                  f"({len(self.rx) - n_before} more frames)")
        else:
            print("   agent did NOT stop")
        while self.send_q:
            await asyncio.sleep(0.02)
        t_end = self.t_speech_end or time.monotonic()
        mark2 = len(self.rx)
        t1 = time.monotonic()
        while len(self.rx) == mark2 and time.monotonic() - t1 < 30:
            await asyncio.sleep(0.01)
        if len(self.rx) > mark2:
            print(f"   >>> second question ended -> first reply audio: {(self.rx[mark2][0] - t_end) * 1000:.0f} ms")
        await self.wait_quiet()
        self.save_reply(mark)


async def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=9000)
    ap.add_argument("--script", required=True)
    ap.add_argument("--tts", default="http://127.0.0.1:8078/synthesize")
    ap.add_argument("--out", default="/tmp/call_sim")
    a = ap.parse_args()
    reader, writer = await asyncio.open_connection("127.0.0.1", a.port)
    writer.write(frame(0x01, bytes(range(16))))
    sim = Sim(reader, writer, a.tts, a.out)
    tasks = [asyncio.create_task(sim.feeder()), asyncio.create_task(sim.receiver())]
    for s in a.script.split("|"):
        print(f"-- {s}")
        await sim.step(s)
        if sim.closed:
            break
    sim.closed = True
    for t in tasks:
        t.cancel()
    writer.close()


if __name__ == "__main__":
    asyncio.run(main())
