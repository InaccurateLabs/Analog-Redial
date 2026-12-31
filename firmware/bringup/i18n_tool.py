#!/usr/bin/env python3
"""Translations of the web pages: collect the English texts, keep each language's
file in step, check it.

The pages are translated in the browser by firmware/components/webui/tr.js, from
firmware/assets/i18n/<lang>.json: {"strings": {"English text": "translation"}}.
The keys are whatever tr.js looks up, so this tool gets them by running tr.js
itself (in headless Chrome) on every page of a real board:

  ./i18n_tool.py collect 192.168.0.50 [more boards]   # -> assets/i18n/catalog.json
  ./i18n_tool.py update fr        # add new keys (empty) to fr.json, list the obsolete ones
  ./i18n_tool.py check fr         # placeholders and tags must match the English
  ./i18n_tool.py stats

collect adds to the catalogue (different boards show different cards: a payphone,
a two-line board, one with Bluetooth), so run it against several. --fresh starts
it over. Texts built by page scripts are picked out of the scripts' own strings,
marked "js": some are fragments nobody will ever look up; leave those empty.

See docs/translating.md.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
I18N = HERE.parent / "assets" / "i18n"
TRJS = HERE.parent / "components" / "webui" / "tr.js"
CATALOG = I18N / "catalog.json"
CHROME = "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"

PAGES = ["/", "/recordings", "/login", "/join", "/direct"] + [
    "/settings?tab=" + t for t in
    ("general", "phone", "dialcodes", "clock", "games", "hunt", "payphone", "payphone&sub=all", "voip",
     "bluetooth", "home", "osc", "hardware", "storage", "diag")]


def curl(url: str) -> str | None:
    r = subprocess.run(["curl", "-s", "-m", "30", "-w", "\n%{http_code}", url], capture_output=True)
    body, _, code = r.stdout.decode("utf-8", "replace").rpartition("\n")
    return body if r.returncode == 0 and code == "200" else None


def chrome_dom(page: Path, profile: Path) -> str:
    out = page.with_suffix(".dom")
    with open(out, "w") as fh:
        proc = subprocess.Popen([CHROME, "--headless=new", "--disable-gpu", "--no-first-run",
                                 "--no-default-browser-check", f"--user-data-dir={profile}",
                                 "--virtual-time-budget=3000", "--dump-dom", f"file://{page}"],
                                stdout=fh, stderr=subprocess.DEVNULL)
    try:
        deadline = time.time() + 60
        while time.time() < deadline:
            time.sleep(0.3)
            dom = out.read_text(errors="replace")
            if "</html>" in dom or proc.poll() is not None:
                return dom
        sys.exit(f"timed out on {page}")
    finally:
        if proc.poll() is None:
            proc.kill()


PROSE = re.compile(r"[A-Za-z]{3,} [A-Za-z]{2,}")


def js_strings(html: str) -> list[str]:
    """Quoted strings in the page's scripts that read like text for a person."""
    found = []
    for script in re.findall(r"<script\b[^>]*>(.*?)</script>", html, flags=re.S | re.I):
        for m in re.finditer(r"'((?:[^'\\\n]|\\.){4,300})'|\"((?:[^\"\\\n]|\\.){4,300})\"", script):
            s = m.group(1) or m.group(2)
            s = re.sub(r"\\(['\"])", r"\1", s)
            if not PROSE.search(s) or re.search(r"[<>{}=;]|^/|\\[nux]|application/|Content-", s):
                continue
            found.append(re.sub(r"\s+", " ", s).strip())
    return found


NUM = re.compile(r"(^|[^A-Za-z0-9.</]|[^<]/|(?:^|[^A-Za-z0-9])v)(\d+(?:[.,:]\d+)*(?:-(?:alpha|beta|rc)\.\d+)?)")


def normalize(s: str, names: dict[str, str]) -> str:
    """What tr.js makes of a text before it gives up on an exact match."""
    n = [0]

    def num(m):
        n[0] += 1
        return m.group(1) + "{%d}" % (n[0] - 1)
    s = NUM.sub(num, s)
    for k, v in sorted(names.items(), key=lambda kv: -len(kv[1])):
        if len(v) >= 3:
            s = s.replace(v, "{" + k + "}")
    return s


# Never words for a translator: log lines, addresses, serial numbers, file names.
JUNK = re.compile(r"^Call .+ \(board to board\)$| \(line \{0\}\)$|^[IWE] \(\{0\}\) |<ba-add>|^var p=|^[0-9A-F{}]{6,}$|(?:[0-9A-Fa-f{}]{1,4}:){3}|voip_server_script|user@|^Here\'s the weather|^forecast from|\.(?:wav|mp3)$|^GPIO\d+|^v\{0\}-|^Menu: <1>|not translated yet$|^🇺🇸|\(this board\)$|^<1>[^<]+</1> \{0\} \{1\} · |(?:ago: .*|played .*)\.wav\b|^[\w.-]+\.[a-z]{2,}:\{0\}$|<1>Analog Redial</1>$|^AnalogRedial-|KB free at the lowest|^OutputEn|"
                  r"B free, largest block|^ota_|^ESP-IDF|^ES\d+$|^ESP\d|^[A-Z][a-z]{2} \{0\} \{1\} \{2\}$")


def unwanted(key: str, private: list[str]) -> bool:
    low = key.lower()
    return bool(JUNK.search(key)) or any(p and re.search(r"(?<![a-z])" + re.escape(p) + r"(?![a-z])", low) for p in private)


def collect(hosts: list[str], fresh: bool, skip: list[str]) -> None:
    if not os.path.exists(CHROME):
        sys.exit(f"Google Chrome not found at {CHROME}")
    cat = {} if fresh or not CATALOG.exists() else json.loads(CATALOG.read_text())["strings"]
    before = len(cat)
    trjs = TRJS.read_text()
    work = Path(tempfile.mkdtemp(prefix="i18n-collect-"))
    try:
        src = (HERE.parent / "components" / "webui" / "webui.c").read_text().lower()
        boards = {}
        # Names from your own setup (a town, a circle, a person) that must not reach the public catalogue:
        # one per line in assets/i18n/.private-words, which git ignores.
        pw = I18N / ".private-words"
        local = [w.strip().lower() for w in pw.read_text().splitlines() if w.strip()] if pw.exists() else []
        local += [w.lower() for w in skip]
        for host in hosts:
            st = curl(f"http://{host}/api/status")
            if not st:
                sys.exit(f"{host} doesn't answer")
            boards[host] = json.loads(st)
        # A board called "payphone" must not turn that word into {name} in every sentence.
        words = {b.get("board_name", "") for b in boards.values() if src.count(b.get("board_name", "").lower()) > 5}
        allnames = {b.get("board_name", "").lower() for b in boards.values()} | {x.lower() for x in skip}
        for host in hosts:
            st = boards[host]
            name = st.get("board_name", "")
            names = {} if name in words else {"host": name.lower().replace(" ", "-") + ".local", "name": name}
            private = [normalize(str(st.get(k, "")), {}).lower() for k in ("wifi_ssid",)]
            private = [p for p in private if re.search(r"[a-z]{3}", re.sub(r"\{\w+\}", "", p))]
            private += [n for n in allnames if n != name.lower() and n not in {w.lower() for w in words}]
            exact = allnames - {w.lower() for w in words}
            private += local
            for path in PAGES:
                html = curl(f"http://{host}{path}")
                if html is None:
                    print(f"  {host}{path}: skipped (no page)")
                    continue
                where = re.sub(r"^/settings\?tab=", "settings/", path).strip("/") or "status"
                for s in js_strings(html):
                    k = normalize(s, names)
                    if not unwanted(k, private):
                        cat.setdefault(k, {"where": where, "js": True})
                page = re.sub(r"<script\b.*?</script>", "", html, flags=re.S | re.I)
                page = re.sub(r'<meta http-equiv="refresh"[^>]*>', "", page, flags=re.I)
                page = re.sub(r'<meta name="trvars"[^>]*>|<style id="trh">.*?</style>', "", page, flags=re.S)
                tail = (('<meta name="trvars" content="host=%s;name=%s">' % (names["host"], names["name"])
                         if names else "") +
                        "<script>window.__trDict={};</script><script>" + trjs + "</script>"
                        "<script>var p=document.createElement('pre');p.id='trout';"
                        "p.textContent=JSON.stringify(Object.keys(window.__trMiss||{}));"
                        "document.body.appendChild(p);</script>")
                f = work / (re.sub(r"\W+", "_", host + path) + ".html")
                f.write_text(page.replace("</body>", tail + "</body>", 1) if "</body>" in page else page + tail)
                dom = chrome_dom(f, work / "profile")
                m = re.search(r'<pre id="trout">(.*?)</pre>', dom, flags=re.S)
                if not m:
                    print(f"  {host}{path}: the script produced nothing")
                    continue
                import html as htmllib
                keys = [k for k in json.loads(htmllib.unescape(m.group(1)))
                        if not unwanted(k, private) and k.lower() not in exact]
                new = 0
                for k in keys:
                    if k not in cat or cat[k].get("js"):
                        new += k not in cat
                        cat[k] = {"where": where}
                print(f"  {host}{path}: {len(keys)} texts, {new} new")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    I18N.mkdir(parents=True, exist_ok=True)
    CATALOG.write_text(json.dumps({"strings": cat}, ensure_ascii=False, indent=1) + "\n")
    print(f"catalogue: {len(cat)} texts ({len(cat) - before} new), "
          f"{sum(1 for v in cat.values() if v.get('js'))} of them from page scripts")


def load_lang(lang: str) -> dict:
    f = I18N / f"{lang}.json"
    return json.loads(f.read_text()) if f.exists() else {"_meta": {"lang": lang}, "strings": {}}


def save_lang(lang: str, data: dict) -> None:
    (I18N / f"{lang}.json").write_text(json.dumps(data, ensure_ascii=False, indent=1) + "\n")


def update(lang: str) -> None:
    cat = json.loads(CATALOG.read_text())["strings"]
    data = load_lang(lang)
    old = data["strings"]
    data["strings"] = {k: old.get(k, "") for k in cat}
    extra = {k: v for k, v in old.items() if k not in cat and v}
    data["strings"].update(extra)        # kept at the end: a text some other board or state may still show
    save_lang(lang, data)
    done = sum(1 for k in cat if data["strings"][k])
    print(f"{lang}: {done} of {len(cat)} translated, {len(cat) - done} empty, {len(extra)} not in the catalogue (kept)")


def marks(s: str) -> list[str]:
    return sorted(re.findall(r"\{\w+\}|</?\d+/?>|<br>", s))


def check(lang: str) -> int:
    bad = 0
    for k, v in load_lang(lang)["strings"].items():
        if v and marks(k) != marks(v):
            bad += 1
            print(f"placeholders differ:\n  en: {k}\n  {lang}: {v}")
    print(f"{lang}: {bad} problem(s)")
    return bad


def stats() -> None:
    cat = json.loads(CATALOG.read_text())["strings"]
    print(f"catalogue: {len(cat)} texts, {sum(len(k) for k in cat):,} characters")
    for f in sorted(I18N.glob("*.json")):
        if f.name != "catalog.json":
            s = json.loads(f.read_text())["strings"]
            print(f"  {f.stem}: {sum(1 for k in cat if s.get(k))} of {len(cat)} translated, {f.stat().st_size:,} bytes")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("collect")
    c.add_argument("hosts", nargs="+")
    c.add_argument("--fresh", action="store_true", help="start the catalogue again from nothing")
    c.add_argument("--skip", action="append", default=[], metavar="WORD",
                   help="leave out any text containing this (a name that is private to your network)")
    for name in ("update", "check"):
        sub.add_parser(name).add_argument("lang")
    sub.add_parser("stats")
    a = ap.parse_args()
    if a.cmd == "collect":
        collect(a.hosts, a.fresh, a.skip)
    elif a.cmd == "update":
        update(a.lang)
    elif a.cmd == "check":
        return 1 if check(a.lang) else 0
    else:
        stats()
    return 0


if __name__ == "__main__":
    sys.exit(main())
