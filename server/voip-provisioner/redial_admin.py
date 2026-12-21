"""Admin web page for the provisioner: households (enrollment keys), boards
and whether they're online, circles, calls, and the invite message (with a QR
code) to send a new household.

It listens on its own port (config "admin_port", default 8079) on
127.0.0.1 only. Reach it through an SSH tunnel, or through the reverse proxy
from addresses you choose (see ../internet-server/Caddyfile). Either way it
asks for the admin password (`redial_provisioner.py set-admin-password`).
Standard library only, like the provisioner.
"""

import csv
import hashlib
import hmac
import html
import http.server
import json
import os
import re
import secrets
import subprocess
import sys
import threading
import time
import urllib.parse

import redial_provisioner as rp

SESSION_S = 12 * 3600
PBKDF2_ITER = 200_000
CDR_PATH = "/var/log/asterisk/cdr-csv/Master.csv"
CONTACT_RE = re.compile(r"^\s*Contact:\s+(\d+)/sip:[^@]*@([0-9.]+):(\d+)\S*\s+\S+\s+(\S+)\s+([\d.]+|nan)")


# ------------------------------------------------------------------ password

def hash_password(password):
    salt = secrets.token_hex(16)
    h = hashlib.pbkdf2_hmac("sha256", password.encode(), salt.encode(), PBKDF2_ITER).hex()
    return f"pbkdf2_sha256${PBKDF2_ITER}${salt}${h}"


def check_password(password, stored):
    try:
        _, it, salt, h = stored.split("$")
        got = hashlib.pbkdf2_hmac("sha256", password.encode(), salt.encode(), int(it)).hex()
        return hmac.compare_digest(got, h)
    except (ValueError, AttributeError):
        return False


# --------------------------------------------------------------- live data

def contacts(cfg):
    """{number: {"status", "rtt", "ip"}} from Asterisk (empty if it can't be asked)."""
    cmd = [cfg["exists_command"][0], "-rx", "pjsip show contacts"]
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return {}
    res = {}
    for line in out.splitlines():
        m = CONTACT_RE.match(line)
        if m:
            res[m.group(1)] = {"ip": m.group(2), "status": m.group(4), "rtt": m.group(5)}
    return res


def active_calls(cfg):
    try:
        out = subprocess.run([cfg["exists_command"][0], "-rx", "core show channels count"],
                             capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return None
    m = re.search(r"(\d+) active call", out)
    return int(m.group(1)) if m else None


def calls(path=None, days=30):
    """Answered and unanswered calls from Asterisk's CSV call log, newest first."""
    path = path or CDR_PATH
    out = []
    cutoff = time.time() - days * 86400
    try:
        with open(path, newline="") as f:
            for row in csv.reader(f):
                if len(row) < 15:
                    continue
                try:
                    start = time.mktime(time.strptime(row[9], "%Y-%m-%d %H:%M:%S"))
                except ValueError:
                    continue
                if start < cutoff:
                    continue
                out.append({"src": row[1], "dst": row[2], "start": start, "talk": int(row[13] or 0),
                            "result": row[14]})
    except OSError:
        pass
    return sorted(out, key=lambda c: -c["start"])


def server_health():
    h = {}
    try:
        h["load"] = open("/proc/loadavg").read().split()[0]
        mem = dict(line.split(":", 1) for line in open("/proc/meminfo"))
        h["mem_free_mb"] = int(mem["MemAvailable"].split()[0]) // 1024
        h["mem_total_mb"] = int(mem["MemTotal"].split()[0]) // 1024
        h["uptime_d"] = float(open("/proc/uptime").read().split()[0]) / 86400
    except (OSError, KeyError, ValueError):
        pass
    return h


def qr_svg(text):
    """An SVG QR code from the qrencode tool, or "" if it isn't installed."""
    try:
        r = subprocess.run(["qrencode", "-t", "SVG", "-m", "2", "-s", "6", "-o", "-", text],
                           capture_output=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return ""
    svg = r.stdout.decode(errors="replace")
    i = svg.find("<svg")
    return svg[i:] if r.returncode == 0 and i >= 0 else ""


# ------------------------------------------------------------------ helpers

def esc(s):
    return html.escape(str(s), quote=True)


def ago(t):
    if not t:
        return "never"
    d = time.time() - t
    if d < 120:
        return "just now"
    if d < 7200:
        return f"{int(d // 60)} min ago"
    if d < 172800:
        return f"{int(d // 3600)} h ago"
    return f"{int(d // 86400)} days ago"


def mins(sec):
    return f"{sec // 60}:{sec % 60:02d}"


def public_url(cfg):
    return cfg.get("public_url") or f"https://{cfg['sip_server']}"


# The first firmware with everything the invite asks for (line names, setup by
# QR code, the provisioner memory fix). While it is a beta, the message also
# tells them to switch their board to the beta channel.
MIN_FIRMWARE = "1.5.3-beta.1"


def firmware_steps():
    lines = ["1. Update your board. Open its web page (usually http://phone.local), go to",
             "   Settings > Hardware & firmware and press Check for updates, then install it",
             f"   (the board restarts on its own). It needs version {MIN_FIRMWARE} or newer."]
    if "beta" in MIN_FIRMWARE:
        lines += ["   That's a test (beta) release: if your board still shows an older version",
                  "   after updating, set Update channel to Beta, press Save, then press",
                  "   Check for updates again."]
    return lines


def invite_message(cfg, key_secret, code=None, circle_name="", our_numbers=""):
    url = public_url(cfg)
    lines = ["Here's how to connect your Analog Redial phone to our phone server.", ""]
    lines += firmware_steps()
    lines += [
        "2. Settings > VoIP > Automatic setup:",
        f"   Provisioner address: {url}",
        f"   Enrollment key: {key_secret}",
        "   Press Save.",
        "3. Under Line 1 number, type a 4-digit number you'd like (not starting with 0).",
        "   Under Line 1 name, put your name, so we know who's calling.",
        "   Press Check, then Register. The board restarts with that number.",
        "4. Test it: pick up the phone and dial 555 3246. You'll hear a message,",
        "   then your own voice back.",
    ]
    if code:
        lines += [f"5. Under Circles, type the invite code {code} and press Join"
                  + (f" (that's our circle, {circle_name})." if circle_name else "."),
                  "   The code works once, within 7 days."]
    lines += ["", "Then call us by dialing 555 and our number" + (f": {our_numbers}." if our_numbers else "."),
              "Nothing needs changing on your router. Keep the key to yourself: it lets boards join your household.",
              "If something doesn't work, send me a screenshot of the VoIP page."]
    return "\n".join(lines)


# Shown on the dashboard (and copied by its button): what the admin does.
ADMIN_STEPS = """How to add a household (a friend or neighbor with their own board)

1. Households > New household: type their name and press Make key.
   You land on their invite page.
2. Pick a circle to share with them. Circles > New circle (e.g. Neighbors),
   then Add to circle for each of your boards they should be able to call.
   An existing circle works too.
3. On their invite page, choose that circle and press Make code (one use, 7 days).
   The message now includes the code and your circle's numbers.
4. Press Copy message and send it privately (a message app is better than email).
   Or let them scan the QR code with a phone on the same Wi-Fi as their board.
5. Watch for them under Households: their board appears when it registers,
   "online" when it's connected, and its firmware version after a while.

To remove someone: Remove on a board row (its numbers stop at once), or
Delete key (no new boards; existing ones keep working until removed)."""


def join_link(cfg, key_secret, code=None):
    frag = {"s": public_url(cfg), "k": key_secret}
    if code:
        frag["c"] = code
    return "http://phone.local/join#" + urllib.parse.urlencode(frag)


# --------------------------------------------------------------------- pages

CSS = """
:root{--bg:#f7f5ef;--fg:#222;--mute:#6b6b6b;--card:#fff;--line:#ddd8cc;--acc:#5b6b2f;--bad:#a33;--ok:#2f7a3a;--link:#1d5fa8}
@media (prefers-color-scheme:dark){:root{--bg:#1b1c18;--fg:#e8e6df;--mute:#a3a19a;--card:#25261f;--line:#3a3b33;--acc:#b5c47a;--bad:#e07a7a;--ok:#7cc488;--link:#8cc8ff}}
*{box-sizing:border-box}a,a:visited{color:var(--link)}a:hover{text-decoration-thickness:2px}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 system-ui,sans-serif}
main{max-width:1100px;margin:0 auto;padding:16px}h1{font-size:1.4em;margin:.2em 0 .6em}h2{font-size:1.1em;margin:0 0 .5em}
.card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:14px 16px;margin:0 0 16px;overflow-x:auto}
table{border-collapse:collapse;width:100%}th,td{text-align:left;padding:5px 8px;border-bottom:1px solid var(--line);vertical-align:top}
th{font-weight:600;color:var(--mute);font-size:.9em}.mute{color:var(--mute)}.ok{color:var(--ok)}.bad{color:var(--bad)}
form.inline{display:inline}button{font:inherit;padding:3px 10px;border-radius:6px;border:1px solid var(--line);background:var(--bg);color:var(--fg);cursor:pointer}
button.danger{color:var(--bad)}button.primary{background:var(--acc);color:var(--bg);border-color:var(--acc)}
input,select{font:inherit;padding:3px 6px;border:1px solid var(--line);border-radius:6px;background:var(--bg);color:var(--fg)}
textarea{width:100%;font:13px/1.4 ui-monospace,monospace;padding:8px;border:1px solid var(--line);border-radius:8px;background:var(--bg);color:var(--fg)}
.row{display:flex;gap:16px;flex-wrap:wrap}.row>*{flex:1 1 300px}.flash{padding:8px 12px;border-radius:8px;background:var(--card);border:1px solid var(--acc);margin-bottom:16px}
.stat{font-size:1.6em;font-weight:600}.qr svg{width:220px;height:220px;background:#fff;border-radius:8px}
nav{display:flex;justify-content:space-between;align-items:center}
"""


def page(title, body, csrf=""):
    logout = (f'<form class="inline" method="post" action="/admin/logout"><input type="hidden" name="csrf" value="{esc(csrf)}">'
              f'<button>Sign out</button></form>') if csrf else ""
    return (f'<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" '
            f'content="width=device-width,initial-scale=1"><title>{esc(title)}</title><style>{CSS}</style></head>'
            f'<body><main><nav><h1><a href="/admin" style="color:inherit;text-decoration:none">Analog Redial server</a></h1>'
            f'{logout}</nav>{body}</main></body></html>')


def button(action, label, csrf, fields, cls="", confirm="", title=""):
    hidden = "".join(f'<input type="hidden" name="{esc(k)}" value="{esc(v)}">' for k, v in fields.items())
    onsub = f' onsubmit="return confirm({esc(json.dumps(confirm))})"' if confirm else ""
    tip = f' title="{esc(title)}"' if title else ""
    return (f'<form class="inline" method="post" action="{esc(action)}"{onsub}>'
            f'<input type="hidden" name="csrf" value="{esc(csrf)}">{hidden}'
            f'<button class="{cls}"{tip}>{esc(label)}</button></form>')


class Admin:
    def __init__(self, svc):
        self.svc = svc
        self.sessions = {}     # token -> (expires, csrf)
        self.fails = {}        # ip -> [times]
        self.lock = threading.Lock()

    # -- sessions --------------------------------------------------------

    def session(self, cookie_header):
        m = re.search(r"(?:^|;\s*)redial_admin=([0-9a-f]{64})", cookie_header or "")
        if not m:
            return None
        with self.lock:
            s = self.sessions.get(m.group(1))
            if not s or s[0] < time.time():
                self.sessions.pop(m.group(1), None)
                return None
            return m.group(1), s[1]

    def login(self, ip, password):
        now = time.time()
        with self.lock:
            f = [t for t in self.fails.get(ip, []) if now - t < 900]
            self.fails[ip] = f
            if len(f) >= 5:
                return None, "Too many wrong passwords: wait 15 minutes."
        stored = self.svc.cfg.get("admin_password_hash", "")
        if not stored:
            return None, "No admin password is set: run set-admin-password on the server."
        if not check_password(password, stored):
            with self.lock:
                self.fails.setdefault(ip, []).append(now)
            return None, "Wrong password."
        token, csrf = secrets.token_hex(32), secrets.token_hex(16)
        with self.lock:
            self.sessions = {k: v for k, v in self.sessions.items() if v[0] > now}
            self.sessions[token] = (now + SESSION_S, csrf)
        return token, None

    def logout(self, token):
        with self.lock:
            self.sessions.pop(token, None)

    # -- data --------------------------------------------------------------

    def snapshot(self):
        cfg = self.svc.cfg
        with rp.locked_state(cfg) as st:
            st = json.loads(json.dumps(st))   # a copy to read outside the lock
        live = contacts(cfg)
        log = calls()
        by_num = {}
        for n, v in st["numbers"].items():
            by_num[n] = v["board_id"]
        stats = {}
        for c in log:
            for who, k in ((c["src"], "out"), (c["dst"], "in")):
                b = by_num.get(who)
                if b:
                    s = stats.setdefault(b, {"out": 0, "in": 0, "talk": 0})
                    s[k] += 1
                    if c["result"] == "ANSWERED":
                        s["talk"] += c["talk"]
        return cfg, st, live, log, by_num, stats

    @staticmethod
    def nums_html(st, b):
        """A board's numbers, each with its line's name: "4244 <b>Max</b>"."""
        lab = rp.labels_of(st, b)
        return ", ".join(esc(n) + (f" <b>{esc(lab[n])}</b>" if n in lab else "") for n in rp.numbers_of(st, b))

    def board_name(self, st, b):
        return st["boards"].get(b, {}).get("name") or b

    # -- pages -------------------------------------------------------------

    def dashboard(self, csrf, flash=""):
        cfg, st, live, log, by_num, stats = self.snapshot()
        health = server_health()
        active = active_calls(cfg)
        online = sum(1 for n in st["numbers"] if live.get(n, {}).get("status") == "Avail")
        out = []
        if flash:
            out.append(f'<div class="flash">{flash}</div>')
        talk_total = sum(c["talk"] for c in log if c["result"] == "ANSWERED")
        out.append('<div class="card row">'
                   f'<div><div class="stat">{len(cfg["keys"])}</div><div class="mute">households</div></div>'
                   f'<div><div class="stat">{len(st["boards"])}</div><div class="mute">boards</div></div>'
                   f'<div><div class="stat">{online}/{len(st["numbers"])}</div><div class="mute">lines online</div></div>'
                   f'<div><div class="stat">{"?" if active is None else active}</div><div class="mute">calls now</div></div>'
                   f'<div><div class="stat">{len(log)}</div><div class="mute">calls, 30 days ({talk_total // 60} min talking)</div></div>'
                   f'<div><div class="stat">{health.get("mem_free_mb", "?")} MB</div><div class="mute">memory free of {health.get("mem_total_mb", "?")}; load {health.get("load", "?")}</div></div>'
                   '</div>')

        # how-to, open until there's someone besides the first household
        out.append(f'<details class="card"{" open" if len(cfg["keys"]) <= 1 else ""}>'
                   '<summary><b>How to add a household</b> <span class="mute">(a friend or neighbor '
                   'with their own board)</span></summary>'
                   f'<pre id="howto" style="white-space:pre-wrap;font:inherit;margin:.6em 0">{esc(ADMIN_STEPS)}</pre>'
                   '<button onclick="navigator.clipboard.writeText(document.getElementById(\'howto\').textContent);'
                   'this.textContent=\'Copied\'">Copy these steps</button>'
                   f' <span class="mute">Their board needs firmware {esc(MIN_FIRMWARE)} or later; the invite '
                   'message tells them how to get it.</span></details>')

        # households and their boards
        out.append('<div class="card"><h2>Households</h2>')
        for k in cfg["keys"]:
            boards = sorted((b for b, v in st["boards"].items() if v["key_id"] == k["id"]),
                            key=lambda b: self.board_name(st, b).lower())
            out.append(f'<p style="margin:.8em 0 .3em"><b>{esc(k.get("label") or k["id"])}</b> '
                       f'<span class="mute">key {esc(k["id"])}, {len(boards)}/{k.get("max_boards", 10)} boards, '
                       f'numbers {k.get("number_min", 1000)}-{k.get("number_max", 9999)}</span> '
                       f'<a href="/admin/invite?key={urllib.parse.quote(k["id"])}" title="The setup message and QR code '
                       'to send this household, with an invite code for one of your circles">Invite message</a> '
                       f'<button data-key="{esc(k["id"] + "." + k["secret"])}" '
                       'onclick="navigator.clipboard.writeText(this.dataset.key);this.textContent=\'Copied\'" '
                       'title="Copies this household\'s enrollment key (name.secret), to paste into a board\'s '
                       'Settings &gt; VoIP &gt; Automatic setup">Copy key</button> '
                       + button("/admin/key/delete", "Delete key", csrf, {"key": k["id"]}, "danger",
                                f"Delete the key {k['id']}? New boards can't use it; boards already set up keep working "
                                "until you remove them.",
                                title="No new boards can join with this key; boards already set up keep "
                                      "working until you remove them") + '</p>')
            if not boards:
                made = (" Key made " + time.strftime("%b %d", time.localtime(k["created"])) + ".") \
                    if k.get("created") else ""
                out.append('<p class="mute">Waiting for their first board: nobody has set one up with this '
                           f'key yet.{made} Send them the <a href="/admin/invite?key={urllib.parse.quote(k["id"])}">'
                           'invite message</a>; their board shows up here when it registers.</p>')
                continue
            out.append('<table><tr><th>Board</th><th>Numbers</th><th>Status</th><th>Last heard</th>'
                       '<th>Calls out / in</th><th>Talk time</th><th>Firmware</th><th></th></tr>')
            for b in boards:
                v = st["boards"][b]
                nums = rp.numbers_of(st, b)
                stat = []
                for n in nums:
                    c = live.get(n)
                    if c and c["status"] == "Avail":
                        stat.append(f'<span class="ok">{esc(n)} online</span> <span class="mute">{esc(c["rtt"])} ms</span>')
                    else:
                        stat.append(f'<span class="bad">{esc(n)} offline</span>')
                s = stats.get(b, {"out": 0, "in": 0, "talk": 0})
                ip = v.get("last_ip", "")
                out.append(f'<tr><td>{esc(self.board_name(st, b))}<br><span class="mute">{esc(b)}</span></td>'
                           f'<td>{self.nums_html(st, b) or "-"}</td><td>{"<br>".join(stat) or "-"}</td>'
                           f'<td>{ago(v.get("last_seen"))}<br><span class="mute">{esc(ip)}</span></td>'
                           f'<td>{s["out"]} / {s["in"]}</td><td>{mins(s["talk"])}</td>'
                           f'<td class="mute">{esc(v.get("fw", ""))}</td>'
                           '<td>' + button("/admin/board/revoke", "Remove", csrf, {"board": b}, "danger",
                                           f"Remove {self.board_name(st, b)}? Its numbers stop working at once and it "
                                           "leaves its circles. It can come back only with a key.",
                                           title="Takes this board off the server: its numbers stop working "
                                                 "and it leaves its circles") + '</td></tr>')
            out.append('</table>')
        out.append('<form method="post" action="/admin/household/new" style="margin-top:1em">'
                   f'<input type="hidden" name="csrf" value="{esc(csrf)}"><b>New household</b> '
                   '<input name="label" placeholder="Name, e.g. The Smiths" required maxlength="40"> '
                   '<input name="max_boards" type="number" min="1" max="50" value="5" style="width:4.5em" title="Boards it may enroll"> '
                   '<button class="primary" title="Makes an enrollment key for a new household (their name, '
                   'and how many boards it may set up) and opens its invite page">Make key</button></form></div>')

        # circles
        out.append('<div class="card"><h2>Circles</h2>')
        if not cfg["circles"]:
            out.append('<p class="mute">Circles are off on this server: every board can call every other.</p>')
        circles = sorted(st.get("circles", {}).items(), key=lambda kv: kv[1]["name"].lower())
        all_boards = sorted(st["boards"], key=lambda b: self.board_name(st, b).lower())
        for cid, c in circles:
            rows = []
            for b in c["members"]:
                info = rp.member_info(c, b)
                fid = f"l-{cid}-{b}"
                rows.append(
                    f'<tr><td>{esc(self.board_name(st, b))}</td><td>{self.nums_html(st, b) or "-"}</td>'
                    f'<td><form id="{esc(fid)}" method="post" action="/admin/circle/listed">'
                    f'<input type="hidden" name="csrf" value="{esc(csrf)}">'
                    f'<input type="hidden" name="circle" value="{esc(cid)}">'
                    f'<input type="hidden" name="board" value="{esc(b)}"></form>'
                    f'<label title="Unticked: the other members don\'t see this board in their list '
                    f'(it can still call and be called)"><input form="{esc(fid)}" type="checkbox" name="listed" '
                    f'value="1"{" checked" if info["listed"] else ""}> listed</label> '
                    f'<button form="{esc(fid)}">Save</button></td><td>'
                    + button("/admin/circle/remove", "Remove", csrf, {"circle": cid, "board": b}, "danger",
                             f"Take {self.board_name(st, b)} out of {c['name']}?") + '</td></tr>')
            pending = sum(1 for i in st.get("invites", {}).values() if i["circle"] == cid and i["expires"] > time.time())
            opts = "".join(f'<option value="{esc(b)}">{esc(self.board_name(st, b))}</option>'
                           for b in all_boards if b not in c["members"])
            out.append(f'<p style="margin:.8em 0 .3em"><b>{esc(c["name"])}</b> <span class="mute">{esc(cid)}'
                       f'{f", {pending} unused invite code" + ("s" if pending != 1 else "") if pending else ""}</span> '
                       + button("/admin/circle/delete", "Delete circle", csrf, {"circle": cid}, "danger",
                                f"Delete the circle {c['name']}? Its members can no longer call each other.")
                       + '</p>' + ('<table><tr><th>Board</th><th>Numbers</th><th>Shown</th><th></th></tr>'
                                   + "".join(rows) + '</table>' if rows else '<p class="mute">no members</p>')
                       + (f'<form method="post" action="/admin/circle/add"><input type="hidden" name="csrf" '
                                   f'value="{esc(csrf)}"><input type="hidden" name="circle" value="{esc(cid)}">'
                                   f'<select name="board">{opts}</select> <button title="Lets this board call, and be called by, '
                                   f'everyone in {esc(c["name"])}">Add to circle</button></form>' if opts else ""))
        out.append('<form method="post" action="/admin/circle/new" style="margin-top:1em">'
                   f'<input type="hidden" name="csrf" value="{esc(csrf)}"><b>New circle</b> '
                   '<input name="name" placeholder="e.g. Friends" required maxlength="24"> '
                   '<button title="A group of boards from different households that may call each other. '
                   'Add your own boards to it, then invite others with a code">Make circle</button></form></div>')

        # recent calls
        out.append('<div class="card"><h2>Recent calls</h2>')
        if not log:
            out.append('<p class="mute">No calls in the last 30 days.</p>')
        else:
            def who(n):
                b = by_num.get(n)
                return f'{esc(self.board_name(st, b))} <span class="mute">{esc(n)}</span>' if b else f'<span class="mute">{esc(n)}</span>'
            out.append('<table><tr><th>When</th><th>From</th><th>To</th><th>Talk</th><th>Result</th></tr>')
            for c in log[:40]:
                res = {"ANSWERED": "answered", "NO ANSWER": "no answer", "BUSY": "busy", "FAILED": "failed"}.get(c["result"], c["result"].lower())
                out.append(f'<tr><td>{time.strftime("%b %d %H:%M", time.localtime(c["start"]))}</td>'
                           f'<td>{who(c["src"])}</td><td>{who(c["dst"])}</td>'
                           f'<td>{mins(c["talk"]) if c["result"] == "ANSWERED" else "-"}</td><td>{esc(res)}</td></tr>')
            out.append('</table>')
        out.append('</div>')
        return page("Analog Redial server", "".join(out), csrf)

    def invite_page(self, csrf, key_id, code=None, circle_id=""):
        cfg, st, live, log, by_num, stats = self.snapshot()
        k = next((k for k in cfg["keys"] if k["id"] == key_id), None)
        if not k:
            return None
        secret = f'{k["id"]}.{k["secret"]}'
        circle = st.get("circles", {}).get(circle_id, {})
        labels = {n: v.get("label", "") for n, v in st["numbers"].items()}
        ours = ", ".join(f"555 {n}" + (f" ({labels[n]})" if labels.get(n) else "")
                         for b in circle.get("members", []) for n in rp.numbers_of(st, b))
        msg = invite_message(cfg, secret, code, circle.get("name", ""), ours)
        link = join_link(cfg, secret, code)
        qr = qr_svg(link)
        circles = sorted(st.get("circles", {}).items(), key=lambda kv: kv[1]["name"].lower())
        opts = "".join(f'<option value="{esc(cid)}"{" selected" if cid == circle_id else ""}>{esc(c["name"])}</option>'
                       for cid, c in circles)
        body = [f'<p><a href="/admin">&larr; Back</a></p><div class="card"><h2>Invite: {esc(k.get("label") or k["id"])}</h2>',
                '<p class="mute">Send this to them privately (a message app is better than email): the key lets '
                'boards join their household.</p>']
        if circles:
            body.append('<form method="post" action="/admin/invite">'
                        f'<input type="hidden" name="csrf" value="{esc(csrf)}"><input type="hidden" name="key" value="{esc(key_id)}">'
                        f'Add an invite code for <select name="circle">{opts}</select> '
                        '<button>Make code</button> <span class="mute">(one use, 7 days)</span></form>')
        body.append('<div class="row" style="margin-top:1em"><div>'
                    f'<textarea id="msg" rows="17" readonly>{esc(msg)}</textarea>'
                    '<p><button class="primary" onclick="navigator.clipboard.writeText(document.getElementById(\'msg\').value);'
                    'this.textContent=\'Copied\'">Copy message</button> '
                    f'<a href="mailto:?subject={urllib.parse.quote("Calling us from your Analog Redial")}'
                    f'&body={urllib.parse.quote(msg)}">Open in email</a> &nbsp; '
                    f'<a href="sms:?&body={urllib.parse.quote(msg)}">Open in Messages</a></p></div>')
        body.append('<div class="qr"><p><b>Or scan to set up</b></p>'
                    + (qr or '<p class="mute">Install qrencode on the server for a QR code.</p>')
                    + '<p class="mute">Scanned with a phone on the same Wi-Fi as the board, this opens the board\'s '
                      'page with the address, key and code filled in (needs firmware '
                      f'{MIN_FIRMWARE} or later and a board named "phone"; otherwise use the message).</p></div></div></div>')
        return page("Invite", "".join(body), csrf)

    # -- actions -----------------------------------------------------------

    def act(self, path, form):
        cfg = self.svc.cfg
        if path == "/admin/household/new":
            label = re.sub(r"[^A-Za-z0-9 '&.,_-]", "", form.get("label", "")).strip()[:40]
            if not label:
                return "Give the household a name.", None
            same = next((k for k in cfg["keys"] if (k.get("label") or "").lower() == label.lower()), None)
            if same:
                return (f"There's already a household called {label} (key {same['id']}): use its Invite "
                        "message or Copy key, or pick another name.", None)
            base = re.sub(r"[^a-z0-9]+", "-", label.lower()).strip("-")[:24] or "household"
            ids = {k["id"] for k in cfg["keys"]}
            kid, i = base, 2
            while kid in ids:
                kid, i = f"{base}-{i}", i + 1
            try:
                maxb = max(1, min(50, int(form.get("max_boards", "5"))))
            except ValueError:
                maxb = 5
            rp.add_key(self.svc.config_path, kid, label, 1000, 9999, maxb)
            self.svc.reload_config()
            return None, f"/admin/invite?key={urllib.parse.quote(kid)}"
        if path == "/admin/key/delete":
            kid = form.get("key", "")
            rp.delete_key(self.svc.config_path, kid)
            self.svc.reload_config()
            return f"Deleted the key {kid}. Its boards keep working until you remove them.", None
        with rp.locked_state(cfg) as st:
            name = lambda b: self.board_name(st, b)
            if path == "/admin/board/revoke":
                b = form.get("board", "")
                if b not in st["boards"]:
                    return "No such board.", None
                n = name(b)
                del st["boards"][b]
                for num in [x for x, v in st["numbers"].items() if v["board_id"] == b]:
                    del st["numbers"][num]
                rp.drop_from_circles(st, b)
                rp.apply_to_asterisk(cfg, st)
                return f"Removed {n}.", None
            if path == "/admin/circle/new":
                nm = re.sub(r"[^A-Za-z0-9 '_-]", "", form.get("name", "")).strip()[:24]
                if not nm:
                    return "Give the circle a name.", None
                cid = "c" + secrets.token_hex(4)
                st.setdefault("circles", {})[cid] = {"name": nm, "members": [], "created": int(time.time())}
                return f"Made the circle {nm}. Add boards to it, or make an invite code.", None
            c = st.get("circles", {}).get(form.get("circle", ""))
            if not c:
                return "No such circle.", None
            cid = form["circle"]
            if path == "/admin/circle/delete":
                del st["circles"][cid]
                st["invites"] = {h: v for h, v in st.get("invites", {}).items() if v["circle"] != cid}
                rp.apply_to_asterisk(cfg, st)
                return f"Deleted the circle {c['name']}.", None
            b = form.get("board", "")
            if b not in st["boards"]:
                return "No such board.", None
            if path == "/admin/circle/add":
                if b not in c["members"]:
                    c["members"].append(b)
                    rp.apply_to_asterisk(cfg, st)
                return f"Added {name(b)} to {c['name']}.", None
            if path == "/admin/circle/remove":
                if b in c["members"]:
                    rp.remove_member(c, b)
                    rp.apply_to_asterisk(cfg, st)
                return f"Took {name(b)} out of {c['name']}.", None
            if path == "/admin/circle/listed":
                if b not in c["members"]:
                    return f"{name(b)} isn't in {c['name']}.", None
                rp.set_member_info(c, b, form.get("listed") == "1")
                return (f"{name(b)} is {'listed' if form.get('listed') == '1' else 'hidden'} in {c['name']}.", None)
        return "Unknown action.", None

    def make_invite_code(self, circle_id):
        cfg = self.svc.cfg
        with rp.locked_state(cfg) as st:
            if circle_id not in st.get("circles", {}):
                return None
            code = "".join(secrets.choice(rp.INVITE_ALPHABET) for _ in range(8))
            st.setdefault("invites", {})[rp.invite_hash(code)] = {
                "circle": circle_id, "by": "admin", "expires": int(time.time()) + cfg["invite_days"] * 86400}
        return code[:4] + "-" + code[4:]


def make_admin_handler(admin):
    class H(http.server.BaseHTTPRequestHandler):
        server_version = "redial-admin"
        sys_version = ""

        def client_ip(self):
            fwd = self.headers.get("X-Forwarded-For", "")
            return fwd.split(",")[0].strip() if fwd else self.client_address[0]

        def secure(self):
            return self.headers.get("X-Forwarded-Proto", "") == "https"

        def send(self, status, body, ctype="text/html; charset=utf-8", headers=()):
            data = body.encode() if isinstance(body, str) else body
            self.send_response(status)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Frame-Options", "DENY")
            self.send_header("Referrer-Policy", "no-referrer")
            self.send_header("Content-Security-Policy",
                             "default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
                             "img-src data:; form-action 'self'; frame-ancestors 'none'")
            for k, v in headers:
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(data)

        def redirect(self, loc, headers=()):
            self.send_response(303)
            self.send_header("Location", loc)
            self.send_header("Content-Length", "0")
            for k, v in headers:
                self.send_header(k, v)
            self.end_headers()

        def form(self):
            n = int(self.headers.get("Content-Length") or 0)
            if n > 8192:
                return {}
            return {k: v[0] for k, v in urllib.parse.parse_qs(self.rfile.read(n).decode(errors="replace")).items()}

        def login_page(self, msg=""):
            body = ('<div class="card" style="max-width:360px"><h2>Sign in</h2>'
                    + (f'<p class="bad">{esc(msg)}</p>' if msg else "")
                    + '<form method="post" action="/admin/login"><p><input type="password" name="password" '
                      'autofocus required style="width:100%" placeholder="Admin password"></p>'
                      '<button class="primary">Sign in</button></form></div>')
            return page("Sign in", body)

        def do_GET(self):
            path, _, query = self.path.partition("?")
            if not path.startswith("/admin"):
                return self.send(404, "Not found", "text/plain")
            admin.svc.reload_config()
            s = admin.session(self.headers.get("Cookie"))
            if path == "/admin/login" or not s:
                return self.send(200, self.login_page())
            token, csrf = s
            q = {k: v[0] for k, v in urllib.parse.parse_qs(query).items()}
            if path in ("/admin", "/admin/"):
                return self.send(200, admin.dashboard(csrf, q.get("msg", "") and esc(q["msg"])))
            if path == "/admin/invite":
                p = admin.invite_page(csrf, q.get("key", ""))
                return self.send(200, p) if p else self.redirect("/admin?msg=No+such+household")
            return self.send(404, "Not found", "text/plain")

        def do_POST(self):
            path = self.path.partition("?")[0]
            if not path.startswith("/admin"):
                return self.send(404, "Not found", "text/plain")
            admin.svc.reload_config()
            form = self.form()
            if path == "/admin/login":
                token, err = admin.login(self.client_ip(), form.get("password", ""))
                if not token:
                    return self.send(403, self.login_page(err))
                cookie = (f"redial_admin={token}; Path=/admin; HttpOnly; SameSite=Strict; Max-Age={SESSION_S}"
                          + ("; Secure" if self.secure() else ""))
                return self.redirect("/admin", [("Set-Cookie", cookie)])
            s = admin.session(self.headers.get("Cookie"))
            if not s or not hmac.compare_digest(form.get("csrf", ""), s[1]):
                return self.send(403, self.login_page("Your session ran out: sign in again."))
            token, csrf = s
            if path == "/admin/logout":
                admin.logout(token)
                return self.redirect("/admin/login", [("Set-Cookie", "redial_admin=; Path=/admin; Max-Age=0")])
            if path == "/admin/invite":
                code = admin.make_invite_code(form.get("circle", ""))
                p = admin.invite_page(csrf, form.get("key", ""), code, form.get("circle", ""))
                return self.send(200, p) if p else self.redirect("/admin?msg=No+such+household")
            try:
                msg, loc = admin.act(path, form)
            except Exception as e:          # show it, rather than a blank page
                sys.stderr.write(f"admin action {path} failed: {e!r}\n")
                msg, loc = f"That didn't work: {e}", None
            if loc:
                return self.redirect(loc)
            return self.redirect("/admin?msg=" + urllib.parse.quote(msg or ""))

        def log_message(self, fmt, *args):
            pass

    return H


def start(svc):
    """Serves the admin page on 127.0.0.1:admin_port in a background thread."""
    port = svc.cfg.get("admin_port", 8079)
    if not port:
        return None
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), make_admin_handler(Admin(svc)))
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    print(f"redial-provisioner admin page on 127.0.0.1:{port}", flush=True)
    return srv
