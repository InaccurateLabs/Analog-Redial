#!/usr/bin/env python3
"""Analog Redial VoIP provisioner.

A small HTTP service that runs next to Asterisk and lets Analog Redial boards
claim a phone number from their own web UI: check whether a number is free,
register it (the service creates the SIP account and hands back the
credentials), and release it again.

Standard library only. One file holds the server, the admin commands and a
test client:

    redial_provisioner.py serve    --config CONFIG
    redial_provisioner.py add-key  --config CONFIG ID [--min N --max N ...]
    redial_provisioner.py list     --config CONFIG
    redial_provisioner.py release  --config CONFIG NUMBER
    redial_provisioner.py revoke-board --config CONFIG BOARD_ID
    redial_provisioner.py regenerate   --config CONFIG [--passthrough [--hotline NAME] [--digit-timeout S]]
    redial_provisioner.py client --url URL --key ID.SECRET check|register|release ...

Protocol (version 1), all bodies JSON:

    GET  /api/v1/info                      no auth
    POST /api/v1/check     {number}        key or board auth
    POST /api/v1/register  {board_id, board_name, line, number}
                                           key or board auth
    POST /api/v1/release   {line}          board auth
    POST /api/v1/status    {}              key or board auth
    POST /api/v1/tts       {text, [lang], [start, length]}
                                           key or board auth; answers audio/wav
                                           (8 kHz mu-law) when TTS is set up;
                                           with start/length, just those bytes

Every POST carries

    Authorization: Redial-HMAC id="key:<key_id>"|"board:<board_id>",
                   ts="<unix seconds>", nonce="<random hex>", sig="<hex>"

where sig = HMAC-SHA256(secret, METHOD "\n" PATH "\n" ts "\n" nonce "\n"
hex(SHA-256(body))). The secret never crosses the network; a timestamp
window plus a nonce cache stops replays. Clients without a set clock take
server_time from /api/v1/info.

SIP pass-through: with "passthrough": true in the config (or --passthrough
on serve/regenerate), the generated dial plan also gets a dial-tone extension
("passthrough_hotline", default "dialtone") that answers with Asterisk's
DISA(), for boards whose lines are set to let the server handle dialed numbers
(Settings -> VOIP -> Dialing mode). Busy and unreachable numbers then play busy
or congestion to those callers before hanging up.

Plain HTTP is fine on a LAN. On the internet, put this behind an HTTPS
reverse proxy: the register response carries a SIP password.
"""

import argparse
import contextlib
import fcntl
import hashlib
import hmac
import http.server
import ipaddress
import json
import os
import re
import secrets
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

PROTOCOL_VERSION = 1
CLOCK_SKEW_S = 300
MAX_BODY = 4096
RATE_WINDOW_S = 300
RATE_MAX_REQUESTS = 120
RATE_MAX_AUTH_FAILURES = 10

KEY_ID_RE = re.compile(r"^[a-z0-9][a-z0-9-]{0,31}$")
BOARD_ID_RE = re.compile(r"^[0-9a-f]{12}$")
NUMBER_RE = re.compile(r"^[1-9][0-9]{1,9}$")
HOTLINE_RE = re.compile(r"^[A-Za-z0-9_-]{1,31}$")
NONCE_RE = re.compile(r"^[0-9a-f]{16,64}$")
AUTH_RE = re.compile(r'(\w+)="([^"]*)"')
CIRCLE_ID_RE = re.compile(r"^c[0-9a-f]{8}$")
INVITE_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"   # no 0/O, 1/I
NOSERVICE_CONTEXT = "redial-noservice"

DEFAULT_CONFIG = {
    "name": "Analog Redial VoIP",
    "listen": "0.0.0.0",
    "port": 8077,
    "sip_server": "",
    "sip_port": 5060,
    "state_path": "/var/lib/redial-provisioner/state.json",
    "pjsip_path": "/etc/asterisk/redial/pjsip.conf",
    "extensions_path": "/etc/asterisk/redial/extensions.conf",
    "context": "rotary",
    "transport": "",
    "codecs": "ulaw,alaw",
    # SIP pass-through (see the module docstring): a DISA dial-tone extension.
    "passthrough": False,
    "passthrough_hotline": "dialtone",
    "passthrough_digit_timeout": 4,   # seconds DISA waits after a digit
    "permit": [],
    "max_lines_per_board": 2,
    "reload_commands": [["asterisk", "-rx", "pjsip reload"],
                        ["asterisk", "-rx", "dialplan reload"]],
    "exists_command": ["asterisk", "-rx", "pjsip show endpoint {number}"],
    "trust_forwarded_for": False,
    # Text-to-speech (redial_tts.py, installed with install.sh --with-tts). "" = off.
    "tts_url": "",
    "tts_max_chars": 500,
    # Firewall allowlist (internet servers). Run with the caller's address on
    # every signed /hello and on each successful /register, e.g.
    # ["/usr/sbin/ipset", "add", "-exist", "redial-sip", "{ip}", "timeout", "1209600"].
    # [] = off. Run every time (boards say hello about once a day), so an entry
    # removed by hand comes back on the next hello.
    "allow_command": [],
    # Numbers the dialplan uses itself (test numbers, services): never handed out.
    "reserved": [],
    # Circles (internet servers): each board can call only its own household (the boards
    # enrolled with the same key), the members of its circles, and the numbers in
    # `context` (test numbers, services). false = every board can call every number.
    "circles": False,
    "invite_days": 7,
    # Admin web page (redial_admin.py) on 127.0.0.1:admin_port; 0 = off. Password:
    # `set-admin-password`. public_url = the address boards use, for invite messages
    # ("" = https://<sip_server>).
    "admin_port": 8079,
    "admin_password_hash": "",
    "public_url": "",
    "max_circles_per_board": 8,
    "keys": [],
}


class ApiError(Exception):
    def __init__(self, status, code, message, **extra):
        super().__init__(message)
        self.status, self.code, self.message, self.extra = status, code, message, extra


# ---------------------------------------------------------------- config/state

def load_config(path):
    with open(path) as f:
        cfg = dict(DEFAULT_CONFIG)
        cfg.update(json.load(f))
    if not cfg["sip_server"]:
        raise SystemExit(f"{path}: sip_server is not set")
    for k in cfg["keys"]:
        if not KEY_ID_RE.match(k.get("id", "")) or len(k.get("secret", "")) < 16:
            raise SystemExit(f"{path}: bad key entry {k.get('id')!r}")
    for net in cfg["permit"]:
        ipaddress.ip_network(net, strict=False)
    if not HOTLINE_RE.match(str(cfg["passthrough_hotline"])):
        raise SystemExit(f"{path}: passthrough_hotline: 1-31 letters, digits, - and _")
    if not digit_timeout_ok(cfg["passthrough_digit_timeout"]):
        raise SystemExit(f"{path}: passthrough_digit_timeout: whole seconds, 2 to 15")
    return cfg


def digit_timeout_ok(v):
    return isinstance(v, int) and not isinstance(v, bool) and 2 <= v <= 15


def write_atomic(path, text, mode=0o640):
    """Write via a temp file + rename, keeping the directory owner's uid/gid
    when run as root so admin commands don't leave root-owned files the
    service user can no longer replace."""
    d = os.path.dirname(os.path.abspath(path))
    fd, tmp = tempfile.mkstemp(dir=d, prefix=".tmp-")
    try:
        with os.fdopen(fd, "w") as f:
            f.write(text)
        os.chmod(tmp, mode)
        if os.geteuid() == 0:
            st = os.stat(path) if os.path.exists(path) else os.stat(d)
            os.chown(tmp, st.st_uid, st.st_gid)
        os.replace(tmp, path)
    except BaseException:
        with contextlib.suppress(FileNotFoundError):
            os.unlink(tmp)
        raise


@contextlib.contextmanager
def locked_state(cfg):
    """Load, yield and (if changed) save the state file under an exclusive
    lock shared by the server and the admin commands."""
    path = cfg["state_path"]
    lock_path = path + ".lock"
    if not os.path.exists(lock_path):
        open(lock_path, "a").close()
        if os.geteuid() == 0:
            st = os.stat(os.path.dirname(os.path.abspath(lock_path)))
            os.chown(lock_path, st.st_uid, st.st_gid)
    with open(lock_path, "a") as lockf:
        fcntl.flock(lockf, fcntl.LOCK_EX)
        try:
            state = {"boards": {}, "numbers": {}, "circles": {}, "invites": {}}
            if os.path.exists(path):
                with open(path) as f:
                    state.update(json.load(f))
            before = json.dumps(state, sort_keys=True)
            yield state
            if json.dumps(state, sort_keys=True) != before:
                write_atomic(path, json.dumps(state, indent=2, sort_keys=True) + "\n", 0o600)
        finally:
            fcntl.flock(lockf, fcntl.LOCK_UN)


# ------------------------------------------------------------- asterisk side

def invite_hash(code):
    return hashlib.sha256(code.encode()).hexdigest()


def board_context(cfg, board_id):
    return f"redial-b-{board_id}" if cfg["circles"] else cfg["context"]


def household(state, board_id):
    """Boards enrolled with the same key as this one (itself included)."""
    key = state["boards"].get(board_id, {}).get("key_id")
    return {b for b, v in state["boards"].items() if v.get("key_id") == key}


def circles_of(state, board_id):
    return {cid: c for cid, c in state.get("circles", {}).items() if board_id in c["members"]}


LABEL_RE = re.compile(r"[^A-Za-z0-9 '&.,()_-]")


def clean_label(text):
    """A line's name (e.g. "Max" or "Sam's garage"): short, plain text, set on
    the board next to the number. Shown to the household and circles, and as
    caller ID."""
    return re.sub(r"\s+", " ", LABEL_RE.sub("", str(text or ""))).strip()[:24]


def labels_of(state, board_id):
    """{number: name} for this board's lines that have a name."""
    return {n: v["label"] for n, v in state["numbers"].items()
            if v["board_id"] == board_id and v.get("label")}


def member_info(circle, board_id):
    """{"listed": bool} for a board in a circle. Listed (the default) members
    are shown to the rest of the circle; an unlisted one can still call and be
    called, but the others don't see it in their list."""
    i = circle.get("info", {}).get(board_id, {})
    return {"listed": i.get("listed", True)}


def set_member_info(circle, board_id, listed):
    circle.setdefault("info", {}).setdefault(board_id, {})["listed"] = bool(listed)


def remove_member(circle, board_id):
    if board_id in circle["members"]:
        circle["members"].remove(board_id)
    circle.get("info", {}).pop(board_id, None)


def reachable_boards(state, board_id):
    """The boards this board may call: its household and its circles."""
    boards = household(state, board_id)
    for c in circles_of(state, board_id).values():
        boards.update(c["members"])
    return boards


def numbers_of(state, board_id):
    return sorted((n for n, v in state["numbers"].items() if v["board_id"] == board_id), key=int)


def render_pjsip(cfg, state):
    out = ["; Generated by redial_provisioner.py -- do not edit by hand.",
           "; Changes are made with the provisioner (see its 'list'/'release').", ""]
    for number in sorted(state["numbers"], key=int):
        n = state["numbers"][number]
        board = state["boards"].get(n["board_id"], {})
        label = re.sub(r"[^A-Za-z0-9 _-]", "", board.get("name", "")) or n["board_id"]
        label = f"{label} Line {n['line'] + 1}"   # people count lines from 1; the protocol from 0
        if n.get("label"):                    # the line's own name, set on the board
            label = re.sub(r"[^A-Za-z0-9 '&.,()_-]", "", n["label"])
        # qualify_frequency: an OPTIONS every 25 s keeps the board's home NAT
        # mapping open, so calls to it arrive between registrations.
        out += [f"[{number}]", "type=aor", "max_contacts=1", "remove_existing=yes",
                "qualify_frequency=25", "",
                f"[{number}]", "type=auth", "auth_type=userpass",
                f"username={number}", f"password={n['password']}", "",
                f"[{number}]", "type=endpoint", f"context={board_context(cfg, n['board_id'])}",
                "disallow=all", f"allow={cfg['codecs']}", f"auth={number}", f"aors={number}",
                "identify_by=username",
                "rewrite_contact=yes", "rtp_symmetric=yes", "force_rport=yes",
                "direct_media=no",
                # Asterisk's default, spelled out: the boards send dialed digits
                # as RFC 4733 events, and a changed global would lose them.
                "dtmf_mode=rfc4733",
                f'callerid="{label}" <{number}>']

        if cfg["transport"]:
            out.append(f"transport={cfg['transport']}")
        if cfg["permit"]:
            out.append("deny=0.0.0.0/0.0.0.0")
            out += [f"permit={net}" for net in cfg["permit"]]
        out.append("")
    return "\n".join(out) + "\n"


def render_passthrough(cfg):
    """The SIP pass-through contexts: the dial-tone extension a board calls
    when its handset is lifted, where DISA() plays dial tone and collects the
    number from the board's RFC 4733 digits; the context DISA dials into; and
    the busy/congestion endings for those callers."""
    ctx, hot = cfg["context"], cfg["passthrough_hotline"]
    dig = cfg["passthrough_digit_timeout"]
    return [
        "",
        f"; SIP pass-through: the board calls {hot} on off-hook and sends every digit",
        "; after that as an RFC 4733 event.",
        f"[{ctx}]",
        f"exten => {hot},1,Answer()   ; required: the board ignores 1xx and has no early media",
        " same => n,Set(__REDIAL_PT=1)",
        " same => n,Set(TIMEOUT(response)=20)   ; wait for the first digit",
        f" same => n,Set(TIMEOUT(digit)={dig})       ; between digits; 3 or more for a rotary dial",
        f" same => n,DISA(no-password,{ctx}-out)",
        " same => n,Hangup()",
        "",
        f"[{ctx}-out]",
        f"include => {ctx}",
        "; Trunk patterns added here can be dialed from every pass-through phone:",
        "; limit them to the destinations you mean to allow (toll fraud).",
        "",
        "[redial-status]",
        "exten => BUSY,1,Playtones(busy)",
        " same => n,Wait(30)",
        " same => n,Hangup()",
        "exten => ANSWER,1,Hangup()",
        "exten => _[A-Z].,1,Playtones(congestion)   ; NOANSWER, CHANUNAVAIL, CONGESTION",
        " same => n,Wait(30)",
        " same => n,Hangup()",
    ]


def render_extensions(cfg, state):
    if cfg["circles"]:
        return render_circle_extensions(cfg, state)
    # Re-opens the boards' own context rather than defining a separate one
    # to include: Asterisk tries a context's own patterns (a catch-all
    # "_X." is common) before any included context, but an exact number
    # always beats a pattern within the same context.
    out = ["; Generated by redial_provisioner.py -- do not edit by hand.", "",
           f"[{cfg['context']}]"]
    for number in sorted(state["numbers"], key=int):
        out.append(f"exten => {number},1,Dial(PJSIP/{number},30)")
        if cfg["passthrough"]:
            # A pass-through caller hears busy or congestion before the hang-up,
            # like the phone network; every other caller keeps the plain Hangup().
            out.append(' same => n,GotoIf($["${REDIAL_PT}"="1"]?redial-status,${DIALSTATUS},1)')
        out.append(" same => n,Hangup()")
    if cfg["passthrough"]:
        out += render_passthrough(cfg)
    return "\n".join(out) + "\n"


def render_circle_extensions(cfg, state):
    """One context per board: the numbers it may call, then the shared
    context (test numbers, services), then a catch-all that plays "not in
    service". The catch-all is in its own context, included last, because a
    context's own patterns are tried before its includes; it also stops a
    wrong number from logging "extension not found", which fail2ban counts
    as an attack."""
    out = ["; Generated by redial_provisioner.py -- do not edit by hand.",
           "; Circles are on: each board's context lists the numbers it may call.", "",
           f"[{NOSERVICE_CONTEXT}]",
           # Played as early media, never answered: an answered call counts as
           # connected, so a payphone would keep the caller's coin for a wrong
           # number. Cause 1 (unallocated number) ends it as a SIP 404, and the
           # board then plays reorder and returns the coin.
           "exten => _X.,1,Progress()", " same => n,Playback(ss-noservice,noanswer)",
           " same => n,Hangup(1)", ""]
    for board_id in sorted(state["boards"]):
        out.append(f"[{board_context(cfg, board_id)}]")
        for b in sorted(reachable_boards(state, board_id)):
            for number in numbers_of(state, b):
                out += [f"exten => {number},1,Dial(PJSIP/{number},30)", " same => n,Hangup()"]
        out += [f"include => {cfg['context']}", f"include => {NOSERVICE_CONTEXT}", ""]
    return "\n".join(out) + "\n"


def apply_to_asterisk(cfg, state):
    write_atomic(cfg["pjsip_path"], render_pjsip(cfg, state))
    write_atomic(cfg["extensions_path"], render_extensions(cfg, state))
    for cmd in cfg["reload_commands"]:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
        if r.returncode != 0:
            raise ApiError(500, "reload_failed",
                           f"Asterisk reload failed: {' '.join(cmd)}: {r.stderr.strip()[:200]}")


def asterisk_has_endpoint(cfg, number):
    """True if Asterisk already knows an endpoint by this name (for example
    one added by hand or by the older setup script)."""
    cmd = [part.replace("{number}", number) for part in cfg["exists_command"]]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise ApiError(503, "asterisk_unavailable", f"Can't ask Asterisk: {e}")
    text = r.stdout + r.stderr
    if "Unable to find object" in text:
        return False
    if r.returncode != 0:
        raise ApiError(503, "asterisk_unavailable",
                       f"Can't ask Asterisk: {text.strip()[:200]}")
    return True


# ---------------------------------------------------------------- the service

class Service:
    def __init__(self, config_path, overrides=None):
        self.config_path = config_path
        self.overrides = overrides or {}   # command-line settings that win over the file
        self.cfg = load_config(config_path)
        self.cfg.update(self.overrides)
        self.nonces = {}
        self.rate = {}
        self.tts_voice = ("", 0.0)   # (voice the TTS service reports, when we asked)
        self.tts_voices = {}         # language -> voice, from the same answer
        self.tts_recent = {}         # text -> (wav, when): a board fetches a long clip in parts
        self.lock = threading.Lock()

    def reload_config(self):
        self.cfg = load_config(self.config_path)
        self.cfg.update(self.overrides)

    # -- abuse limits ------------------------------------------------------

    def rate_check(self, ip, failure=False):
        now = time.time()
        with self.lock:
            if len(self.rate) > 5000:   # forget addresses with nothing recent (internet use)
                self.rate = {k: v for k, v in self.rate.items()
                             if any(now - t < RATE_WINDOW_S for t in v[0] + v[1])}
            reqs, fails = self.rate.get(ip, ([], []))
            reqs = [t for t in reqs if now - t < RATE_WINDOW_S]
            fails = [t for t in fails if now - t < RATE_WINDOW_S]
            if failure:
                fails.append(now)
            else:
                reqs.append(now)
            self.rate[ip] = (reqs, fails)
            if len(fails) > RATE_MAX_AUTH_FAILURES or len(reqs) > RATE_MAX_REQUESTS:
                raise ApiError(429, "rate_limited", "Too many requests; try again in a few minutes")

    # -- authentication ----------------------------------------------------

    def authenticate(self, method, path, headers, body, ip):
        try:
            auth = self._authenticate(method, path, headers, body)
        except ApiError as e:
            if e.status == 401:
                self.rate_check(ip, failure=True)
            raise
        if auth[0] == "board":
            self.seen(auth[1], ip, body if path == "/api/v1/hello" else None)
        return auth

    def seen(self, board_id, ip, hello_body):
        """Remembers when and from where a board last made a signed request
        (shown on the admin page), and its firmware version if its hello says."""
        fw = ""
        if hello_body:
            try:
                fw = re.sub(r"[^A-Za-z0-9 ./_-]", "", str(json.loads(hello_body).get("fw", "")))[:40]
            except (ValueError, AttributeError):
                fw = ""
        with locked_state(self.cfg) as st:
            b = st["boards"].get(board_id)
            if b is not None:
                b["last_seen"], b["last_ip"] = int(time.time()), ip
                if fw:
                    b["fw"] = fw

    def _authenticate(self, method, path, headers, body):
        hdr = headers.get("Authorization", "")
        if not hdr.startswith("Redial-HMAC "):
            raise ApiError(401, "auth_required", "Missing Redial-HMAC authorization")
        f = dict(AUTH_RE.findall(hdr))
        ident, ts, nonce, sig = f.get("id", ""), f.get("ts", ""), f.get("nonce", ""), f.get("sig", "")
        if not ts.isdigit() or not NONCE_RE.match(nonce) or not sig:
            raise ApiError(401, "bad_auth", "Malformed authorization")
        now = int(time.time())
        if abs(now - int(ts)) > CLOCK_SKEW_S:
            raise ApiError(401, "stale", "Clock out of range", server_time=now)

        kind, _, name = ident.partition(":")
        if kind == "key":
            entry = next((k for k in self.cfg["keys"] if k["id"] == name), None)
            secret = entry["secret"] if entry else None
        elif kind == "board":
            with locked_state(self.cfg) as st:
                b = st["boards"].get(name)
            secret = b["token"] if b else None
        else:
            secret = None
        if not secret:
            raise ApiError(401, "unknown_id", "Unknown key or board")

        msg = "\n".join([method, path, ts, nonce, hashlib.sha256(body).hexdigest()])
        want = hmac.new(secret.encode(), msg.encode(), hashlib.sha256).hexdigest()
        if not hmac.compare_digest(want, sig.lower()):
            raise ApiError(401, "bad_signature", "Signature does not match")

        with self.lock:
            self.nonces = {n: t for n, t in self.nonces.items() if now - t <= 2 * CLOCK_SKEW_S}
            if nonce in self.nonces:
                raise ApiError(401, "replay", "Request already used")
            self.nonces[nonce] = now
        return kind, name

    # -- helpers -----------------------------------------------------------

    def key_entry(self, key_id):
        return next((k for k in self.cfg["keys"] if k["id"] == key_id), None)

    def check_number(self, number, key_id):
        if not NUMBER_RE.match(number or ""):
            raise ApiError(400, "bad_number", "Numbers are digits only, not starting with 0")
        k = self.key_entry(key_id)
        if not k:
            raise ApiError(403, "key_revoked", "This board's key no longer exists")
        lo, hi = k.get("number_min", 1000), k.get("number_max", 9999)
        if number in [str(n) for n in self.cfg["reserved"]]:
            raise ApiError(409, "taken", f"{number} is reserved on this server")
        if not lo <= int(number) <= hi:
            raise ApiError(400, "out_of_range", f"Pick a number from {lo} to {hi}",
                           number_min=lo, number_max=hi)

    def key_range(self, key_id):
        k = self.key_entry(key_id) or {}
        return {"number_min": k.get("number_min", 1000), "number_max": k.get("number_max", 9999)}

    def board_key_id(self, kind, name, st):
        if kind == "key":
            return name
        return st["boards"][name]["key_id"]

    def allow(self, ip):
        """Adds a caller's address to the firewall allowlist (allow_command).
        True if the command succeeded."""
        cmd = self.cfg["allow_command"]
        if not cmd:
            return False
        try:
            ip = str(ipaddress.ip_address(ip))
        except ValueError:
            return False
        try:
            r = subprocess.run([part.replace("{ip}", ip) for part in cmd],
                               capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired) as e:
            sys.stderr.write(f"allow {ip}: {e}\n")
            return False
        if r.returncode != 0:
            sys.stderr.write(f"allow {ip}: {r.stderr.strip()[:200]}\n")
            return False
        return True

    # -- endpoints ---------------------------------------------------------

    def info(self):
        return {"service": "analog-redial-provisioner", "protocol": PROTOCOL_VERSION,
                "name": self.cfg["name"], "sip_server": self.cfg["sip_server"],
                "sip_port": self.cfg["sip_port"], "server_time": int(time.time()),
                "tts": bool(self.cfg["tts_url"]), "tts_voice": self.voice(), "tts_voices": self.voices()}

    def voice(self):
        """The TTS service's voice, asked at most every 5 minutes ("" if off or down)."""
        if not self.cfg["tts_url"]:
            return ""
        voice, asked = self.tts_voice
        if time.time() - asked < 300:
            return voice
        voices = {}
        try:
            with urllib.request.urlopen(self.cfg["tts_url"].rstrip("/") + "/health", timeout=2) as r:
                health = json.load(r)
            voice = str(health.get("voice", ""))[:32]
            if isinstance(health.get("voices"), dict):
                voices = {str(k)[:2]: str(v)[:32] for k, v in list(health["voices"].items())[:16]}
        except (OSError, ValueError):
            voice = ""
        self.tts_voices = voices or ({"en": voice} if voice else {})
        self.tts_voice = (voice, time.time())
        return voice

    def voices(self):
        """Language -> voice, for a board that speaks another language ({} if off or down)."""
        return self.tts_voices if self.voice() else {}

    @staticmethod
    def tts_lang(body):
        lang = str(body.get("lang") or "en").lower()
        if not re.fullmatch(r"[a-z]{2}", lang):
            raise ApiError(400, "bad_lang", "lang is a two-letter language code")
        return lang

    def check(self, auth, body):
        kind, name = auth
        number = str(body.get("number", ""))
        with locked_state(self.cfg) as st:
            key_id = self.board_key_id(kind, name, st)
            self.check_number(number, key_id)
            held = st["numbers"].get(number)
        rng = self.key_range(key_id)
        if held:
            mine = kind == "board" and held["board_id"] == name
            return {"number": number, "available": mine, "reason": "yours" if mine else "taken", **rng}
        if asterisk_has_endpoint(self.cfg, number):
            return {"number": number, "available": False, "reason": "taken", **rng}
        return {"number": number, "available": True, "reason": "free", **rng}

    def register(self, auth, body):
        kind, name = auth
        board_id = str(body.get("board_id", "")).lower()
        number = str(body.get("number", ""))
        line = body.get("line")
        board_name = re.sub(r"[^A-Za-z0-9 _-]", "", str(body.get("board_name", "")))[:32]
        if not NUMBER_RE.match(number):
            raise ApiError(400, "bad_number", "Numbers are digits only, not starting with 0")
        if not BOARD_ID_RE.match(board_id):
            raise ApiError(400, "bad_board_id", "board_id must be 12 hex digits")
        if kind == "board" and board_id != name:
            raise ApiError(403, "wrong_board", "Token belongs to another board")
        if not isinstance(line, int) or not 0 <= line < self.cfg["max_lines_per_board"]:
            raise ApiError(400, "bad_line", "No such line")

        # Asterisk is asked outside the state lock; re-checked under it below.
        with locked_state(self.cfg) as st:
            self.check_number(number, self.board_key_id(kind, name, st))
            already_ours = st["numbers"].get(number, {}).get("board_id") == board_id
        if not already_ours and asterisk_has_endpoint(self.cfg, number):
            raise ApiError(409, "taken", f"{number} is already in use")

        issued_token = None
        with locked_state(self.cfg) as st:
            key_id = self.board_key_id(kind, name, st)
            self.check_number(number, key_id)
            board = st["boards"].get(board_id)
            if kind == "key":
                if board and board["key_id"] != key_id:
                    raise ApiError(409, "board_other_key",
                                   "This board was set up with a different key")
                if not board:
                    k = self.key_entry(key_id)
                    used = sum(1 for b in st["boards"].values() if b["key_id"] == key_id)
                    if used >= k.get("max_boards", 10):
                        raise ApiError(403, "key_full", "This key has no boards left")
                    board = {"key_id": key_id, "created": int(time.time())}
                    st["boards"][board_id] = board
                issued_token = secrets.token_hex(32)
                board["token"] = issued_token
            board["name"] = board_name or board.get("name", "")

            held = st["numbers"].get(number)
            if held and held["board_id"] != board_id:
                raise ApiError(409, "taken", f"{number} is already in use")
            if held and held["line"] != line:
                raise ApiError(409, "other_line", f"{number} is already on your line {held['line']}")
            for n, v in list(st["numbers"].items()):
                if v["board_id"] == board_id and v["line"] == line and n != number:
                    del st["numbers"][n]
            if not held:
                st["numbers"][number] = {"board_id": board_id, "line": line,
                                         "password": secrets.token_urlsafe(18),
                                         "created": int(time.time())}
            if "label" in body:
                st["numbers"][number]["label"] = clean_label(body["label"])
            password = st["numbers"][number]["password"]
            apply_to_asterisk(self.cfg, st)

        resp = {"number": number, "line": line, "username": number, "password": password,
                "label": st["numbers"][number].get("label", ""),
                "sip_server": self.cfg["sip_server"], "sip_port": self.cfg["sip_port"],
                **self.key_range(key_id)}
        if issued_token:
            resp["board_token"] = issued_token
        return resp

    def set_label(self, auth, body):
        """Names the number on one of this board's lines (no restart needed)."""
        kind, name = auth
        if kind != "board":
            raise ApiError(403, "board_only", "Register a number on this line first")
        line = body.get("line")
        label = clean_label(body.get("label"))
        with locked_state(self.cfg) as st:
            mine = [n for n, v in st["numbers"].items() if v["board_id"] == name and v["line"] == line]
            if not mine:
                raise ApiError(404, "no_number", "Register a number on this line first")
            for n in mine:
                st["numbers"][n]["label"] = label
            apply_to_asterisk(self.cfg, st)    # caller ID
        return {"number": mine[0], "line": line, "label": label}

    def release(self, auth, body):
        kind, name = auth
        if kind != "board":
            raise ApiError(403, "board_only", "Release needs the board's own token")
        line = body.get("line")
        with locked_state(self.cfg) as st:
            gone = [n for n, v in st["numbers"].items()
                    if v["board_id"] == name and v["line"] == line]
            for n in gone:
                del st["numbers"][n]
            if gone:
                apply_to_asterisk(self.cfg, st)
        return {"released": gone}

    def status(self, auth, _body):
        """The numbers this key may use, and (for a board) the ones it holds."""
        kind, name = auth
        with locked_state(self.cfg) as st:
            key_id = self.board_key_id(kind, name, st)
            nums = [{"line": v["line"], "number": n}
                    for n, v in st["numbers"].items() if kind == "board" and v["board_id"] == name]
            extra = {}
            if self.cfg["circles"] and kind == "board" and name in st["boards"]:
                extra = {"circles_on": True,
                         "household": self.members(st, household(st, name), name),
                         "circles": [{"id": cid, "name": c["name"],
                                      "members": self.members(st, c["members"], name, c)}
                                     for cid, c in sorted(circles_of(st, name).items(),
                                                          key=lambda kv: kv[1]["name"].lower())]}
        return {"numbers": sorted(nums, key=lambda x: x["line"]),
                "max_lines": self.cfg["max_lines_per_board"], "tts": bool(self.cfg["tts_url"]),
                **self.key_range(key_id), **extra}

    @staticmethod
    def members(st, boards, me, circle=None):
        """[{name, numbers, labels, me}] for a set of board ids, this board
        first; labels = {number: the line's name}. In a circle, other members
        that chose not to be listed are left out, and this board's own entry
        says whether it is listed."""
        out = []
        for b in boards:
            if b not in st["boards"]:
                continue
            m = {"name": st["boards"][b].get("name", "") or b, "numbers": numbers_of(st, b),
                 "labels": labels_of(st, b), "me": b == me}
            if circle is not None:
                info = member_info(circle, b)
                if not info["listed"] and b != me:
                    continue
                if b == me:
                    m["listed"] = info["listed"]
            out.append(m)
        return sorted(out, key=lambda m: (not m["me"], m["name"].lower()))

    # -- circles -------------------------------------------------------------

    def circle_board(self, auth, st):
        kind, name = auth
        if not self.cfg["circles"]:
            raise ApiError(404, "circles_off", "This server doesn't use circles")
        if kind != "board" or name not in st["boards"]:
            raise ApiError(403, "board_only", "Register a number on this board first")
        return name

    @staticmethod
    def circle_name(body):
        name = re.sub(r"[^A-Za-z0-9 '_-]", "", str(body.get("name", ""))).strip()[:24]
        if not name:
            raise ApiError(400, "bad_name", "Give the circle a name")
        return name

    def my_circle(self, st, board_id, body):
        cid = str(body.get("circle", ""))
        c = st["circles"].get(cid) if CIRCLE_ID_RE.match(cid) else None
        if not c or board_id not in c["members"]:
            raise ApiError(404, "no_circle", "You're not in that circle")
        return cid, c

    def circle_create(self, auth, body):
        name = self.circle_name(body)
        with locked_state(self.cfg) as st:
            me = self.circle_board(auth, st)
            if len(circles_of(st, me)) >= self.cfg["max_circles_per_board"]:
                raise ApiError(403, "too_many_circles", "This board is in as many circles as it can be")
            cid = "c" + secrets.token_hex(4)
            st["circles"][cid] = {"name": name, "members": [me], "created": int(time.time())}
        return {"id": cid, "name": name}

    def circle_rename(self, auth, body):
        name = self.circle_name(body)
        with locked_state(self.cfg) as st:
            me = self.circle_board(auth, st)
            cid, c = self.my_circle(st, me, body)
            c["name"] = name
        return {"id": cid, "name": name}

    def circle_member(self, auth, body):
        """Whether the others in a circle see this board in their list."""
        with locked_state(self.cfg) as st:
            me = self.circle_board(auth, st)
            cid, c = self.my_circle(st, me, body)
            set_member_info(c, me, body.get("listed", True))
            info = member_info(c, me)
        return {"id": cid, "name": c["name"], **info}

    def circle_invite(self, auth, body):
        with locked_state(self.cfg) as st:
            me = self.circle_board(auth, st)
            cid, c = self.my_circle(st, me, body)
            now = int(time.time())
            st["invites"] = {h: v for h, v in st["invites"].items() if v["expires"] > now}
            if sum(1 for v in st["invites"].values() if v["circle"] == cid) >= 20:
                raise ApiError(429, "too_many_invites", "This circle has 20 unused invite codes already")
            code = "".join(secrets.choice(INVITE_ALPHABET) for _ in range(8))
            expires = now + self.cfg["invite_days"] * 86400
            st["invites"][invite_hash(code)] = {"circle": cid, "by": me, "expires": expires}
        return {"code": code[:4] + "-" + code[4:], "expires": expires, "circle": cid, "name": c["name"]}

    def circle_join(self, auth, body, ip):
        code = re.sub(r"[^A-Z0-9]", "", str(body.get("code", "")).upper())
        with locked_state(self.cfg) as st:
            me = self.circle_board(auth, st)
            now = int(time.time())
            inv = st["invites"].get(invite_hash(code)) if len(code) == 8 else None
            if not inv or inv["expires"] <= now or inv["circle"] not in st["circles"]:
                bad = True
            else:
                bad = False
                cid = inv["circle"]
                c = st["circles"][cid]
                del st["invites"][invite_hash(code)]           # one use
                if me not in c["members"]:
                    if len(circles_of(st, me)) >= self.cfg["max_circles_per_board"]:
                        raise ApiError(403, "too_many_circles", "This board is in as many circles as it can be")
                    c["members"].append(me)
                    apply_to_asterisk(self.cfg, st)
        if bad:
            self.rate_check(ip, failure=True)   # guessing codes counts like bad signatures
            raise ApiError(404, "bad_code", "That invite code isn't valid (used, expired or mistyped)")
        return {"id": cid, "name": c["name"]}

    def circle_leave(self, auth, body):
        with locked_state(self.cfg) as st:
            me = self.circle_board(auth, st)
            cid, c = self.my_circle(st, me, body)
            remove_member(c, me)
            if not c["members"]:
                del st["circles"][cid]
                st["invites"] = {h: v for h, v in st["invites"].items() if v["circle"] != cid}
            apply_to_asterisk(self.cfg, st)
        return {"left": cid}

    def hello(self, auth, _body, ip):
        """Lets a board's current address through the server's firewall. Boards
        send it at boot, when registration fails, and once a day."""
        kind, name = auth
        with locked_state(self.cfg) as st:
            if kind == "board" and name not in st["boards"]:
                raise ApiError(401, "unknown_id", "Unknown key or board")
            key_id = self.board_key_id(kind, name, st)
        if not self.key_entry(key_id):
            raise ApiError(403, "key_revoked", "This board's key no longer exists")
        return {"ip": ip, "allowed": self.allow(ip), "sip_port": self.cfg["sip_port"]}

    def check_tts_auth(self, auth):
        kind, name = auth
        with locked_state(self.cfg) as st:
            if kind == "board" and name not in st["boards"]:
                raise ApiError(401, "unknown_id", "Unknown key or board")
            key_id = self.board_key_id(kind, name, st)
        if not self.key_entry(key_id):
            raise ApiError(403, "key_revoked", "This board's key no longer exists")

    def tts(self, auth, body):
        """Renders text through the local TTS service; returns WAV bytes."""
        url = self.cfg["tts_url"]
        if not url:
            raise ApiError(503, "tts_unavailable", "Text-to-speech isn't set up on this server")
        text = " ".join(str(body.get("text", "")).split())
        if not text:
            raise ApiError(400, "bad_text", "No text to speak")
        if len(text) > self.cfg["tts_max_chars"]:
            raise ApiError(400, "bad_text", f"Keep it under {self.cfg['tts_max_chars']} characters")
        lang = self.tts_lang(body)
        self.check_tts_auth(auth)
        req = urllib.request.Request(url.rstrip("/") + "/synthesize",
                                     data=json.dumps({"text": text, "lang": lang}).encode(),
                                     headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=120) as r:
                wav = r.read(4 * 1024 * 1024)
        except urllib.error.HTTPError as e:
            try:
                msg = json.loads(e.read()).get("message") or "Rendering failed"
            except ValueError:
                msg = "Rendering failed"
            raise ApiError(400 if e.code == 400 else 502, "tts_failed", msg)
        except OSError:
            raise ApiError(503, "tts_unavailable", "The text-to-speech service isn't answering")
        if not wav.startswith(b"RIFF"):
            raise ApiError(502, "tts_failed", "The text-to-speech service sent something odd")
        return wav

    TTS_PART_MAX = 256 * 1024
    TTS_RECENT_S = 600

    def tts_part(self, auth, body):
        """The whole clip, or with start/length just those bytes of it. A board
        fetches a long clip in parts: each part is a fresh TLS connection, whose
        records start small, so the board never needs a 16 KB receive buffer."""
        start, length = body.get("start"), body.get("length")
        if start is None and length is None:
            return self.tts(auth, body)
        if (not isinstance(start, int) or not isinstance(length, int) or isinstance(start, bool)
                or start < 0 or not 0 < length <= self.TTS_PART_MAX):
            raise ApiError(400, "bad_range", f"start >= 0 and 0 < length <= {self.TTS_PART_MAX}")
        text = self.tts_lang(body) + "\n" + " ".join(str(body.get("text", "")).split())
        now = time.time()
        with self.lock:
            self.tts_recent = {t: v for t, v in self.tts_recent.items() if now - v[1] < self.TTS_RECENT_S}
            hit = self.tts_recent.get(text)
        if hit:
            self.check_tts_auth(auth)
            wav = hit[0]
        else:
            wav = self.tts(auth, body)
            if len(wav) >= 8:   # the board reads the clip's size from the RIFF header
                wav = wav[:4] + (len(wav) - 8).to_bytes(4, "little") + wav[8:]
            with self.lock:
                self.tts_recent[text] = (wav, now)
                while len(self.tts_recent) > 8:
                    del self.tts_recent[min(self.tts_recent, key=lambda t: self.tts_recent[t][1])]
        if start >= len(wav):
            raise ApiError(400, "bad_range", "start is past the end of the clip")
        return wav[start:start + length]


def make_handler(svc):
    class Handler(http.server.BaseHTTPRequestHandler):
        server_version = "redial-provisioner"
        sys_version = ""

        def client_ip(self):
            if svc.cfg["trust_forwarded_for"]:
                fwd = self.headers.get("X-Forwarded-For", "")
                if fwd:
                    return fwd.split(",")[0].strip()
            return self.client_address[0]

        def send_json(self, status, obj):
            data = json.dumps(obj).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)

        def handle_api(self, method):
            ip = self.client_ip()
            try:
                svc.reload_config()
                svc.rate_check(ip)
                path = self.path.split("?", 1)[0]
                if method == "GET" and path == "/api/v1/info":
                    return self.send_json(200, svc.info())
                routes = {"/api/v1/check": svc.check, "/api/v1/register": svc.register,
                          "/api/v1/release": svc.release, "/api/v1/status": svc.status,
                          "/api/v1/tts": svc.tts_part,
                          "/api/v1/hello": lambda a, b: svc.hello(a, b, ip),
                          "/api/v1/circle/create": svc.circle_create,
                          "/api/v1/circle/rename": svc.circle_rename,
                          "/api/v1/circle/invite": svc.circle_invite,
                          "/api/v1/circle/join": lambda a, b: svc.circle_join(a, b, ip),
                          "/api/v1/circle/leave": svc.circle_leave,
                          "/api/v1/circle/member": svc.circle_member,
                          "/api/v1/label": svc.set_label}
                if method != "POST" or path not in routes:
                    raise ApiError(404, "not_found", "No such endpoint")
                length = int(self.headers.get("Content-Length") or 0)
                if length > MAX_BODY:
                    raise ApiError(413, "too_large", "Request too large")
                body = self.rfile.read(length)
                auth = svc.authenticate(method, path, self.headers, body, ip)
                try:
                    parsed = json.loads(body or b"{}")
                    if not isinstance(parsed, dict):
                        raise ValueError
                except ValueError:
                    raise ApiError(400, "bad_json", "Body must be a JSON object")
                result = routes[path](auth, parsed)
                if path == "/api/v1/register":
                    svc.allow(ip)
                if isinstance(result, bytes):   # /api/v1/tts: the audio itself
                    self.send_response(200)
                    self.send_header("Content-Type", "audio/wav")
                    self.send_header("Content-Length", str(len(result)))
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    self.wfile.write(result)
                    return
                self.send_json(200, result)
            except ApiError as e:
                self.send_json(e.status, {"error": e.code, "message": e.message, **e.extra})
            except Exception as e:  # keep the service up; details stay in the log
                self.log_error("internal error: %r", e)
                self.send_json(500, {"error": "internal", "message": "Internal error"})

        def do_GET(self):
            self.handle_api("GET")

        def do_POST(self):
            self.handle_api("POST")

        def log_message(self, fmt, *args):
            sys.stderr.write("%s %s\n" % (self.client_ip(), fmt % args))

    return Handler


def passthrough_overrides(args):
    """--passthrough / --hotline on the command line, as config settings that
    win over whatever the config file says."""
    out = {}
    if getattr(args, "passthrough", False):
        out["passthrough"] = True
    hot = getattr(args, "hotline", None)
    if hot is not None:
        if not HOTLINE_RE.match(hot):
            raise SystemExit("--hotline: 1-31 letters, digits, - and _")
        out["passthrough_hotline"] = hot
    dig = getattr(args, "digit_timeout", None)
    if dig is not None:
        if not digit_timeout_ok(dig):
            raise SystemExit("--digit-timeout: whole seconds, 2 to 15")
        out["passthrough_digit_timeout"] = dig
    return out


def serve(args):
    svc = Service(args.config, passthrough_overrides(args))
    with locked_state(svc.cfg) as st:
        apply_to_asterisk(svc.cfg, st)
    srv = http.server.ThreadingHTTPServer((svc.cfg["listen"], svc.cfg["port"]), make_handler(svc))
    print(f"redial-provisioner listening on {svc.cfg['listen']}:{svc.cfg['port']}", flush=True)
    if svc.cfg["admin_port"]:
        import redial_admin   # beside this file
        redial_admin.start(svc)
    srv.serve_forever()


# ------------------------------------------------------------- admin commands

def add_key(config_path, key_id, label, number_min=1000, number_max=9999, max_boards=10):
    """Adds an enrollment key to config.json; returns its secret."""
    if not KEY_ID_RE.match(key_id):
        raise ValueError("key id: lowercase letters, digits and dashes, up to 32")
    with open(config_path) as f:
        raw = json.load(f)
    if any(k["id"] == key_id for k in raw.get("keys", [])):
        raise ValueError(f"key {key_id!r} already exists")
    secret = secrets.token_urlsafe(24)
    raw.setdefault("keys", []).append({
        "id": key_id, "secret": secret, "label": label or key_id,
        "number_min": number_min, "number_max": number_max, "max_boards": max_boards,
        "created": int(time.time())})
    write_atomic(config_path, json.dumps(raw, indent=2) + "\n", 0o640)
    return secret


def delete_key(config_path, key_id):
    """Removes a key from config.json. Its boards keep working (they sign with
    their own tokens) until they're revoked."""
    with open(config_path) as f:
        raw = json.load(f)
    raw["keys"] = [k for k in raw.get("keys", []) if k["id"] != key_id]
    write_atomic(config_path, json.dumps(raw, indent=2) + "\n", 0o640)


def cmd_add_key(args):
    try:
        secret = add_key(args.config, args.id, args.label, args.min, args.max, args.max_boards)
    except ValueError as e:
        raise SystemExit(str(e))
    print(f"{args.id}.{secret}")


def cmd_set_admin_password(args):
    import getpass
    import redial_admin
    pw = sys.stdin.readline().rstrip("\n") if args.stdin else getpass.getpass("New admin password: ")
    if len(pw) < 10:
        raise SystemExit("Use at least 10 characters.")
    if not args.stdin and getpass.getpass("Again: ") != pw:
        raise SystemExit("They don't match.")
    with open(args.config) as f:
        raw = json.load(f)
    raw["admin_password_hash"] = redial_admin.hash_password(pw)
    write_atomic(args.config, json.dumps(raw, indent=2) + "\n", 0o640)
    print("admin password set")


def cmd_list(args):
    cfg = load_config(args.config)
    with locked_state(cfg) as st:
        for k in cfg["keys"]:
            boards = {b: v for b, v in st["boards"].items() if v["key_id"] == k["id"]}
            print(f"key {k['id']} ({k.get('label', '')}): numbers "
                  f"{k.get('number_min', 1000)}-{k.get('number_max', 9999)}, "
                  f"{len(boards)}/{k.get('max_boards', 10)} boards")
            for b, v in sorted(boards.items()):
                nums = sorted((n["line"], num, n.get("label", "")) for num, n in st["numbers"].items()
                              if n["board_id"] == b)
                lines = ", ".join(f"line {ln}: {num}" + (f" ({lb})" if lb else "")
                                  for ln, num, lb in nums) or "no numbers"
                print(f"  board {b} {v.get('name', '')!r}: {lines}")
        names = {b: v.get("name", "") or b for b, v in st["boards"].items()}
        for cid, c in sorted(st.get("circles", {}).items(), key=lambda kv: kv[1]["name"].lower()):
            pending = sum(1 for v in st.get("invites", {}).values()
                          if v["circle"] == cid and v["expires"] > time.time())
            def who(b):
                return names.get(b, b) + ("" if member_info(c, b)["listed"] else " [unlisted]")
            print(f"circle {cid} {c['name']!r}: " + ", ".join(who(b) for b in c["members"])
                  + (f" ({pending} invite code{'s' if pending != 1 else ''} unused)" if pending else ""))


def cmd_release(args):
    cfg = load_config(args.config)
    with locked_state(cfg) as st:
        if st["numbers"].pop(args.number, None) is None:
            raise SystemExit(f"{args.number} isn't registered")
        apply_to_asterisk(cfg, st)
    print(f"released {args.number}")


def cmd_revoke_board(args):
    cfg = load_config(args.config)
    with locked_state(cfg) as st:
        if st["boards"].pop(args.board_id, None) is None:
            raise SystemExit(f"no board {args.board_id}")
        for n in [n for n, v in st["numbers"].items() if v["board_id"] == args.board_id]:
            del st["numbers"][n]
        drop_from_circles(st, args.board_id)
        apply_to_asterisk(cfg, st)
    print(f"revoked {args.board_id}")


def drop_from_circles(st, board_id):
    for cid in list(st.get("circles", {})):
        c = st["circles"][cid]
        remove_member(c, board_id)
        if not c["members"]:
            del st["circles"][cid]
            st["invites"] = {h: v for h, v in st.get("invites", {}).items() if v["circle"] != cid}


def cmd_circle_remove(args):
    cfg = load_config(args.config)
    with locked_state(cfg) as st:
        c = st.get("circles", {}).get(args.circle)
        if not c or args.board_id not in c["members"]:
            raise SystemExit(f"board {args.board_id} isn't in circle {args.circle}")
        drop_from_circles_one(st, args.circle, args.board_id)
        apply_to_asterisk(cfg, st)
    print(f"removed {args.board_id} from {args.circle}")


def drop_from_circles_one(st, cid, board_id):
    c = st["circles"][cid]
    remove_member(c, board_id)
    if not c["members"]:
        del st["circles"][cid]
        st["invites"] = {h: v for h, v in st["invites"].items() if v["circle"] != cid}


def cmd_circle_delete(args):
    cfg = load_config(args.config)
    with locked_state(cfg) as st:
        if st.get("circles", {}).pop(args.circle, None) is None:
            raise SystemExit(f"no circle {args.circle}")
        st["invites"] = {h: v for h, v in st.get("invites", {}).items() if v["circle"] != args.circle}
        apply_to_asterisk(cfg, st)
    print(f"deleted {args.circle}")


def cmd_regenerate(args):
    cfg = load_config(args.config)
    cfg.update(passthrough_overrides(args))
    with locked_state(cfg) as st:
        apply_to_asterisk(cfg, st)
    print("regenerated and reloaded")


# ----------------------------------------------------------------- test client

def signed_post(url, path, ident, secret, body, offset=0):
    data = json.dumps(body).encode()
    ts = str(int(time.time()) + offset)
    nonce = secrets.token_hex(16)
    msg = "\n".join(["POST", path, ts, nonce, hashlib.sha256(data).hexdigest()])
    sig = hmac.new(secret.encode(), msg.encode(), hashlib.sha256).hexdigest()
    req = urllib.request.Request(url.rstrip("/") + path, data=data, method="POST", headers={
        "Content-Type": "application/json",
        "Authorization": f'Redial-HMAC id="{ident}", ts="{ts}", nonce="{nonce}", sig="{sig}"'})
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, json.load(r)
    except urllib.error.HTTPError as e:
        return e.code, json.load(e)


def cmd_client(args):
    with urllib.request.urlopen(args.url.rstrip("/") + "/api/v1/info", timeout=10) as r:
        info = json.load(r)
    offset = info["server_time"] - int(time.time())
    if args.board_token:
        board, _, secret = args.board_token.partition(":")
        ident = f"board:{board}"
    else:
        kid, _, secret = args.key.partition(".")
        ident = f"key:{kid}"
    if args.action == "info":
        status, out = 200, info
    elif args.action == "check":
        status, out = signed_post(args.url, "/api/v1/check", ident, secret, {"number": args.number}, offset)
    elif args.action == "register":
        status, out = signed_post(args.url, "/api/v1/register", ident, secret,
                                  {"board_id": args.board_id, "board_name": args.board_name,
                                   "line": args.line, "number": args.number}, offset)
    elif args.action == "release":
        status, out = signed_post(args.url, "/api/v1/release", ident, secret, {"line": args.line}, offset)
    elif args.action == "hello":
        status, out = signed_post(args.url, "/api/v1/hello", ident, secret, {}, offset)
    else:
        status, out = signed_post(args.url, "/api/v1/status", ident, secret, {}, offset)
    print(status, json.dumps(out, indent=2))
    return 0 if status == 200 else 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="Analog Redial VoIP provisioner")
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("serve", "list", "regenerate"):
        p = sub.add_parser(name)
        p.add_argument("--config", required=True)
        if name != "list":
            p.add_argument("--passthrough", action="store_true",
                           help="add the SIP pass-through dial-tone extension (DISA) to the dial plan")
            p.add_argument("--hotline", help="its extension name (default: dialtone)")
            p.add_argument("--digit-timeout", type=int, metavar="SECONDS",
                           help="how long DISA waits after a digit before dialing (default: 4)")
    p = sub.add_parser("add-key", help="create an enrollment key and print it")
    p.add_argument("--config", required=True)
    p.add_argument("id")
    p.add_argument("--label")
    p.add_argument("--min", type=int, default=1000)
    p.add_argument("--max", type=int, default=9999)
    p.add_argument("--max-boards", type=int, default=10)
    p = sub.add_parser("release", help="free a number")
    p.add_argument("--config", required=True)
    p.add_argument("number")
    p = sub.add_parser("revoke-board", help="forget a board and free its numbers")
    p.add_argument("--config", required=True)
    p.add_argument("board_id")
    p = sub.add_parser("set-admin-password", help="set the admin web page's password")
    p.add_argument("--config", required=True)
    p.add_argument("--stdin", action="store_true", help="read it from standard input")
    p = sub.add_parser("circle-remove", help="take a board out of a circle")
    p.add_argument("--config", required=True)
    p.add_argument("circle")
    p.add_argument("board_id")
    p = sub.add_parser("circle-delete", help="delete a circle and its unused invite codes")
    p.add_argument("--config", required=True)
    p.add_argument("circle")
    p = sub.add_parser("client", help="talk to a running provisioner (testing)")
    p.add_argument("--url", required=True)
    g = p.add_mutually_exclusive_group(required=True)
    g.add_argument("--key", help="ID.SECRET enrollment key")
    g.add_argument("--board-token", help="BOARD_ID:TOKEN")
    p.add_argument("action", choices=("info", "check", "register", "release", "status", "hello"))
    p.add_argument("number", nargs="?", default="")
    p.add_argument("--board-id", default="0123456789ab")
    p.add_argument("--board-name", default="test")
    p.add_argument("--line", type=int, default=0)
    args = ap.parse_args(argv)
    handlers = {"serve": serve, "add-key": cmd_add_key, "list": cmd_list, "release": cmd_release,
                "revoke-board": cmd_revoke_board, "regenerate": cmd_regenerate, "client": cmd_client,
                "circle-remove": cmd_circle_remove, "circle-delete": cmd_circle_delete,
                "set-admin-password": cmd_set_admin_password}
    return handlers[args.cmd](args)


if __name__ == "__main__":
    sys.exit(main() or 0)
