#!/usr/bin/env python3
"""Bring-up bench: a web page on this computer for flashing and testing boards.

  . ~/esp/esp-idf/export.sh            # ESP-IDF shell: esptool, idf.py, pyserial
  python firmware/bringup/bench.py     # then open http://localhost:8765

Run it from Terminal, not from inside an editor: on macOS the app that starts it
needs Local Network permission to reach the board over Wi-Fi (audio upload).

The page shows the board on USB (chip, MAC, flash, board type) and has buttons for:

  Do everything        the button at the top: the flash-and-check run below, the
                       Bluetooth test when a BT401 answers, and, if nothing
                       failed, Reset for shipping
  Flash new board and run all checks
      erase the whole flash, build and flash the current tree for the board
      type, join the bench Wi-Fi, run every automatic check (self-test, v6
      parts and J10, microSD), then generate and upload the spoken prompts and
      (first_setup.py) and read them back
  Run checks           the automatic checks again, without flashing
  Upload audio         just the audio step
  Bluetooth test       bt_test.py: this computer pairs with the board's BT401
                       and checks audio both ways (needs bt_venv, see bt_test.py)
  Phone checks         the self-test's hands-on steps, one button each
  Reset for shipping   erase the settings partition (Wi-Fi password, name,
                       everything in Settings); uploaded audio stays. The board
                       comes up in setup mode, as a new owner expects.

Bench settings (the Wi-Fi a board joins for testing) live in
~/.analog_redial_bench.json, never in the repo. Each run's results are saved
to private/bench_results/<MAC>-<time>.json.

Only one job runs at a time; the server listens on localhost only.
"""

from __future__ import annotations

import datetime
import http.server
import json
import os
import re
import shutil
import socketserver
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
FIRMWARE = HERE.parent
REPO = FIRMWARE.parent
sys.path.insert(0, str(HERE))

import flash_board as fb                               # noqa: E402
from phone_serial import PhoneConsole, find_board_ports  # noqa: E402

PORT_HTTP = 8765
CONFIG = Path.home() / ".analog_redial_bench.json"
RESULTS = REPO / "private" / "bench_results"
BT_PY = HERE / "bt_venv" / "bin" / "python"

# ---------------------------------------------------------------- state ----
lock = threading.Lock()
state: dict = {
    "busy": False, "job": "", "step": "", "log": [],
    "board": {}, "checks": [], "human": [], "summary": "", "verdict": "",
}


def log(msg: str) -> None:
    with lock:
        state["log"].append(time.strftime("%H:%M:%S ") + msg.rstrip())
        del state["log"][:-2000]


def step(name: str) -> None:
    with lock:
        state["step"] = name
    log(f"== {name}")


def set_check(cid: str, name: str, result: str, detail: str = "", group: str = "") -> None:
    with lock:
        for c in state["checks"]:
            if c["id"] == cid:
                c.update(name=name, result=result, detail=detail, group=group or c["group"])
                return
        state["checks"].append({"id": cid, "name": name, "result": result, "detail": detail, "group": group})


def load_config() -> dict:
    try:
        return json.loads(CONFIG.read_text())
    except Exception:
        return {}


# ------------------------------------------------------------ helpers ----
def run(cmd: list[str], cwd: Path = FIRMWARE, timeout: float = 1800) -> int:
    """Run a command, streaming its output into the log."""
    log("$ " + " ".join(cmd))
    p = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
    end = time.time() + timeout
    assert p.stdout
    for line in p.stdout:
        line = re.sub(r"\x1b\[[0-9;]*m", "", line).rstrip()
        if line and "ba-add" not in line:
            log("  " + line)
        if time.time() > end:
            p.kill()
            log("  (timed out)")
            return 1
    return p.wait()


def the_port() -> str:
    ports = find_board_ports()
    if not ports:
        raise RuntimeError("no board on USB")
    if len(ports) > 1:
        raise RuntimeError("more than one board on USB: unplug the others")
    return ports[0]


def console(port: str, *cmds: str, timeout: float = 8, boot_wait: float = 15) -> dict[str, list[str]]:
    out: dict[str, list[str]] = {}
    with PhoneConsole(port) as con:
        if not con.is_alive(boot_wait):
            raise RuntimeError("the board's console doesn't answer")
        for c in cmds:
            lines = con.send(c, timeout_s=timeout)
            if any("Unrecognized command" in l for l in lines):
                # a log line from the board landed while the command was being typed: once more
                time.sleep(0.5)
                lines = con.send(c, timeout_s=timeout)
            out[c] = [l for l in lines if "ba-add" not in l and "bt401: rx" not in l]
            for l in out[c]:
                log(f"  [{c}] {l}")
    return out


def esptool(port: str, *args: str) -> str:
    p = subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32c6", "-p", port, *args],
                       capture_output=True, text=True)
    return p.stdout + p.stderr


def kv(lines: list[str]) -> dict:
    d = {}
    for l in lines:
        if ":" in l:
            k, v = l.split(":", 1)
            d[k.strip()] = v.strip()
    return d


# ------------------------------------------------------------- steps ----
def detect(read_firmware: bool = True) -> dict:
    step("Detect the board")
    port = the_port()
    chip = esptool(port, "chip_id")
    flash = fb.read_flash_size(port)
    b = {"port": port, "flash": flash or "?"}
    m = re.search(r"BASE MAC: ([0-9a-f:]{17})", chip)
    b["mac"] = m.group(1).upper() if m else "?"
    m = re.search(r"Chip is (.*)", chip)
    b["chip"] = m.group(1).strip() if m else "?"
    m = re.search(r"Manufacturer: (\w+)", esptool(port, "flash_id"))
    b["flash_vendor"] = m.group(1) if m else "?"
    if read_firmware:
        info = fb.read_board_info(port, boot_wait=6)
        b.update({k: info[k] for k in ("pcb", "pcb_hw", "lines", "ip", "host", "wifi") if k in info})
        key, why = fb.detect_board(info)
        b["type"], b["type_why"] = key or "", why
    with lock:
        state["board"].update(b)
    log(f"  {b}")
    return b


def flash(board_key: str) -> None:
    b = state["board"]
    port, size = b["port"], b.get("flash", "16MB")
    if size not in ("16MB", "8MB"):
        raise RuntimeError(f"unexpected flash size {size}")
    bdir, chain = fb.build_dir_for(board_key, size)
    base = ["idf.py", "-B", bdir, "-D", f"SDKCONFIG={bdir}/sdkconfig"]
    if not (FIRMWARE / bdir / "sdkconfig").exists():
        step(f"Create {bdir}")
        if run(base + ["-D", "SDKCONFIG_DEFAULTS=" + ";".join(chain), "set-target", "esp32c6"]) != 0:
            raise RuntimeError("set-target failed")
    step(f"Build {board_key} ({size})")
    if run(base + ["build"]) != 0:
        raise RuntimeError("build failed")
    step("Erase the whole flash")
    if run([sys.executable, "-m", "esptool", "--chip", "esp32c6", "-p", port, "erase_flash"]) != 0:
        raise RuntimeError("erase failed")
    step("Flash")
    if run(base + ["-p", port, "flash"]) != 0:
        raise RuntimeError("flash failed")
    set_check("flash", "Flashed " + board_key, "PASS", f"{bdir}, {size}", "Flash")


def join_wifi() -> str:
    cfg = load_config()
    port = state["board"]["port"]
    if not cfg.get("wifi_ssid"):
        set_check("wifi", "Wi-Fi", "skip", "no bench Wi-Fi set (Settings on this page)", "Network")
        return ""
    step("Join the bench Wi-Fi")
    info = kv(console(port, "board_info")["board_info"])
    if info.get("wifi") != "connected" or info.get("ip", "0.0.0.0") == "0.0.0.0":
        ssid, pw = cfg["wifi_ssid"].replace('"', '\\"'), cfg.get("wifi_pass", "").replace('"', '\\"')
        try:
            console(port, f'wifi_set "{ssid}" "{pw}"', timeout=45)
        except Exception as e:
            log(f"  ({e}; the board restarts to join)")
    ip = ""
    for _ in range(30):
        time.sleep(3)
        try:
            out = console(port, "wifi_status", boot_wait=20)["wifi_status"]
        except Exception:
            continue
        m = re.search(r"connected\s+ssid=(.*?)\s+ip=([\d.]+)\s+rssi=(-?\d+)", " ".join(out))
        if m and m.group(2) != "0.0.0.0":
            ip = m.group(2)
            set_check("wifi", "Wi-Fi", "PASS", f"{m.group(1)}, {ip}, {m.group(3)} dBm", "Network")
            break
    if not ip:
        set_check("wifi", "Wi-Fi", "FAIL", "didn't join " + cfg["wifi_ssid"], "Network")
    with lock:
        state["board"]["ip"] = ip
    return ip


SELFTEST_RE = re.compile(r"^(\S+)\s+(PASS|FAIL|WARN|skip|----)\s+(.*?)(?:\s{2,}(.*))?$")


def read_selftest(port: str) -> None:
    out = console(port, "selftest", timeout=20)["selftest"]
    human = []
    for l in out:
        m = SELFTEST_RE.match(l)
        if not m:
            continue
        cid, res, name, detail = m.group(1), m.group(2), m.group(3).strip(), (m.group(4) or "").strip()
        set_check("st_" + cid, name, res, detail, "Self-test")
        if res in ("----", "FAIL") and cid != "board":
            human.append({"id": cid, "name": name, "result": res})
    with lock:
        state["human"] = human


def checks() -> None:
    b = state["board"]
    port = b["port"]
    step("Automatic checks")
    out = console(port, "board_info", "i2c_scan", "hwcfg", timeout=10)
    info = kv(out["board_info"])
    with lock:
        state["board"].update({k: info[k] for k in ("pcb", "pcb_hw", "lines", "ip", "host", "wifi") if k in info})
    found = [l for l in out["i2c_scan"] if l.startswith("found")]
    set_check("i2c", "I²C devices", "PASS" if any("0x10" in l for l in found) else "FAIL",
              ", ".join(l.replace("found ", "") for l in found), "Board")
    set_check("hwcfg", "Hardware settings", "INFO", " ".join(out["hwcfg"]), "Board")
    if info.get("pcb_hw", "").startswith("v6"):
        v6 = console(port, "v6check j10", timeout=20)["v6check j10"]
        for i, l in enumerate(v6):
            m = re.match(r"(PASS|FAIL|INFO)\s+(.*)", l)
            if m:
                set_check(f"v6_{i}", m.group(2), m.group(1), "", "v6 parts")
    if "microSD yes" in " ".join(out["hwcfg"]):
        sd = " ".join(console(port, "sd_test", timeout=30)["sd_test"])
        ok = "verify OK" in sd or ("write" in sd and "OK" in sd and "fail" not in sd.lower())
        set_check("sd", "microSD write/read", "PASS" if ok else "FAIL", sd[-160:], "Board")
    read_selftest(port)


def confirm_hw() -> None:
    """Save the hardware the firmware detected (lines, microSD, Bluetooth) as confirmed."""
    port = state["board"]["port"]
    step("Confirm the hardware as detected")
    cur = " ".join(console(port, "hwcfg")["hwcfg"])
    m = re.search(r"lines (\d), microSD (\w+), Bluetooth module (\w+)", cur)
    if not m:
        raise RuntimeError("couldn't read hwcfg: " + cur)
    bt = {"BT401": "bt401", "BM64": "bm64"}.get(m.group(3), "none")
    console(port, f"hwcfg lines {m.group(1)} sd {1 if m.group(2) == 'yes' else 0} bt {bt}")
    read_selftest(port)


def audio(ip: str) -> None:
    if not ip:
        set_check("audio", "Spoken prompts and clips", "skip", "board not on Wi-Fi", "Audio")
        return
    step("Generate and upload audio")
    port = state["board"]["port"]
    rc = run([sys.executable, str(HERE / "first_setup.py"), "--port", port, "--host", ip,
              "--only", "network", "audio", "verify"], cwd=HERE)   # the clips (dialup.wav) are built in
    reach = subprocess.run(["curl", "-s", "-m", "5", "-o", "/dev/null", "-w", "%{http_code}",
                            f"http://{ip}/api/status"], capture_output=True, text=True).stdout
    if reach != "200":
        set_check("audio", "Spoken prompts and clips", "FAIL",
                  f"this computer can't reach {ip} over Wi-Fi (start the bench from Terminal: on macOS "
                  "the app that starts it needs Local Network permission)", "Audio")
        return
    rc2 = run([sys.executable, str(HERE / "gen_prompt.py"), "--sync", ip], cwd=HERE) if rc == 0 else 1
    set_check("audio", "Spoken prompts and clips", "PASS" if rc == 0 and rc2 == 0 else "FAIL",
              "first_setup.py audio/verify, gen_prompt.py --sync", "Audio")


def bluetooth() -> None:
    step("Bluetooth test (this computer as the phone)")
    if not BT_PY.exists():
        set_check("bt", "Bluetooth test", "FAIL", "set up bt_venv first (see bt_test.py)", "Bluetooth")
        return
    out: list[str] = []
    p = subprocess.Popen([str(BT_PY), str(HERE / "bt_test.py"), "--port", state["board"]["port"]],
                         cwd=HERE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    assert p.stdout
    for line in p.stdout:
        log("  " + line.rstrip())
        out.append(line.strip())
    p.wait()
    for l in out:
        m = re.match(r"(PASS|FAIL)\s+(pairing|Mac to board|board to Mac)\s+(.*)", l)
        if m:
            set_check("bt_" + m.group(2).replace(" ", "_"), "Bluetooth " + m.group(2), m.group(1), m.group(3), "Bluetooth")
    if not any(l.startswith(("PASS", "FAIL")) for l in out):
        set_check("bt_pairing", "Bluetooth test", "FAIL", (out[-1] if out else "no output"), "Bluetooth")


def human(cid: str, how: str) -> None:
    port = state["board"]["port"]
    if how == "run":
        step(f"Self-test step {cid}: do it now")
        console(port, f"selftest action {cid}", timeout=20)
    elif how == "ring":
        step(f"Ringing for {cid}")
        console(port, f"selftest stimulus {cid}", timeout=10)
        return
    elif how in ("pass", "fail"):
        console(port, f"selftest answer {cid} {1 if how == 'pass' else 0}")
    read_selftest(port)


def reset_for_shipping() -> None:
    port = state["board"]["port"]
    step("Erase the settings (nvs partition)")
    parttool = Path(os.environ.get("IDF_PATH", "")) / "components" / "partition_table" / "parttool.py"
    if run([sys.executable, str(parttool), "--port", port, "erase_partition", "--partition-name=nvs"]) != 0:
        raise RuntimeError("erase failed")
    esptool(port, "run")
    time.sleep(8)
    info = kv(console(port, "board_info", boot_wait=25)["board_info"])
    ok = info.get("wifi") == "setup"
    set_check("ship", "Reset for shipping", "PASS" if ok else "FAIL",
              f"setup network {info.get('setup_ap', '?')}, Wi-Fi {info.get('wifi', '?')}", "Shipping")
    name = state["board"].get("bt_name")
    if name and shutil.which("blueutil"):
        subprocess.run(["blueutil", "--unpair", name], capture_output=True)


def save_results() -> None:
    b = state["board"]
    if not b.get("mac"):
        return
    RESULTS.mkdir(parents=True, exist_ok=True)
    f = RESULTS / f"{b['mac'].replace(':', '')}-{datetime.datetime.now():%Y%m%d-%H%M%S}.json"
    with lock:
        f.write_text(json.dumps({"board": b, "checks": state["checks"], "job": state["job"]}, indent=1))
    log(f"results saved to {f.relative_to(REPO)}")


# --------------------------------------------------------------- jobs ----
def job_full(board_choice: str) -> None:
    with lock:
        state["checks"], state["human"] = [], []
    b = detect()
    key = board_choice if board_choice != "auto" else b.get("type")
    if not key:
        raise RuntimeError(f"can't tell the board type ({b.get('type_why')}): pick it in the menu")
    flash(key)
    time.sleep(4)
    detect()
    ip = join_wifi()
    checks()
    confirm_hw()
    audio(ip)
    console(state["board"]["port"], "selftest save")


def job_all(board_choice: str) -> None:
    """Flash, check, upload audio, the Bluetooth test when a module answers, and, if nothing
    failed, reset the board for shipping."""
    job_full(board_choice)
    with lock:
        bt = next((c for c in state["checks"] if c["id"] == "st_btlink"), None)
    if bt and bt["result"] == "PASS":
        if "BT401" in " ".join(c["detail"] for c in state["checks"] if c["id"] == "hwcfg"):
            bluetooth()
        else:
            set_check("bt", "Bluetooth test", "skip", "only the BT401 has a bench test", "Bluetooth")
    with lock:
        bad = [c["name"] for c in state["checks"] if c["result"] == "FAIL"]
        state["verdict"] = ""
    if bad:
        with lock:
            state["verdict"] = "FAIL: " + "; ".join(bad) + ". Not reset: fix it and run again."
        return
    reset_for_shipping()
    with lock:
        ship = next((c for c in state["checks"] if c["id"] == "ship"), None)
        state["verdict"] = ("PASS: ready to ship (settings erased; the phone checks still need a phone)"
                            if ship and ship["result"] == "PASS" else "FAIL: the reset for shipping didn't take")


JOBS = {
    "all": lambda a: job_all(a.get("board", "auto")),
    "detect": lambda a: detect(),
    "full": lambda a: job_full(a.get("board", "auto")),
    "checks": lambda a: (detect(), checks()),
    "wifi": lambda a: join_wifi(),
    "audio": lambda a: audio(join_wifi()),
    "bluetooth": lambda a: bluetooth(),
    "human": lambda a: human(a["id"], a["how"]),
    "save": lambda a: console(state["board"]["port"], "selftest save"),
    "confirm": lambda a: confirm_hw(),
    "ship": lambda a: reset_for_shipping(),
}
LABELS = {"all": "Do everything", "detect": "Detect", "full": "Flash and run all checks", "checks": "Run checks", "wifi": "Join Wi-Fi",
          "audio": "Upload audio", "bluetooth": "Bluetooth test", "human": "Phone check",
          "save": "Save results on the board", "confirm": "Confirm hardware", "ship": "Reset for shipping"}


def start_job(name: str, args: dict) -> str | None:
    with lock:
        if state["busy"]:
            return "busy"
        state.update(busy=True, job=LABELS[name], step="", summary="")
        if name == "all":
            state["verdict"] = ""

    def body():
        try:
            if name not in ("detect", "checks", "full", "all") and not state["board"].get("port"):
                detect()
            JOBS[name](args)
            with lock:
                bad = [c for c in state["checks"] if c["result"] == "FAIL"]
                state["summary"] = f"{LABELS[name]}: " + (f"{len(bad)} failed" if bad else "done")
        except Exception as e:
            log(f"ERROR: {e}")
            with lock:
                state["summary"] = f"{LABELS[name]}: stopped: {e}"
        finally:
            if name in ("all", "full", "checks", "bluetooth", "ship", "audio"):
                try:
                    save_results()
                except Exception as e:
                    log(f"(couldn't save results: {e})")
            with lock:
                state["busy"], state["step"] = False, ""
    threading.Thread(target=body, daemon=True).start()
    return None


# ---------------------------------------------------------------- web ----
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def reply(self, code: int, body: bytes, ctype: str = "application/json") -> None:
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/":
            self.reply(200, (HERE / "bench.html").read_bytes(), "text/html; charset=utf-8")
        elif self.path.startswith("/api/state"):
            since = int(re.search(r"since=(\d+)", self.path).group(1)) if "since=" in self.path else 0
            with lock:
                s = dict(state, log=state["log"][since:], log_len=len(state["log"]))
            cfg = load_config()
            s["config"] = {"wifi_ssid": cfg.get("wifi_ssid", ""), "has_pass": bool(cfg.get("wifi_pass"))}
            self.reply(200, json.dumps(s).encode())
        else:
            self.reply(404, b"{}")

    def do_POST(self):
        if self.headers.get("Origin") not in (None, f"http://localhost:{PORT_HTTP}", f"http://127.0.0.1:{PORT_HTTP}"):
            return self.reply(403, b'{"error":"origin"}')
        n = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(n) or b"{}")
        if self.path == "/api/run":
            name = body.get("job", "")
            if name not in JOBS:
                return self.reply(400, b'{"error":"no such job"}')
            err = start_job(name, body)
            self.reply(409 if err else 200, json.dumps({"error": err}).encode())
        elif self.path == "/api/config":
            cfg = load_config()
            cfg["wifi_ssid"] = body.get("wifi_ssid", "")
            if body.get("wifi_pass"):
                cfg["wifi_pass"] = body["wifi_pass"]
            CONFIG.write_text(json.dumps(cfg))
            CONFIG.chmod(0o600)
            self.reply(200, b"{}")
        else:
            self.reply(404, b"{}")


def main() -> int:
    if not shutil.which("idf.py"):
        sys.exit("run this from an ESP-IDF shell: . ~/esp/esp-idf/export.sh")

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
        allow_reuse_address = True

    srv = Server(("127.0.0.1", PORT_HTTP), Handler)
    print(f"Bring-up bench: http://localhost:{PORT_HTTP}   (Ctrl-C to stop)")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
