#!/usr/bin/env python3
"""Tests for redial_provisioner.py, run against a fake `asterisk` command.

    python3 -m unittest test_redial_provisioner.py
"""

import hashlib
import hmac
import http.server
import json
import os
import secrets
import sys
import tempfile
import threading
import time
import unittest
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import redial_provisioner as rp  # noqa: E402

FAKE_ASTERISK = """
import sys
existing = open(sys.argv[1]).read().split()
print("Endpoint: " + sys.argv[2] if sys.argv[2] in existing else "Unable to find object " + sys.argv[2])
"""

BOARD_A = "aaaaaaaaaaaa"
BOARD_B = "bbbbbbbbbbbb"


class ProvisionerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = self.tmp.name
        fake = os.path.join(d, "fake_asterisk.py")
        with open(fake, "w") as f:
            f.write(FAKE_ASTERISK)
        self.existing = os.path.join(d, "existing.txt")
        with open(self.existing, "w") as f:
            f.write("101 102\n")
        self.cfg_path = os.path.join(d, "config.json")
        self.secret = secrets.token_urlsafe(24)
        self.other_secret = secrets.token_urlsafe(24)
        cfg = {
            "sip_server": "pbx.example", "port": 0,
            "state_path": os.path.join(d, "state.json"),
            "pjsip_path": os.path.join(d, "pjsip_redial.conf"),
            "extensions_path": os.path.join(d, "extensions_redial.conf"),
            "permit": ["192.168.0.0/24"],
            "reload_commands": [[sys.executable, "-c", "pass"]],
            "exists_command": [sys.executable, fake, self.existing, "{number}"],
            "context": "internal",
            "keys": [
                {"id": "home", "secret": self.secret, "number_min": 1000, "number_max": 1999, "max_boards": 2},
                {"id": "friend", "secret": self.other_secret, "number_min": 2000, "number_max": 2099},
            ],
        }
        with open(self.cfg_path, "w") as f:
            json.dump(cfg, f)
        self.svc = rp.Service(self.cfg_path)
        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), rp.make_handler(self.svc))
        self.url = f"http://127.0.0.1:{self.srv.server_address[1]}"
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def tearDown(self):
        self.srv.shutdown()
        self.srv.server_close()
        self.tmp.cleanup()

    # -- helpers --

    def post(self, path, body, ident="key:home", secret=None, ts=None, nonce=None, sig=None):
        secret = self.secret if secret is None else secret
        data = json.dumps(body).encode()
        ts = str(int(time.time())) if ts is None else str(ts)
        nonce = nonce or secrets.token_hex(16)
        msg = "\n".join(["POST", path, ts, nonce, hashlib.sha256(data).hexdigest()])
        sig = sig or hmac.new(secret.encode(), msg.encode(), hashlib.sha256).hexdigest()
        req = urllib.request.Request(self.url + path, data=data, method="POST", headers={
            "Authorization": f'Redial-HMAC id="{ident}", ts="{ts}", nonce="{nonce}", sig="{sig}"'})
        try:
            with urllib.request.urlopen(req) as r:
                return r.status, json.load(r)
        except urllib.error.HTTPError as e:
            return e.code, json.load(e)

    def post_raw(self, path, body):
        """Key-signed POST that returns (status, content type, raw bytes)."""
        data = json.dumps(body).encode()
        ts, nonce = str(int(time.time())), secrets.token_hex(16)
        msg = "\n".join(["POST", path, ts, nonce, hashlib.sha256(data).hexdigest()])
        sig = hmac.new(self.secret.encode(), msg.encode(), hashlib.sha256).hexdigest()
        req = urllib.request.Request(self.url + path, data=data, method="POST", headers={
            "Authorization": f'Redial-HMAC id="key:home", ts="{ts}", nonce="{nonce}", sig="{sig}"'})
        try:
            with urllib.request.urlopen(req) as r:
                return r.status, r.headers["Content-Type"], r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.headers["Content-Type"], e.read()

    def set_cfg(self, **changes):
        with open(self.cfg_path) as f:
            cfg = json.load(f)
        cfg.update(changes)
        with open(self.cfg_path, "w") as f:
            json.dump(cfg, f)

    def fake_tts(self):
        """A stand-in for redial_tts.py: echoes the text inside a fake WAV."""
        seen = []
        langs = self.tts_langs = []

        class H(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                seen.append(body["text"])
                langs.append(body.get("lang"))
                if body["text"] == "fail":
                    data, ctype, code = b'{"error":"bad_text","message":"no audio"}', "application/json", 400
                else:
                    data, ctype, code = b"RIFF" + body["text"].encode(), "audio/wav", 200
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("X-Redial-Cache", "hit" if body["text"].startswith("cached") else "miss")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_GET(self):
                data = b'{"ok": true, "voice": "af_sarah", "voices": {"en": "af_sarah", "fr": "ff_siwis"}}'
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def log_message(self, *a):
                pass

        srv = http.server.HTTPServer(("127.0.0.1", 0), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        self.set_cfg(tts_url=f"http://127.0.0.1:{srv.server_address[1]}")
        return seen

    def register(self, number, board=BOARD_A, line=0, **kw):
        return self.post("/api/v1/register",
                         {"board_id": board, "board_name": "kitchen", "line": line, "number": number}, **kw)

    def read(self, name):
        with open(os.path.join(self.tmp.name, name)) as f:
            return f.read()

    # -- tests --

    def test_tts_off_by_default(self):
        status, _, body = self.post_raw("/api/v1/tts", {"text": "hello"})
        self.assertEqual((status, json.loads(body)["error"]), (503, "tts_unavailable"))
        with urllib.request.urlopen(self.url + "/api/v1/info") as r:
            self.assertFalse(json.load(r)["tts"])

    def test_tts_returns_audio_and_checks_text(self):
        seen = self.fake_tts()
        status, ctype, body = self.post_raw("/api/v1/tts", {"text": "  Leave a   message. "})
        self.assertEqual((status, ctype, body), (200, "audio/wav", b"RIFFLeave a message."))
        self.assertEqual(seen, ["Leave a message."])
        self.assertTrue(self.post("/api/v1/status", {})[1]["tts"])

        status, _, body = self.post_raw("/api/v1/tts", {"text": "x" * 501})
        self.assertEqual((status, json.loads(body)["error"]), (400, "bad_text"))
        status, _, body = self.post_raw("/api/v1/tts", {"text": "fail"})
        self.assertEqual((status, json.loads(body)["message"]), (400, "no audio"))
        for i in range(30):   # no cap on how many a board makes
            self.assertEqual(self.post_raw("/api/v1/tts", {"text": "phrase %d" % i})[0], 200)

    def test_tts_in_parts(self):
        seen = self.fake_tts()
        text = "a long clip " * 10
        whole = []
        start = 0
        while True:
            status, _, part = self.post_raw("/api/v1/tts", {"text": text, "start": start, "length": 16})
            self.assertEqual(status, 200)
            whole.append(part)
            start += len(part)
            total = int.from_bytes(b"".join(whole)[4:8], "little") + 8 if start >= 8 else None
            if total is not None and start >= total:
                break
        wav = b"".join(whole)
        self.assertEqual(len(wav), total)
        self.assertEqual(wav[8:], (b"RIFF" + " ".join(text.split()).encode())[8:])
        self.assertEqual(len(seen), 1)   # rendered once, the rest from the provisioner's copy
        status, _, body = self.post_raw("/api/v1/tts", {"text": text, "start": total, "length": 16})
        self.assertEqual((status, json.loads(body)["error"]), (400, "bad_range"))
        for bad in ({"start": -1, "length": 16}, {"start": 0, "length": 0}, {"start": "0", "length": 16},
                    {"start": 0, "length": 10 ** 7}):
            status, _, body = self.post_raw("/api/v1/tts", {"text": text, **bad})
            self.assertEqual((status, json.loads(body)["error"]), (400, "bad_range"))

    def test_tts_voice_is_reported(self):
        self.fake_tts()
        with urllib.request.urlopen(self.url + "/api/v1/info") as r:
            info = json.load(r)
        self.assertEqual(info["tts_voice"], "af_sarah")
        self.assertEqual(info["tts_voices"], {"en": "af_sarah", "fr": "ff_siwis"})

    def test_tts_language(self):
        self.fake_tts()
        self.assertEqual(self.post_raw("/api/v1/tts", {"text": "bonjour", "lang": "fr"})[0], 200)
        self.assertEqual(self.post_raw("/api/v1/tts", {"text": "hello"})[0], 200)
        self.assertEqual(self.tts_langs, ["fr", "en"])
        status, _, body = self.post_raw("/api/v1/tts", {"text": "x", "lang": "../x"})
        self.assertEqual((status, json.loads(body)["error"]), (400, "bad_lang"))
        # The same words in two languages are two clips, in parts too.
        a = self.post_raw("/api/v1/tts", {"text": "taxi", "lang": "fr", "start": 0, "length": 16})
        b = self.post_raw("/api/v1/tts", {"text": "taxi", "start": 0, "length": 16})
        self.assertEqual((a[0], b[0]), (200, 200))
        self.assertEqual(self.tts_langs[-2:], ["fr", "en"])

    def test_tts_board_token_and_revoked_key(self):
        self.fake_tts()
        token = self.register("1005")[1]["board_token"]
        status, _ = self.post("/api/v1/status", {}, ident=f"board:{BOARD_A}", secret=token)
        self.assertEqual(status, 200)
        self.set_cfg(keys=[{"id": "friend", "secret": self.other_secret}])
        data = json.dumps({"text": "hi"}).encode()
        ts, nonce = str(int(time.time())), secrets.token_hex(16)
        msg = "\n".join(["POST", "/api/v1/tts", ts, nonce, hashlib.sha256(data).hexdigest()])
        sig = hmac.new(token.encode(), msg.encode(), hashlib.sha256).hexdigest()
        req = urllib.request.Request(self.url + "/api/v1/tts", data=data, method="POST", headers={
            "Authorization": f'Redial-HMAC id="board:{BOARD_A}", ts="{ts}", nonce="{nonce}", sig="{sig}"'})
        with self.assertRaises(urllib.error.HTTPError) as cm:
            urllib.request.urlopen(req)
        self.assertEqual(cm.exception.code, 403)

    def test_info_needs_no_auth(self):
        with urllib.request.urlopen(self.url + "/api/v1/info") as r:
            info = json.load(r)
        self.assertEqual(info["sip_server"], "pbx.example")
        self.assertLess(abs(info["server_time"] - time.time()), 5)

    def test_check_free_taken_and_range(self):
        self.assertEqual(self.post("/api/v1/check", {"number": "1005"})[1]["reason"], "free")
        with open(self.existing, "a") as f:
            f.write("1006\n")
        self.assertEqual(self.post("/api/v1/check", {"number": "1006"})[1]["reason"], "taken")
        status, out = self.post("/api/v1/check", {"number": "2005"})
        self.assertEqual((status, out["error"]), (400, "out_of_range"))
        status, out = self.post("/api/v1/check", {"number": "10; reboot"})
        self.assertEqual((status, out["error"]), (400, "bad_number"))

    def test_register_issues_token_and_writes_asterisk_config(self):
        status, out = self.register("1005")
        self.assertEqual(status, 200)
        self.assertEqual(out["username"], "1005")
        self.assertEqual(out["sip_server"], "pbx.example")
        self.assertIn("board_token", out)
        pj = self.read("pjsip_redial.conf")
        self.assertIn("[1005]\ntype=endpoint", pj)
        self.assertIn(f"password={out['password']}", pj)
        self.assertIn('callerid="kitchen Line 1" <1005>', pj)
        self.assertIn("deny=0.0.0.0/0.0.0.0\npermit=192.168.0.0/24", pj)
        ext = self.read("extensions_redial.conf")
        self.assertIn("[internal]\nexten => 1005,1,Dial(PJSIP/1005,30)", ext)
        self.assertIn("context=internal", pj)
        self.assertNotIn("transport=", pj)
        self.assertEqual(os.stat(os.path.join(self.tmp.name, "state.json")).st_mode & 0o777, 0o600)

        tok = out["board_token"]
        status, again = self.register("1005", ident=f"board:{BOARD_A}", secret=tok)
        self.assertEqual(status, 200)
        self.assertEqual(again["password"], out["password"])
        self.assertNotIn("board_token", again)
        status, st = self.post("/api/v1/status", {}, ident=f"board:{BOARD_A}", secret=tok)
        self.assertEqual(st["numbers"], [{"line": 0, "number": "1005"}])
        self.assertEqual((st["number_min"], st["number_max"]), (1000, 1999))
        status, st = self.post("/api/v1/status", {}, ident="key:friend", secret=self.other_secret)
        self.assertEqual((status, st["number_min"], st["number_max"], st["numbers"]), (200, 2000, 2099, []))
        self.assertEqual(self.post("/api/v1/check", {"number": "1005"},
                                   ident=f"board:{BOARD_A}", secret=tok)[1]["reason"], "yours")

    def test_number_belongs_to_one_board(self):
        self.register("1005")
        status, out = self.register("1005", board=BOARD_B)
        self.assertEqual((status, out["error"]), (409, "taken"))
        status, out = self.register("101")
        self.assertEqual((status, out["error"]), (400, "out_of_range"))

    def test_changing_a_lines_number_releases_the_old_one(self):
        tok = self.register("1005")[1]["board_token"]
        self.register("1007", ident=f"board:{BOARD_A}", secret=tok)
        pj = self.read("pjsip_redial.conf")
        self.assertIn("[1007]", pj)
        self.assertNotIn("[1005]", pj)
        status, out = self.register("1007", line=1, ident=f"board:{BOARD_A}", secret=tok)
        self.assertEqual((status, out["error"]), (409, "other_line"))

    def test_release_needs_board_token(self):
        tok = self.register("1005")[1]["board_token"]
        status, out = self.post("/api/v1/release", {"line": 0})
        self.assertEqual((status, out["error"]), (403, "board_only"))
        status, out = self.post("/api/v1/release", {"line": 0}, ident=f"board:{BOARD_A}", secret=tok)
        self.assertEqual(out["released"], ["1005"])
        self.assertNotIn("[1005]", self.read("pjsip_redial.conf"))

    def test_board_cannot_switch_keys_and_tokens_are_board_bound(self):
        tok = self.register("1005")[1]["board_token"]
        status, out = self.register("2005", ident="key:friend", secret=self.other_secret)
        self.assertEqual((status, out["error"]), (409, "board_other_key"))
        status, out = self.register("1006", board=BOARD_B, ident=f"board:{BOARD_A}", secret=tok)
        self.assertEqual((status, out["error"]), (403, "wrong_board"))

    def test_key_board_limit(self):
        self.register("1005", board="000000000001")
        self.register("1006", board="000000000002")
        status, out = self.register("1007", board="000000000003")
        self.assertEqual((status, out["error"]), (403, "key_full"))

    def test_auth_failures(self):
        status, out = self.post("/api/v1/check", {"number": "1005"}, sig="00" * 32)
        self.assertEqual((status, out["error"]), (401, "bad_signature"))
        status, out = self.post("/api/v1/check", {"number": "1005"}, secret="wrong-secret-xxxxxx")
        self.assertEqual(out["error"], "bad_signature")
        status, out = self.post("/api/v1/check", {"number": "1005"}, ident="key:nobody")
        self.assertEqual(out["error"], "unknown_id")
        status, out = self.post("/api/v1/check", {"number": "1005"}, ts=int(time.time()) - 3600)
        self.assertEqual(out["error"], "stale")
        self.assertIn("server_time", out)
        nonce = secrets.token_hex(16)
        self.assertEqual(self.post("/api/v1/check", {"number": "1005"}, nonce=nonce)[0], 200)
        status, out = self.post("/api/v1/check", {"number": "1005"}, nonce=nonce)
        self.assertEqual(out["error"], "replay")

    def test_repeated_auth_failures_are_rate_limited(self):
        for _ in range(rp.RATE_MAX_AUTH_FAILURES):
            self.post("/api/v1/check", {"number": "1005"}, sig="00" * 32)
        status, out = self.post("/api/v1/check", {"number": "1005"}, sig="00" * 32)
        self.assertEqual((status, out["error"]), (429, "rate_limited"))

    def test_passthrough_off_by_default(self):
        self.register("1005")
        ext = self.read("extensions_redial.conf")
        self.assertIn("exten => 1005,1,Dial(PJSIP/1005,30)\n same => n,Hangup()", ext)
        self.assertNotIn("DISA", ext)
        self.assertNotIn("REDIAL_PT", ext)
        self.assertIn("dtmf_mode=rfc4733", self.read("pjsip_redial.conf"))

    def test_passthrough_regenerate_adds_dial_tone_context(self):
        self.register("1005")
        rp.main(["regenerate", "--config", self.cfg_path, "--passthrough"])
        ext = self.read("extensions_redial.conf")
        self.assertIn("exten => 1005,1,Dial(PJSIP/1005,30)\n"
                      ' same => n,GotoIf($["${REDIAL_PT}"="1"]?redial-status,${DIALSTATUS},1)\n'
                      " same => n,Hangup()", ext)
        self.assertIn("exten => dialtone,1,Answer()", ext)
        self.assertIn(" same => n,Set(__REDIAL_PT=1)", ext)
        self.assertIn(" same => n,DISA(no-password,internal-out)", ext)
        self.assertIn("[internal-out]\ninclude => internal", ext)
        self.assertIn("[redial-status]\nexten => BUSY,1,Playtones(busy)", ext)
        self.assertIn("exten => _[A-Z].,1,Playtones(congestion)", ext)

        self.assertIn(" same => n,Set(TIMEOUT(digit)=4)", ext)

        rp.main(["regenerate", "--config", self.cfg_path, "--passthrough", "--hotline", "tone-1",
                 "--digit-timeout", "6"])
        ext = self.read("extensions_redial.conf")
        self.assertIn("exten => tone-1,1,Answer()", ext)
        self.assertIn(" same => n,Set(TIMEOUT(digit)=6)", ext)
        with self.assertRaises(SystemExit):
            rp.main(["regenerate", "--config", self.cfg_path, "--passthrough", "--hotline", "bad name"])
        with self.assertRaises(SystemExit):
            rp.main(["regenerate", "--config", self.cfg_path, "--passthrough", "--digit-timeout", "1"])

    def test_passthrough_from_config_and_server_override(self):
        with open(self.cfg_path) as f:
            raw = json.load(f)
        raw["passthrough_hotline"] = "has space"
        with open(self.cfg_path, "w") as f:
            json.dump(raw, f)
        with self.assertRaises(SystemExit):
            rp.load_config(self.cfg_path)
        raw["passthrough_hotline"] = "dialtone"
        raw["passthrough"] = True
        with open(self.cfg_path, "w") as f:
            json.dump(raw, f)
        self.register("1005")
        self.assertIn("DISA(no-password,internal-out)", self.read("extensions_redial.conf"))

        # A command-line override outlives the per-request config reload.
        raw["passthrough"] = False
        with open(self.cfg_path, "w") as f:
            json.dump(raw, f)
        svc = rp.Service(self.cfg_path, {"passthrough": True})
        svc.reload_config()
        self.assertTrue(svc.cfg["passthrough"])

    def test_admin_commands_share_state_with_the_server(self):
        self.register("1005")
        rp.main(["release", "--config", self.cfg_path, "1005"])
        self.assertNotIn("[1005]", self.read("pjsip_redial.conf"))
        self.assertEqual(self.post("/api/v1/check", {"number": "1005"})[1]["reason"], "free")
        rp.main(["add-key", "--config", self.cfg_path, "newbie", "--min", "3000", "--max", "3099"])
        with open(self.cfg_path) as f:
            new = next(k for k in json.load(f)["keys"] if k["id"] == "newbie")
        status, _ = self.register("3001", board=BOARD_B, ident="key:newbie", secret=new["secret"])
        self.assertEqual(status, 200)


    # -- firewall allowlist (hello) --

    def allow_log(self):
        """Points allow_command at a script that appends each address to a file."""
        log = os.path.join(self.tmp.name, "allowed.txt")
        self.set_cfg(allow_command=[sys.executable, "-c",
                                    "import sys; open(sys.argv[1], 'a').write(sys.argv[2] + '\\n')",
                                    log, "{ip}"])
        return log

    def read_log(self, log):
        return open(log).read().split() if os.path.exists(log) else []

    def test_hello_without_allow_command(self):
        status, out = self.post("/api/v1/hello", {})
        self.assertEqual(status, 200)
        self.assertEqual(out["allowed"], False)
        self.assertEqual(out["ip"], "127.0.0.1")

    def test_hello_adds_address_every_time(self):
        log = self.allow_log()
        status, out = self.post("/api/v1/hello", {})
        self.assertEqual((status, out["allowed"]), (200, True))
        status, out = self.post("/api/v1/hello", {})
        self.assertEqual((status, out["allowed"]), (200, True))
        self.assertEqual(self.read_log(log), ["127.0.0.1", "127.0.0.1"])

    def test_register_adds_address(self):
        log = self.allow_log()
        status, _ = self.post("/api/v1/register", {"board_id": BOARD_A, "board_name": "a", "line": 0, "number": "1005"})
        self.assertEqual(status, 200)
        self.assertEqual(self.read_log(log), ["127.0.0.1"])

    def test_hello_needs_valid_signature(self):
        log = self.allow_log()
        status, out = self.post("/api/v1/hello", {}, secret="wrong-secret-wrong-secret")
        self.assertEqual(status, 401)
        status, out = self.post("/api/v1/hello", {}, ident="board:cccccccccccc")
        self.assertEqual(status, 401)
        self.assertEqual(self.read_log(log), [])

    def test_hello_from_board_and_failed_command(self):
        status, reg = self.post("/api/v1/register", {"board_id": BOARD_A, "board_name": "a", "line": 0, "number": "1005"})
        token = reg["board_token"]
        self.set_cfg(allow_command=[sys.executable, "-c", "import sys; sys.exit(1)"])
        status, out = self.post("/api/v1/hello", {}, ident=f"board:{BOARD_A}", secret=token)
        self.assertEqual((status, out["allowed"]), (200, False))


    def test_reserved_numbers_are_never_handed_out(self):
        self.set_cfg(reserved=["1234"])
        status, out = self.post("/api/v1/register", {"board_id": BOARD_A, "board_name": "a", "line": 0, "number": "1234"})
        self.assertEqual((status, out["error"]), (409, "taken"))
        status, out = self.post("/api/v1/check", {"number": "1234"})
        self.assertEqual(status, 409)


    # -- circles --

    def board(self, board_id, number, key="home"):
        """Registers a number for a board with an enrollment key; returns its token."""
        secret = self.secret if key == "home" else self.other_secret
        status, out = self.post("/api/v1/register", {"board_id": board_id, "board_name": "b" + board_id[:3],
                                                     "line": 0, "number": number},
                                ident=f"key:{key}", secret=secret)
        self.assertEqual(status, 200, out)
        return out["board_token"]

    def as_board(self, board_id, token, path, body):
        return self.post(path, body, ident=f"board:{board_id}", secret=token)

    def contexts(self):
        """{context: [numbers it can Dial]} from the generated extensions file."""
        ctx, out = None, {}
        for line in open(os.path.join(self.tmp.name, "extensions_redial.conf")):
            line = line.strip()
            if line.startswith("["):
                ctx = line[1:-1]
                out[ctx] = []
            elif line.startswith("exten => ") and "Dial(" in line:
                out[ctx].append(line.split("=>")[1].split(",")[0].strip())
        return out

    def test_circles_off_by_default(self):
        tok = self.board(BOARD_A, "1005")
        status, out = self.as_board(BOARD_A, tok, "/api/v1/circle/create", {"name": "x"})
        self.assertEqual((status, out["error"]), (404, "circles_off"))
        self.assertIn("internal", self.contexts())

    def test_households_and_circles(self):
        self.set_cfg(circles=True)
        ta = self.board(BOARD_A, "1005")                  # home
        tb = self.board(BOARD_B, "1006")                  # home: same household as A
        tc = self.board("cccccccccccc", "2001", "friend") # another household
        ctx = self.contexts()
        self.assertEqual(sorted(ctx[f"redial-b-{BOARD_A}"]), ["1005", "1006"])
        self.assertEqual(ctx["redial-b-cccccccccccc"], ["2001"])
        pj = open(os.path.join(self.tmp.name, "pjsip_redial.conf")).read()
        self.assertIn("context=redial-b-cccccccccccc", pj)
        ext = open(os.path.join(self.tmp.name, "extensions_redial.conf")).read()
        block = ext.split(f"[redial-b-{BOARD_A}]")[1].split("\n\n")[0]
        self.assertTrue(block.rstrip().endswith("include => redial-noservice"), block)
        nos = ext.split("[redial-noservice]")[1].split("\n\n")[0]
        self.assertNotIn("Answer()", nos)            # a wrong number is never answered
        self.assertIn("Playback(ss-noservice,noanswer)", nos)
        self.assertIn("Hangup(1)", nos)

        status, c = self.as_board(BOARD_A, ta, "/api/v1/circle/create", {"name": "Phone club!"})
        self.assertEqual((status, c["name"]), (200, "Phone club"))
        status, inv = self.as_board(BOARD_A, ta, "/api/v1/circle/invite", {"circle": c["id"]})
        self.assertEqual(status, 200)
        self.assertRegex(inv["code"], r"^[A-Z2-9]{4}-[A-Z2-9]{4}$")
        status, j = self.as_board("cccccccccccc", tc, "/api/v1/circle/join", {"code": inv["code"].lower()})
        self.assertEqual((status, j["id"]), (200, c["id"]))
        ctx = self.contexts()
        self.assertEqual(sorted(ctx["redial-b-cccccccccccc"]), ["1005", "2001"])   # A, not B
        self.assertEqual(sorted(ctx[f"redial-b-{BOARD_A}"]), ["1005", "1006", "2001"])
        self.assertEqual(sorted(ctx[f"redial-b-{BOARD_B}"]), ["1005", "1006"])   # B isn't in the circle

        status, st = self.as_board("cccccccccccc", tc, "/api/v1/status", {})
        self.assertEqual([m["numbers"] for m in st["circles"][0]["members"]], [["2001"], ["1005"]])
        self.assertTrue(st["circles"][0]["members"][0]["me"])

        status, out = self.as_board(BOARD_B, tb, "/api/v1/circle/join", {"code": inv["code"]})
        self.assertEqual((status, out["error"]), (404, "bad_code"))               # used up
        status, out = self.as_board(BOARD_B, tb, "/api/v1/circle/invite", {"circle": c["id"]})
        self.assertEqual((status, out["error"]), (404, "no_circle"))              # not a member

        status, _ = self.as_board(BOARD_A, ta, "/api/v1/circle/leave", {"circle": c["id"]})
        self.assertEqual(status, 200)
        self.assertEqual(self.contexts()["redial-b-cccccccccccc"], ["2001"])
        status, _ = self.as_board("cccccccccccc", tc, "/api/v1/circle/leave", {"circle": c["id"]})
        with rp.locked_state(self.svc.cfg) as st:
            self.assertEqual(st["circles"], {})                                    # empty circles go away

    def test_line_labels_and_circle_listing(self):
        self.set_cfg(circles=True)
        ta = self.board(BOARD_A, "1005")
        tc = self.board("cccccccccccc", "2001", "friend")
        _, c = self.as_board(BOARD_A, ta, "/api/v1/circle/create", {"name": "club"})
        _, inv = self.as_board(BOARD_A, ta, "/api/v1/circle/invite", {"circle": c["id"]})
        self.as_board("cccccccccccc", tc, "/api/v1/circle/join", {"code": inv["code"]})

        status, out = self.as_board(BOARD_A, ta, "/api/v1/label", {"line": 0, "label": " Sam's  garage <b>"})
        self.assertEqual((status, out["number"], out["label"]), (200, "1005", "Sam's garage b"))
        pj = open(os.path.join(self.tmp.name, "pjsip_redial.conf")).read()
        self.assertIn('callerid="Sam\'s garage b" <1005>', pj)                 # caller ID too
        status, out = self.as_board(BOARD_A, ta, "/api/v1/label", {"line": 1, "label": "x"})
        self.assertEqual((status, out["error"]), (404, "no_number"))
        _, st = self.as_board("cccccccccccc", tc, "/api/v1/status", {})
        them = [m for m in st["circles"][0]["members"] if not m["me"]]
        self.assertEqual([(m["numbers"], m["labels"]) for m in them], [(["1005"], {"1005": "Sam's garage b"})])
        self.assertNotIn("listed", them[0])                            # only shown for this board

        # register keeps the label unless it sends a new one
        _, out = self.as_board(BOARD_A, ta, "/api/v1/register",
                               {"board_id": BOARD_A, "line": 0, "number": "1005", "board_name": "A"})
        self.assertEqual(out["label"], "Sam's garage b")
        _, out = self.as_board(BOARD_A, ta, "/api/v1/register",
                               {"board_id": BOARD_A, "line": 0, "number": "1005", "label": "Max"})
        self.assertEqual(out["label"], "Max")

        self.as_board(BOARD_A, ta, "/api/v1/circle/member", {"circle": c["id"], "listed": False})
        _, st = self.as_board("cccccccccccc", tc, "/api/v1/status", {})
        self.assertEqual([m["numbers"] for m in st["circles"][0]["members"]], [["2001"]])   # A hidden
        self.assertIn("1005", self.contexts()["redial-b-cccccccccccc"])                     # still callable
        _, st = self.as_board(BOARD_A, ta, "/api/v1/status", {})
        me = st["circles"][0]["members"][0]
        self.assertEqual((me["me"], me["listed"]), (True, False))

        self.as_board(BOARD_A, ta, "/api/v1/circle/leave", {"circle": c["id"]})
        with rp.locked_state(self.svc.cfg) as s:
            self.assertNotIn(BOARD_A, s["circles"][c["id"]].get("info", {}))

    def test_bad_invite_codes_are_rate_limited(self):
        self.set_cfg(circles=True)
        ta = self.board(BOARD_A, "1005")
        for _ in range(rp.RATE_MAX_AUTH_FAILURES + 1):
            status, out = self.as_board(BOARD_A, ta, "/api/v1/circle/join", {"code": "ABCD-EFGH"})
        self.assertEqual(status, 429)

    def test_admin_circle_commands(self):
        self.set_cfg(circles=True)
        ta = self.board(BOARD_A, "1005")
        tc = self.board("cccccccccccc", "2001", "friend")
        _, c = self.as_board(BOARD_A, ta, "/api/v1/circle/create", {"name": "club"})
        _, inv = self.as_board(BOARD_A, ta, "/api/v1/circle/invite", {"circle": c["id"]})
        self.as_board("cccccccccccc", tc, "/api/v1/circle/join", {"code": inv["code"]})
        rp.main(["circle-remove", "--config", self.cfg_path, c["id"], "cccccccccccc"])
        self.assertEqual(self.contexts()["redial-b-cccccccccccc"], ["2001"])
        rp.main(["revoke-board", "--config", self.cfg_path, BOARD_A])
        with rp.locked_state(self.svc.cfg) as st:
            self.assertEqual(st["circles"], {})


if __name__ == "__main__":
    unittest.main()
