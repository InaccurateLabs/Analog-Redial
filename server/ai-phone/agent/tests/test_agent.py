"""Unit tests for the parts of the AI phone agent that need no services: python3 -m unittest discover tests"""
import array
import asyncio
import http.server
import json
import math
import sys
import tempfile
import threading
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import audiosocket as asock          # noqa: E402
import persona                       # noqa: E402
import text as txt                   # noqa: E402
from ha import HomeAssistant         # noqa: E402
from vad import Burst, Vad, rms      # noqa: E402


def tone(ms, amp, hz=300):
    n = 8 * ms
    return array.array("h", [int(amp * math.sin(2 * math.pi * hz * i / 8000)) for i in range(n)]).tobytes()


def frames(pcm):
    return [pcm[i:i + 320] for i in range(0, len(pcm) - 319, 320)]


class SplitterTest(unittest.TestCase):
    def run_all(self, pieces, stream=False, **kw):
        sp, out = txt.Splitter(**kw), []
        if stream:                                   # as the model writes it: a few characters at a time
            pieces = [t[i:i + 3] for t in pieces for i in range(0, len(t), 3)]
        for p in pieces:
            out += sp.feed(p)
        last = sp.flush()
        return out + ([last] if last else [])

    def test_sentences(self):
        self.assertEqual(self.run_all(["Hello there. ", "How are ", "you today? ", "Fine."]),
                         ["Hello there.", "How are you today?", "Fine."])

    def test_first_chunk_ends_at_a_comma(self):
        out = self.run_all(["Sure, I would be glad to help you with that, and here is how it works. Next."], stream=True)
        self.assertEqual(out[0], "Sure, I would be glad to help you with that,")   # 24+ chars, then the comma
        self.assertEqual(out[-1], "Next.")

    def test_short_first_clause_waits_for_the_sentence(self):
        self.assertEqual(self.run_all(["Sure, it is Paris."])[0], "Sure, it is Paris.")

    def test_numbers_and_abbreviations_stay_whole(self):
        self.assertEqual(self.run_all(["It is 3.5 miles. Ask Dr. Smith about it."]),
                         ["It is 3.5 miles.", "Ask Dr. Smith about it."])
        self.assertEqual(self.run_all(["It is 3.", "5 miles away. Bye."]), ["It is 3.5 miles away.", "Bye."])
        self.assertEqual(self.run_all(["It is 3.5 miles away. Bye."], stream=True), ["It is 3.5 miles away.", "Bye."])

    def test_long_run_on_is_cut(self):
        out = self.run_all(["word " * 100], max_len=100)
        self.assertTrue(all(len(c) <= 100 for c in out) and len(out) >= 4)

    def test_clean(self):
        self.assertEqual(txt.clean("**Sure!** *laughs* It's “fine” 😀 (really)"), "Sure! It's \"fine\"")
        self.assertEqual(txt.clean("1. one\n2. two"), "1. one 2. two")

    def test_hallucinations(self):
        self.assertFalse(txt.worth_answering("Thank you.", 300))
        self.assertTrue(txt.worth_answering("Thank you.", 1500))
        self.assertFalse(txt.worth_answering(".", 2000))
        self.assertTrue(txt.worth_answering("What is the weather like?", 300))


class VadTest(unittest.TestCase):
    def run_vad(self, pcm, vad=None):
        vad, events = vad or Vad(), []
        for i, f in enumerate(frames(pcm)):
            ev = vad.feed(rms(f))
            if ev:
                events.append((ev, i * 20))
        return events

    def test_speech_between_silence(self):
        pcm = tone(500, 40) + tone(1000, 4000) + tone(1500, 40)
        ev = self.run_vad(pcm)
        self.assertEqual([e[0] for e in ev], ["start", "end"])
        self.assertAlmostEqual(ev[0][1], 500 + 60, delta=60)           # noticed within 80 ms
        self.assertAlmostEqual(ev[1][1], 1500 + 700, delta=60)         # ends 700 ms after it stopped

    def test_a_click_is_not_speech(self):
        self.assertEqual(self.run_vad(tone(500, 40) + tone(40, 5000) + tone(1500, 40)), [])

    def test_a_pause_inside_a_sentence_does_not_end_it(self):
        ev = self.run_vad(tone(300, 3000) + tone(400, 40) + tone(500, 3000) + tone(1500, 40))
        self.assertEqual([e[0] for e in ev], ["start", "end"])

    def test_noisy_line_raises_the_bar(self):
        v = Vad()
        for _ in range(100):
            v.feed(900.0)                  # steady hiss
        self.assertGreater(v.threshold(), 2000)

    def test_reset_into_speech(self):
        v = Vad(end_ms=100)
        v.reset(speaking=True)
        self.assertEqual([v.feed(10.0) for _ in range(5)][-1], "end")


class BurstTest(unittest.TestCase):
    def test_choppy_speech_counts(self):
        b = Burst()
        pattern = [1, 1, 0, 1, 0, 1, 1, 0, 1, 1, 0, 1, 0, 1, 1, 1]       # 11 of 16 loud, never 3 in a row for long
        self.assertTrue(any([b.feed(x) for x in pattern]))

    def test_a_click_or_quiet_does_not(self):
        b = Burst()
        self.assertFalse(any([b.feed(x) for x in [0] * 20 + [1, 1] + [0] * 20]))

    def test_dedupe_repeated_sentences(self):
        self.assertEqual(txt.dedupe("Just tell me. Just tell me. Just tell me. Just tell me."), "Just tell me. Just tell me.")
        self.assertEqual(txt.dedupe("What time is it? Is it late?"), "What time is it? Is it late?")


class AudioSocketTest(unittest.TestCase):
    def test_round_trip(self):
        async def go():
            r = asyncio.StreamReader()
            r.feed_data(asock.frame(asock.UUID, bytes(range(16))) + asock.frame(asock.DTMF, b"#") +
                        asock.frame(asock.SLIN, b"\x01\x02" * 160) + asock.frame(asock.HANGUP))
            r.feed_eof()
            got = [await asock.read_frame(r) for _ in range(4)]
            self.assertEqual([k for k, _ in got], [asock.UUID, asock.DTMF, asock.SLIN, asock.HANGUP])
            self.assertEqual(got[1][1], b"#")
            self.assertEqual(len(got[2][1]), 320)
            with self.assertRaises(asyncio.IncompleteReadError):
                await asock.read_frame(r)
        asyncio.run(go())

    def test_wire_format(self):
        self.assertEqual(asock.frame(asock.HANGUP), b"\x00\x00\x00")
        self.assertEqual(asock.frame(asock.SLIN, b"ab"), b"\x10\x00\x02ab")


class PersonaTest(unittest.TestCase):
    def test_load(self):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / "a.toml").write_text('name = "A"\nport = 9100\nprompt = "You are A."\n')
            (Path(d) / "b.toml").write_text('name = "B"\nport = 9101\nvoice = "bf_emma"\nhouse_control = true\n')
            a, b = persona.load_all(d)
            self.assertEqual((a.name, a.port, a.voice, a.house_control), ("A", 9100, "af_sarah", False))
            self.assertEqual((b.voice, b.house_control), ("bf_emma", True))
            self.assertIn("telephone call", a.system())
            (Path(d) / "c.toml").write_text('name = "C"\nport = 9100\n')
            with self.assertRaises(ValueError):
                persona.load_all(d)

    def test_shipped_personas(self):
        for p in persona.load_all(Path(__file__).resolve().parent.parent / "personas"):
            self.assertTrue(p.prompt.strip() and p.greeting and p.port >= 9100, p.name)


class HomeAssistantTest(unittest.TestCase):
    def serve(self, reply):
        seen = {}

        class H(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                seen.update(path=self.path, auth=self.headers["Authorization"], body=body)
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(json.dumps(reply).encode())

            def log_message(self, *a):
                pass

        srv = http.server.HTTPServer(("127.0.0.1", 0), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        return f"http://127.0.0.1:{srv.server_port}", seen

    def test_command_handled(self):
        url, seen = self.serve({"response": {"response_type": "action_done",
                                             "speech": {"plain": {"speech": "Turned off the kitchen light."}}}})
        self.assertEqual(HomeAssistant(url, "tok").command("turn off the kitchen light"), "Turned off the kitchen light.")
        self.assertEqual(seen["path"], "/api/conversation/process")
        self.assertEqual(seen["auth"], "Bearer tok")
        self.assertEqual(seen["body"]["agent_id"], "conversation.home_assistant")

    def test_not_understood_falls_through(self):
        url, _ = self.serve({"response": {"response_type": "error", "data": {"code": "no_intent_match"},
                                          "speech": {"plain": {"speech": "Sorry, I couldn't understand that"}}}})
        self.assertIsNone(HomeAssistant(url, "tok").command("why is the sky blue"))

    def test_unreachable_is_not_an_error(self):
        self.assertIsNone(HomeAssistant("http://127.0.0.1:9", "tok", timeout=1).command("hello"))


if __name__ == "__main__":
    unittest.main()
