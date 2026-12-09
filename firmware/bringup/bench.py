#!/usr/bin/env python3
"""Bring-up bench: a web page on this computer for flashing and testing boards.

  . ~/esp/esp-idf/export.sh            # ESP-IDF shell: esptool, idf.py, pyserial
  python firmware/bringup/bench.py     # then open http://localhost:8765

Run it from Terminal, not from inside an editor: on macOS the app that starts it
needs Local Network permission to reach the board over Wi-Fi (audio upload).

The page shows the board on USB (chip, MAC, flash, board type) and has buttons for:

  Do everything        the button at the top: the flash-and-check run below, the
                       Bluetooth test when a BT401 answers, the line test when
                       the fixture is on USB. It leaves the board on the bench
                       Wi-Fi and paired with this Mac, for the phone checks and
                       a listening test; Reset for shipping (at the bottom of
                       the Test run tab) comes after, and reminds you to take a
                       microSD card out. It (and Flash new board) first clears the last
                       board's results and log; the Test run tab lists the
                       steps, shows the one running and each one's checks
  Flash new board and run all checks
      erase the whole flash, build and flash the current tree for the board
      type, join the bench Wi-Fi, run every automatic check (self-test, v6
      parts and J10, microSD), then generate and upload the spoken prompts and
      (first_setup.py) and read them back
  Module pre-test      a bare ESP32-C6 module, before it's soldered on: chip and
                       flash size, random data written and read back at the
                       start, middle and end of the flash, then the firmware
                       flashed, its console answering, and the bench Wi-Fi
  Bluetooth diagnosis  why a module doesn't answer or its audio test fails: a
                       UART probe, the GPIO15/16/17 lines and bridges between
                       them, and which audio direction to check. Runs by itself
                       in Do everything when "BT401 fitted" is ticked and the
                       module doesn't answer, or when its test fails
  (audio upload)       when the upload fails, the board's memory, storage,
                       Wi-Fi, uptime and its own log about it, then one retry
  Board diagnosis      why a board won't flash or start: on USB (and not on the
                       DevKit's UART port), the chip and its flash answering,
                       and a boot log (crash, brownout, boot loop). Runs by
                       itself when a flash-and-test run stops at detect, flash
                       or boot
  (pre-tested modules) a passing Module pre-test erases the module's settings,
                       keeps its firmware and formatted storage, and records its
                       MAC in private/bench_results/pretested.json. Flashing that
                       module later erases only its settings and rewrites the
                       firmware only if the build changed (esptool verify_flash)
  Flash                erase and flash the current tree, nothing else
  Flash and join Wi-Fi the same, then join the bench Wi-Fi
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
import tempfile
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
PRETESTED = RESULTS / "pretested.json"   # {MAC: {...}}: modules that passed the module pre-test

# ---------------------------------------------------------------- state ----
lock = threading.Lock()
state: dict = {
    "busy": False, "job": "", "step": "", "log": [],
    "board": {}, "checks": [], "human": [], "summary": "", "verdict": "",
    "stages": [], "stage": "", "run_id": 0,
    "shipped": None,
    "human_running": "",   # the phone check running now
    "sd_card": "", "reminder": "",   # a test microSD card in the board: remind to take it out   # the last Reset for shipping: the page says when the board can be unplugged
}

# The steps of a flash-and-test run, in order: the page lists them and shows where the run is.
STAGES = {"detect": "Detect the board", "flashtest": "Test the flash chip", "build": "Build the firmware",
          "erase": "Erase the flash", "flash": "Flash", "boot": "Start the new firmware",
          "wifi": "Join the bench Wi-Fi", "checks": "Automatic checks",
          "confirm": "Confirm the hardware", "audio": "Upload audio", "bt": "Bluetooth test",
          "line": "Line test", "ship": "Reset for shipping", "normal": "Restart the board normally"}
_FLASH = ["detect", "build", "erase", "flash", "boot"]
PLANS = {"all": _FLASH + ["wifi", "checks", "confirm", "audio", "line", "bt", "normal"],
         "full": _FLASH + ["wifi", "checks", "confirm", "audio"],
         "flashwifi": _FLASH + ["wifi"],
         "flash": _FLASH,
         "module": ["detect", "flashtest", "build", "erase", "flash", "boot", "wifi"]}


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
        state["checks"].append({"id": cid, "name": name, "result": result, "detail": detail, "group": group,
                                "stage": state["stage"]})


def _stage_result(key: str) -> str:
    rs = [c["result"] for c in state["checks"] if c.get("stage") == key]
    if "FAIL" in rs:
        return "FAIL"
    if "PASS" in rs or "WARN" in rs:
        return "PASS"
    return "skip" if rs and all(r == "skip" for r in rs) else "done"


def _close_stage() -> None:
    """With the lock held: finish the running stage, its result from its checks."""
    for st in state["stages"]:
        if st["status"] == "running":
            st.update(status=_stage_result(st["key"]), ended=time.time())
    state["stage"] = ""


def stage(key: str) -> None:
    """The run moves on to this stage (if the run has it and hasn't done it yet)."""
    with lock:
        st = next((x for x in state["stages"] if x["key"] == key and x["status"] == "pending"), None)
        if not st:
            return
        _close_stage()
        st.update(status="running", started=time.time())
        state["stage"] = key


def skip_stage(key: str, why: str) -> None:
    with lock:
        _close_stage()
        for st in state["stages"]:
            if st["key"] == key and st["status"] == "pending":
                st.update(status="skip", detail=why)


def finish_stages(error: str | None = None) -> None:
    with lock:
        for st in state["stages"]:   # a later step can change a result (confirming the hardware, a retry)
            if st["status"] in ("PASS", "FAIL", "done") and not st["detail"]:
                st["status"] = _stage_result(st["key"])
        for st in state["stages"]:
            if st["status"] == "running" and error:
                st.update(status="FAIL", detail=error, ended=time.time())
        _close_stage()
        for st in state["stages"]:
            if st["status"] == "pending":
                st.update(status="skip", detail="not reached" if error else "not run")


def load_config() -> dict:
    try:
        return json.loads(CONFIG.read_text())
    except Exception:
        return {}


# ------------------------------------------------------------ helpers ----
def run(cmd: list[str], cwd: Path = FIRMWARE, timeout: float = 1800, keep: list[str] | None = None) -> int:
    """Run a command, streaming its output into the log (and into keep, if given)."""
    log("$ " + " ".join(cmd))
    p = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
    end = time.time() + timeout
    assert p.stdout
    for line in p.stdout:
        line = re.sub(r"\x1b\[[0-9;]*m", "", line).rstrip()
        if line and "ba-add" not in line:
            log("  " + line)
            if keep is not None:
                keep.append(line)
        if time.time() > end:
            p.kill()
            log("  (timed out)")
            return 1
    return p.wait()


def usb_boards() -> dict[str, str]:
    """{port: MAC} for every board on USB. The C6's USB serial number is its MAC, so this
    needs no reset (esptool would restart the board)."""
    from serial.tools import list_ports
    return {p.device: (p.serial_number or "").upper() for p in list_ports.comports()
            if p.vid == 0x303A and "usbmodem" in p.device or p.device.startswith("/dev/ttyACM")}


def fixture_mac() -> str:
    return load_config().get("fixture_mac", "").upper()


def protected_macs() -> set[str]:
    """Boards the bench must never erase, flash or reset: the test fixture and any listed in
    the bench settings."""
    cfg = load_config()
    macs = {m.strip().upper() for m in cfg.get("protected_macs", []) if m.strip()}
    if cfg.get("fixture_mac"):
        macs.add(cfg["fixture_mac"].strip().upper())
    return macs


def guard(port: str, what: str) -> None:
    """Right before anything destructive: read the chip's own MAC and refuse a protected board."""
    out = esptool(port, "read_mac")
    m = re.search(r"BASE MAC: ([0-9a-f:]{17})", out) or re.search(r"MAC: ([0-9a-f:]{17})", out)
    if not m:
        raise RuntimeError(f"couldn't read the MAC on {port} before {what}: not going ahead")
    mac = m.group(1).upper()
    if mac in protected_macs():
        raise RuntimeError(f"{port} is {mac}, a protected board (the test fixture): refusing to {what}")
    if state["board"].get("mac") and mac != state["board"]["mac"]:
        raise RuntimeError(f"the board on {port} is now {mac}, not the {state['board']['mac']} detected: "
                           f"press Detect again")


def fixture_port() -> str | None:
    fm = fixture_mac()
    return next((p for p, m in usb_boards().items() if fm and m == fm), None) if fm else None


def the_port() -> str:
    """The board under test: the one board on USB that isn't protected. Two or more: stop."""
    prot = protected_macs()
    boards = usb_boards()
    ports = [p for p, m in boards.items() if m not in prot]
    if not ports:
        raise RuntimeError("no board on USB" + (" besides the test fixture" if boards else ""))
    if len(ports) > 1:
        raise RuntimeError("more than one board on USB besides the test fixture ("
                           + ", ".join(f"{boards[p] or '?'} on {p}" for p in ports) + "): unplug all but one")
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
            label = "wifi_set ***" if c.startswith("wifi_set") else c   # never the Wi-Fi password in the log
            for l in out[c]:
                log(f"  [{label}] {l}")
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
    stage("detect")
    step("Detect the board")
    port = the_port()
    chip = esptool(port, "chip_id")
    flash = fb.read_flash_size(port)
    b = {"port": port, "flash": flash or "?"}
    m = re.search(r"BASE MAC: ([0-9a-f:]{17})", chip)
    b["mac"] = m.group(1).upper() if m else "?"
    if b["mac"] in protected_macs():
        raise RuntimeError(f"{port} is {b['mac']}, the test fixture: it's never the board under test")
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


def flash(board_key: str, full: bool = False) -> None:
    """Build, then erase and flash. A module in the pre-test ledger only gets its settings erased
    (and the firmware written if the build changed); full=True always erases everything."""
    b = state["board"]
    port, size = b["port"], b.get("flash", "16MB")
    if size not in ("16MB", "8MB"):
        raise RuntimeError(f"unexpected flash size {size}")
    bdir, chain = fb.build_dir_for(board_key, size)
    base = ["idf.py", "-B", bdir, "-D", f"SDKCONFIG={bdir}/sdkconfig"]
    stage("build")
    if not (FIRMWARE / bdir / "sdkconfig").exists():
        step(f"Create {bdir}")
        if run(base + ["-D", "SDKCONFIG_DEFAULTS=" + ";".join(chain), "set-target", "esp32c6"]) != 0:
            raise RuntimeError("set-target failed")
    step(f"Build {board_key} ({size})")
    if run(base + ["build"]) != 0:
        raise RuntimeError("build failed")
    rec = None if full else pretested().get(b.get("mac", ""))
    if rec:
        # Passed the module pre-test: its flash was tested, erased and flashed then, and its storage
        # formatted. Only its settings need clearing, and the firmware only if the build changed since.
        stage("erase")
        guard(port, "erase its settings")
        step("Pre-tested module: erase only its settings")
        erase_settings(port)
        set_check("erase", "Erase", "PASS", f"settings only: module pre-tested {rec.get('at', '?')}", "Flash")
        stage("flash")
        step("Is this build already on it?")
        if verify_build(port, bdir):
            set_check("flash", "Flashed " + board_key, "PASS",
                      f"already has this build (compared with {bdir}, nothing rewritten)", "Flash")
            esptool(port, "run")
            return
        guard(port, "flash it")
        step("Flash (the build changed since the pre-test)")
        if run(base + ["-p", port, "flash"]) != 0:
            raise RuntimeError("flash failed")
        set_check("flash", "Flashed " + board_key, "PASS", f"{bdir}, {size} (no full erase: pre-tested)", "Flash")
        return
    stage("erase")
    guard(port, "erase it")
    step("Erase the whole flash")
    if run([sys.executable, "-m", "esptool", "--chip", "esp32c6", "-p", port, "erase_flash"]) != 0:
        raise RuntimeError("erase failed")
    stage("flash")
    guard(port, "flash it")
    step("Flash")
    if run(base + ["-p", port, "flash"]) != 0:
        raise RuntimeError("flash failed")
    set_check("flash", "Flashed " + board_key, "PASS", f"{bdir}, {size}", "Flash")


def pretested() -> dict:
    try:
        return json.loads(PRETESTED.read_text())
    except Exception:
        return {}


def erase_settings(port: str) -> None:
    parttool = Path(os.environ.get("IDF_PATH", "")) / "components" / "partition_table" / "parttool.py"
    if run([sys.executable, str(parttool), "--port", port, "erase_partition", "--partition-name=nvs"]) != 0:
        raise RuntimeError("erasing the settings failed")


def verify_build(port: str, bdir: str) -> bool:
    """Does the chip's flash hold exactly this build (bootloader, partition table, app, bundled
    audio)? esptool compares checksums on the chip, so nothing is read back in full."""
    lines = (FIRMWARE / bdir / "flash_args").read_text().split("\n")
    opts = lines[0].split()
    pairs = [l.split() for l in lines[1:] if l.strip()]
    pairs = [p for p in pairs if p[0] != "0xf000"]          # otadata: rewritten by any flash anyway
    args = [a for p in pairs for a in p]
    return run([sys.executable, "-m", "esptool", "--chip", "esp32c6", "-p", port, "--after", "no_reset",
                "verify_flash", *opts, *args], cwd=FIRMWARE / bdir) == 0


def join_wifi() -> str:
    cfg = load_config()
    port = state["board"]["port"]
    stage("wifi")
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
    before = (board_record(state["board"].get("mac", "")) or {}).get("phone", {})
    for l in out:
        m = SELFTEST_RE.match(l)
        if not m:
            continue
        cid, res, name, detail = m.group(1), m.group(2), m.group(3).strip(), (m.group(4) or "").strip()
        set_check("st_" + cid, name, res, detail, "Self-test")
        if re.match(r"(hook|dial|ring|level)\d$", cid) and res != "skip":   # (echo: not part of the bench's checks)
            # every check that needs a person stays listed, with its result, once done
            prev = before.get(cid, {})
            human.append({"id": cid, "name": name, "result": res, "detail": detail,
                          "before": prev.get("at", "") if prev.get("result") in ("PASS", "WARN") else ""})
    if any(c["id"] == "st_btlink" and c["result"] == "PASS" for c in state["checks"]):
        human.append({"id": "btaudio0", "name": "Line 0 Bluetooth audio", "result": "----", "detail": "",
                      "before": ""})
    with lock:
        state["human"] = human
    update_btaudio()


def note_bt_module(port: str) -> str:
    """The Bluetooth module on the board now, by its own address (the only ID it has), kept in the
    board's details so the record knows which module sat on which board."""
    try:
        out = " ".join(console(port, "bt401_state")["bt401_state"])
    except Exception:
        return ""
    m = re.search(r"own address: '([0-9A-Fa-f:]{17})'", out)
    if m:
        with lock:
            state["board"]["bt_addr"] = m.group(1).upper()
    return m.group(1).upper() if m else ""


def checks() -> None:
    b = state["board"]
    port = b["port"]
    stage("checks")
    step("Automatic checks")
    out = console(port, "board_info", "i2c_scan", "hwcfg", timeout=10)
    info = kv(out["board_info"])
    with lock:
        state["board"].update({k: info[k] for k in ("pcb", "pcb_hw", "lines", "ip", "host", "wifi") if k in info})
    found = [l for l in out["i2c_scan"] if l.startswith("found")]
    set_check("i2c", "I²C devices", "PASS" if any("0x10" in l for l in found) else "FAIL",
              ", ".join(l.replace("found ", "") for l in found), "Board")
    set_check("hwcfg", "Hardware settings", "INFO", " ".join(out["hwcfg"]), "Board")
    note_bt_module(port)
    if info.get("pcb_hw", "").startswith("v6"):
        v6 = console(port, "v6check j10", timeout=20)["v6check j10"]
        for i, l in enumerate(v6):
            m = re.match(r"(PASS|FAIL|INFO)\s+(.*)", l)
            if m:
                set_check(f"v6_{i}", m.group(2), m.group(1), "", "v6 parts")
    if "microSD yes" in " ".join(out["hwcfg"]):
        sd = " ".join(console(port, "sd_test", timeout=30)["sd_test"])
        ok = "verify OK" in sd or ("write" in sd and "OK" in sd and "fail" not in sd.lower())
        if "no card detected" in sd:
            # nothing in the slot (the card-detect switch says so): not a fault, just not tested
            set_check("sd", "microSD write/read", "skip",
                      "no card in the slot: put one in and run Board checks to test it", "Board")
        else:
            set_check("sd", "microSD write/read", "PASS" if ok else "FAIL", sd[-160:], "Board")
            with lock:   # for the reminder at the end of the run to take the card out
                state["sd_card"] = "yes" if ok or "capacity=" in sd or "FAT:" in sd else "maybe"
    read_selftest(port)


def confirm_hw() -> None:
    """Save the hardware the firmware detected (lines, microSD, Bluetooth) as confirmed."""
    port = state["board"]["port"]
    stage("confirm")
    step("Confirm the hardware as detected")
    cur = " ".join(console(port, "hwcfg")["hwcfg"])
    m = re.search(r"lines (\d), microSD (\w+), Bluetooth module (\w+)", cur)
    if not m:
        raise RuntimeError("couldn't read hwcfg: " + cur)
    bt = {"BT401": "bt401", "BM64": "bm64"}.get(m.group(3), "none")
    console(port, f"hwcfg lines {m.group(1)} sd {1 if m.group(2) == 'yes' else 0} bt {bt}")
    read_selftest(port)


def audio(ip: str) -> None:
    stage("audio")
    if not ip:
        set_check("audio", "Spoken prompts and clips", "skip", "board not on Wi-Fi", "Audio")
        return
    step("Generate and upload audio")
    port = state["board"]["port"]
    out: list[str] = []
    rc = run([sys.executable, str(HERE / "first_setup.py"), "--port", port, "--host", ip,
              "--only", "network", "audio", "verify"], cwd=HERE, keep=out)   # the clips (dialup.wav) are built in
    reach = subprocess.run(["curl", "-s", "-m", "5", "-o", "/dev/null", "-w", "%{http_code}",
                            f"http://{ip}/api/status"], capture_output=True, text=True).stdout
    if reach != "200":
        set_check("audio", "Spoken prompts and clips", "FAIL",
                  f"this computer can't reach {ip} over Wi-Fi (start the bench from Terminal: on macOS "
                  "the app that starts it needs Local Network permission)", "Audio")
        return
    retried = False
    if rc != 0:
        audio_diagnose(ip, out)
        step("Upload the audio once more")
        out2: list[str] = []
        rc = run([sys.executable, str(HERE / "first_setup.py"), "--port", port, "--host", ip,
                  "--only", "audio", "verify"], cwd=HERE, keep=out2)
        retried = True
        if rc != 0:
            audio_diagnose(ip, out2, again=True)
    rc2 = run([sys.executable, str(HERE / "gen_prompt.py"), "--sync", ip], cwd=HERE) if rc == 0 else 1
    fails = [l.split("FAIL:", 1)[1].strip() for l in out if "FAIL:" in l]
    set_check("audio", "Spoken prompts and clips",
              ("WARN" if retried else "PASS") if rc == 0 and rc2 == 0 else "FAIL",
              ("failed once (" + "; ".join(fails)[:160] + "), then worked on a second try" if retried and rc == 0
               else "first_setup.py audio/verify, gen_prompt.py --sync"), "Audio")


def audio_diagnose(ip: str, out: list[str], again: bool = False) -> None:
    """An upload failed: what does the board say about it? Its memory, storage, Wi-Fi, uptime (a
    restart mid-upload), and its own log lines from the upload."""
    g = "Audio diagnosis"
    sfx = "_2" if again else ""
    step("Audio upload: find out why" + (" (second try)" if again else ""))
    fails = [l.split("FAIL:", 1)[1].strip() for l in out if "FAIL:" in l]
    set_check("ad_what" + sfx, "What failed" + (" (second try)" if again else ""), "FAIL",
              "; ".join(fails)[:300] or "see the log", g)

    def get(path: str) -> tuple[str, str]:
        r = subprocess.run(["curl", "-s", "-m", "8", "-w", "\n%{http_code}", f"http://{ip}{path}"],
                           capture_output=True, text=True)
        body, _, code = r.stdout.rpartition("\n")
        return code, body

    code, body = get("/api/status")
    if code != "200":
        set_check("ad_status" + sfx, "Board answers over Wi-Fi", "FAIL",
                  f"/api/status: HTTP {code or 'no answer'}: the board dropped off Wi-Fi or restarted", g)
        return
    try:
        st = json.loads(body)
    except ValueError:
        st = {}
    up, rssi = st.get("uptime_s", 0), st.get("wifi_rssi", 0)
    heap, block, low = st.get("heap_free", 0), st.get("heap_largest_block", 0), st.get("heap_min_free", 0)
    used, cap = st.get("storage_used", 0), st.get("storage_cap", 0)
    set_check("ad_uptime" + sfx, "Board didn't restart", "FAIL" if up < 60 else "PASS",
              f"up {up:.0f} s" + (": it restarted during the upload (a crash: the boot log on USB shows why)"
                                  if up < 60 else ""), g)
    set_check("ad_wifi" + sfx, "Wi-Fi signal", "PASS" if rssi > -70 else "WARN", f"{rssi} dBm", g)
    set_check("ad_heap" + sfx, "Free memory", "PASS" if block > 16000 else "WARN",
              f"{heap // 1024} KB free, largest block {block // 1024} KB, lowest since boot {low // 1024} KB", g)
    set_check("ad_storage" + sfx, "Storage space", "PASS" if cap and cap - used > 1 << 20 else "WARN",
              f"{used // 1024} of {cap // 1024} KB used" + (" (microSD)" if st.get("storage_on_sd") else ""), g)
    code, body = get("/api/log")
    lines = [re.sub(r"\x1b\[[0-9;]*m", "", l) for l in body.splitlines()]
    lines = [l for l in lines[-150:]    # the latest lines: around the failed upload
             if re.search(r"upload|storage|spiffs|SPIFFS|httpd|media|write|heap|Guru|abort|NO_MEM", l)]
    for l in lines[-20:]:
        log("  board| " + l)
    set_check("ad_log" + sfx, "Board's log about it", "INFO",
              " | ".join(l[-140:] for l in lines[-4:]) or "nothing logged about the upload", g)


def bluetooth(keep_paired: bool = False, pair_only: bool = False) -> None:
    """The Mac pairs with the module (pair_only: just that, no phone needed), then, with line 0
    off-hook, sends a tone each way through it."""
    stage("bt")
    step("Bluetooth: pair this computer with the module" if pair_only
         else "Bluetooth audio test (this computer as the phone; line 0 off-hook)")
    if not BT_PY.exists():
        set_check("bt", "Bluetooth test", "FAIL", "set up bt_venv first (see bt_test.py)", "Bluetooth")
        return
    for attempt in (1, 2):
        out: list[str] = []
        cmd = [str(BT_PY), str(HERE / "bt_test.py"), "--port", state["board"]["port"]]
        if keep_paired:     # left paired for a listening test; Reset for shipping unpairs it
            cmd.append("--keep-paired")
        if pair_only:
            cmd.append("--pair-only")
        fport = fixture_port()
        if fport:   # the fixture plays the far-end phone: the audio takes the real call path
            cmd += ["--fixture-port", fport, "--fixture-line", str(int(load_config().get("fixture_line", 1)))]
        p = subprocess.Popen(cmd,
                             cwd=HERE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        assert p.stdout
        for line in p.stdout:
            log("  " + line.rstrip())
            out.append(line.strip())
        p.wait()
        if p.returncode >= 0:
            break
        # killed by a signal: the Mac's audio library crashed, which says nothing about the board
        log(f"  bt_test.py crashed (signal {-p.returncode}) on this computer, not the board"
            + (": once more" if attempt == 1 else ""))
        if attempt == 2:
            set_check("bt_pairing", "Bluetooth test", "FAIL",
                      f"bt_test.py crashed twice (signal {-p.returncode}) in this computer's audio library: "
                      "not a board fault. Run Bluetooth test again", "Bluetooth")
            return
        time.sleep(3)
    for l in out:
        m = re.match(r"(PASS|FAIL)\s+(pairing|Mac to board|board to Mac)\s+(.*)", l)
        if m:
            res, detail = m.group(1), m.group(3)
            if "on-hook" in detail:   # nothing tested: the line carried no audio
                res = "----"
            set_check("bt_" + m.group(2).replace(" ", "_"), "Bluetooth " + m.group(2), res, detail, "Bluetooth")
    if not any(l.startswith(("PASS", "FAIL")) for l in out):
        set_check("bt_pairing", "Bluetooth test", "FAIL", (out[-1] if out else "no output"), "Bluetooth")
    update_btaudio()


def update_btaudio() -> None:
    """The Bluetooth audio row of the real-phone tests, from the two audio checks."""
    with lock:
        cs = [c for c in state["checks"] if c["id"] in ("bt_Mac_to_board", "bt_board_to_Mac")]
        rs = [c["result"] for c in cs]
        res = "FAIL" if "FAIL" in rs else "PASS" if len(rs) == 2 and set(rs) == {"PASS"} else "----"
        for h in state["human"]:
            if h["id"] == "btaudio0" and cs:
                h.update(result=res, detail="; ".join(f"{c['name'][10:]}: {c['detail']}" for c in cs))


HUMAN_RESULT_RE = re.compile(r"selftest: (\w+) = (PASS|FAIL|WARN|----|skip)(?: -- (.*))?")


def human_result(cid: str, lines: list[str], note: str = "") -> str:
    """Take a phone check's result from its own reply ("selftest: level0 = PASS -- ...").
    The plain selftest command can't be used to read it back: it starts the self-test over and
    clears every answer."""
    res, detail = "", note
    for l in lines:
        m = HUMAN_RESULT_RE.search(l)
        if m and m.group(1) == cid:
            res, detail = m.group(2), (m.group(3) or "").strip()
    with lock:
        for h in state["human"]:
            if h["id"] == cid:
                if res:
                    h.update(result=res, detail=detail)
                elif note:
                    h["detail"] = note
                name = h["name"]
                break
        else:
            name = cid
    if res:
        set_check("st_" + cid, name, res, detail, "Self-test")
    return res


def selftest_cmd(port: str, cmd: str, timeout: float = 10) -> list[str]:
    """One phone-check command. The firmware only knows its checks once 'selftest' has run since it
    booted (a restart, from the bench or the web UI, clears them): if it says the check doesn't
    exist, start the self-test and try again. The bench keeps the answers already given."""
    out = console(port, cmd, timeout=timeout)[cmd]
    text = " ".join(out)
    # (a check it doesn't have comes back as a bare FAIL, with no reason after it)
    missing = ("no such check" in text or "ESP_ERR_NOT_FOUND" in text
               or bool(re.search(r"selftest: \w+ = FAIL(?! --)", text)))
    if missing:
        log("  the board's self-test isn't started (it restarted since): starting it, then again")
        console(port, "selftest", timeout=20)
        out = console(port, cmd, timeout=timeout)[cmd]
    return out


def human_running(cid: str) -> None:
    with lock:
        state["human_running"] = cid


def human(cid: str, how: str) -> None:
    port = state["board"]["port"]
    try:
        if cid.startswith("btaudio"):
            human_running(cid)
            step("Bluetooth audio: keep the line 0 handset up (about a minute)")
            bluetooth(keep_paired=True)
        elif how == "run":
            human_running(cid)
            step({"hook": f"Lift the line {cid[-1]} handset now (within 15 s)",
                  "level": f"Measuring line {cid[-1]}'s audio level: leave the handset down",
                  "echo": f"Measuring line {cid[-1]}'s echo: leave the handset up, lying on the table"}
                 .get(cid[:-1], f"Self-test step {cid}: do it now"))
            human_result(cid, selftest_cmd(port, f"selftest action {cid}", timeout=90))
        elif how == "ring":
            human_running(cid)
            step(f"Ringing line {cid[-1]}: did it ring? Answer Yes or No")
            out = " ".join(selftest_cmd(port, f"selftest stimulus {cid}", timeout=10))
            human_result(cid, [], "it rang for a few seconds: answer Yes or No" if ": done" in out
                         else f"didn't ring: {out[-120:]}")
        elif how in ("pass", "fail"):
            cmd = f"selftest answer {cid} {1 if how == 'pass' else 0}"
            human_result(cid, selftest_cmd(port, cmd))
    finally:
        human_running("")


def human_group(line: int, part: str) -> None:
    """The phone checks of one line in a row: "down" (handset down: audio level, then ring it)
    or "up" (lift the handset: hook detection; dial tone is a question)."""
    res = lambda cid: next((h["result"] for h in state["human"] if h["id"] == cid), "skip")
    if part == "down":
        if res(f"level{line}") != "skip":
            human(f"level{line}", "run")
        human(f"ring{line}", "ring")
    else:
        step(f"Lift the line {line} handset now (within 15 s)")
        human(f"hook{line}", "run")
        if res(f"hook{line}") == "PASS" and res(f"btaudio{line}") != "skip":
            human(f"btaudio{line}", "run")


LT_DUT_HZ, LT_FIX_HZ = 1000, 700


def tone_at(con: "PhoneConsole", hz: int, ms: int, line: int) -> float | None:
    out = " ".join(con.send(f"tonelevel {hz} {ms} {line}", timeout_s=ms / 1000 + 4))
    m = re.search(r"Hz (-?[\d.]+) dBFS", out)
    return float(m.group(1)) if m else None


def line_test(dut_line: int) -> bool:
    """The test fixture's line (through the line-test adapter) acts as the phone on one of the
    board's lines: off-hook, audio both ways and touch-tone digits. Returns False when it couldn't run."""
    stage("line")
    fport = fixture_port()
    fline = int(load_config().get("fixture_line", 1))
    g = f"Line {dut_line} test"
    if not fport:
        set_check(f"lt{dut_line}", "Line test", "skip", "no test fixture on USB (set its MAC in Bench settings)", g)
        return False
    port = state["board"]["port"]
    step(f"Line test: line {dut_line} against the fixture's line {fline}")
    with PhoneConsole(port) as dut, PhoneConsole(fport) as fix:
        for c in (dut, fix):
            if not c.is_alive(20):
                raise RuntimeError("a board's console doesn't answer")
        def status(con, line):
            for l in con.send("status"):
                m = re.match(rf"line {line}: state=(\S+) offhook=(\d)", l)
                if m:
                    return m.group(2) == "1"
            return None
        d_off, f_off = status(dut, dut_line), status(fix, fline)
        log(f"  off-hook: board line {dut_line} {d_off}, fixture line {fline} {f_off}")
        if not d_off:
            set_check(f"lt{dut_line}_hook", "Off-hook through the adapter", "FAIL" if f_off else "----",
                      "the board doesn't see the adapter's loop" if f_off else
                      f"not connected (neither line is off-hook): plug the line-test adapter between the test "
                      f"fixture's line {fline} and this board's line {dut_line}, then press Run again", g)
            return bool(f_off)
        set_check(f"lt{dut_line}_hook", "Off-hook through the adapter", "PASS",
                  f"board line {dut_line} and fixture line {fline} both off-hook", g)
        # Test mode on both: telephony stops playing tones (dial tone, howler) over the test.
        for c in (dut, fix):
            c.send("testmode 1")
        try:
            dut.send(f"silence {dut_line}"); fix.send(f"silence {fline}")
            time.sleep(0.5)
            # board -> fixture
            quiet = tone_at(fix, LT_DUT_HZ, 800, fline)
            dut.send(f"toneout {LT_DUT_HZ} 2500 {dut_line}")
            time.sleep(0.4)
            loud = tone_at(fix, LT_DUT_HZ, 1500, fline)
            ok = quiet is not None and loud is not None and loud - quiet >= 15
            set_check(f"lt{dut_line}_tx", "Board to phone audio", "PASS" if ok else "FAIL",
                      f"{LT_DUT_HZ} Hz at the fixture: {loud} dBFS, {quiet} without it", g)
            time.sleep(1.8)
            # fixture -> board
            quiet = tone_at(dut, LT_FIX_HZ, 800, dut_line)
            fix.send(f"toneout {LT_FIX_HZ} 2500 {fline}")
            time.sleep(0.4)
            loud = tone_at(dut, LT_FIX_HZ, 1500, dut_line)
            ok = quiet is not None and loud is not None and loud - quiet >= 15
            set_check(f"lt{dut_line}_rx", "Phone to board audio", "PASS" if ok else "FAIL",
                      f"{LT_FIX_HZ} Hz at the board: {loud} dBFS, {quiet} without it", g)
            time.sleep(1.8)
            # touch-tone digits from the fixture, heard by the board's detector
            want = "159#"
            def send_digits():
                time.sleep(1.0)
                fix.send(f"dtmf_gen {want} {fline}")
            t = threading.Thread(target=send_digits)
            t.start()
            heard = " ".join(dut.send(f"tonemon 5 {dut_line}", timeout_s=9))
            t.join()
            got = "".join(re.findall(r"DTMF '([0-9*#A-D])'", heard))
            ok = want in got
            set_check(f"lt{dut_line}_dtmf", "Touch-tone digits", "PASS" if ok else "FAIL",
                      f"sent {want}, heard {got or 'nothing'}", g)
        finally:
            for c in (dut, fix):
                c.send("testmode 0")
    return True


def reset_for_shipping() -> None:
    port = state["board"]["port"]
    stage("ship")
    guard(port, "reset it for shipping")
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
    with lock:
        state["shipped"] = {"ok": ok, "mac": state["board"].get("mac", ""), "at": time.time(),
                            "why": "" if ok else f"the board came up with Wi-Fi {info.get('wifi', '?')}, not in setup mode"}


def save_results() -> None:
    b = state["board"]
    if not b.get("mac"):
        return
    RESULTS.mkdir(parents=True, exist_ok=True)
    f = RESULTS / f"{b['mac'].replace(':', '')}-{datetime.datetime.now():%Y%m%d-%H%M%S}.json"
    with lock:
        f.write_text(json.dumps({"board": b, "checks": state["checks"], "stages": state["stages"], "job": state["job"]}, indent=1))
    log(f"results saved to {f.relative_to(REPO)}")


# ------------------------------------------------------------ board record ----
# What has been tested on each board, from every results file saved for it (the ESP32's MAC
# names the board: the module is soldered on). The newest file that has checks for an area
# decides it; areas a later run didn't touch keep their older result.
AREAS = [("flash", "Flash & boot"), ("wifi", "Wi-Fi"), ("checks", "Board checks"), ("audio", "Audio upload"),
         ("bt", "Bluetooth"), ("line", "Line test"), ("phone", "Phone checks"), ("ship", "Reset for shipping")]
REQUIRED = ["flash", "wifi", "checks", "audio", "line", "phone"]     # plus "bt" when a module was ever seen
HUMAN_RE = re.compile(r"st_(hook|dial|ring|level)\d$")   # echo cancellation isn't a bench check
NOTES = RESULTS / "board_notes.json"   # {MAC or module address: "your label"}
MARKS = RESULTS / "board_marks.json"   # {MAC: [areas marked not needed on that board]}


def area_of(cid: str) -> str | None:
    if cid in ("flash", "boot"):
        return "flash"
    if cid == "wifi":
        return "wifi"
    if cid == "audio":
        return "audio"
    if cid in ("bt_pairing", "bt_Mac_to_board", "bt_board_to_Mac", "bt_module", "st_btlink", "st_bteeprom"):
        return "bt"
    if cid.startswith("lt"):
        return "line"
    if HUMAN_RE.match(cid):
        return "phone"
    if cid == "ship":
        return "ship"
    if cid in ("i2c", "sd") or cid.startswith("v6_") or (cid.startswith("st_") and cid != "st_board"
                                                                  and not cid.startswith("st_echo")):
        # (st_board: "variant never confirmed" until the run's Confirm the hardware step does it)
        return "checks"
    return None


def area_result(checks: list[dict]) -> tuple[str, str]:
    rs = [c["result"] for c in checks if c["result"] not in ("skip", "INFO")]
    if not rs:
        return "", ""
    if "FAIL" in rs:
        return "FAIL", "; ".join(c["name"] for c in checks if c["result"] == "FAIL")
    if "----" in rs:
        return "partial", f"{sum(r in ('PASS', 'WARN') for r in rs)} of {len(rs)} done"
    return "PASS", ""


_rec_cache: tuple = (None, {})


def board_records() -> dict:
    """Cached until a results or notes file changes."""
    global _rec_cache
    key = tuple(sorted((f.name, f.stat().st_mtime) for f in RESULTS.glob("*.json"))) if RESULTS.exists() else ()
    if _rec_cache[0] != key:
        _rec_cache = (key, _board_records())
    return _rec_cache[1]


def board_record(mac: str) -> dict | None:
    return board_records().get(mac or "")


def _board_records() -> dict:
    recs: dict[str, dict] = {}
    files = sorted(RESULTS.glob("*-20??????-??????.json"), key=lambda f: f.stem[-15:])
    for f in files:
        try:
            d = json.loads(f.read_text())
        except Exception:
            continue
        b = d.get("board", {})
        mac = b.get("mac", "")
        if not re.match(r"([0-9A-F]{2}:){5}[0-9A-F]{2}$", mac):
            continue
        at = datetime.datetime.strptime(f.stem[-15:], "%Y%m%d-%H%M%S").strftime("%Y-%m-%d %H:%M")
        r = recs.setdefault(mac, {"mac": mac, "areas": {}, "bt_module": "", "first": at, "phone": {}})
        r.update(last=at, type=b.get("type") or r.get("type", ""), flash=b.get("flash") or r.get("flash", ""),
                 pcb_hw=b.get("pcb_hw") or r.get("pcb_hw", ""))
        if b.get("bt_addr"):
            r["bt_attached"] = b["bt_addr"]
        by: dict[str, list] = {}
        for c in d.get("checks", []):
            if c["id"] == "sd" and "no card detected" in c.get("detail", ""):
                continue   # nothing in the slot: older runs called that a FAIL
            if c["id"].startswith("bt_") and "on-hook" in c.get("detail", ""):
                continue   # line 0 was on-hook: nothing was tested (older runs called it a FAIL)
            a = area_of(c["id"])
            if a:
                by.setdefault(a, []).append(c)
        for c in by.get("phone", []):    # each phone check's last real answer ("to do" isn't one)
            if c["result"] in ("PASS", "WARN", "FAIL"):
                r["phone"][c["id"][3:]] = {"result": c["result"], "at": at, "name": c["name"]}
            elif c["result"] == "----":
                r["phone"].setdefault(c["id"][3:], {"result": "----", "at": "", "name": c["name"]})
        for a, cs in by.items():
            if a == "phone":
                continue
            res, why = area_result(cs)
            if a == "bt" and res == "PASS" and not any(c["id"] in ("bt_Mac_to_board", "bt_board_to_Mac") for c in cs):
                res, why = "partial", "paired; audio not tested yet (a real-phone test)"
            if res:
                r["areas"][a] = {"result": res, "at": at, "why": why}
            if a == "bt":
                m = re.match(r"([0-9a-f]{2}(?:-[0-9a-f]{2}){5})",
                             next((c["detail"] for c in cs if c["id"] == "bt_pairing"), ""))
                if m:
                    r["bt_module"] = r["bt_attached"] = m.group(1).upper().replace("-", ":")
                    r.setdefault("bt_pairs", {})[r["bt_module"]] = {"result": r["areas"].get("bt", {}).get("result", ""),
                                                                    "at": at}
    try:
        pre = json.loads(PRETESTED.read_text())
    except Exception:
        pre = {}
    try:
        notes = json.loads(NOTES.read_text())
    except Exception:
        notes = {}
    try:
        marks = json.loads(MARKS.read_text())
    except Exception:
        marks = {}
    for mac, r in recs.items():
        # A different module on the board than the one last tested with it: the pair (its joints
        # to this board) still needs a test, even when the module is known good elsewhere.
        att = r.get("bt_attached", "")
        if att and att != r["bt_module"]:
            r["areas"]["bt"] = {"result": "new", "at": "", "why": f"module {att} fitted since the last test"}
        ph = r["phone"]
        if ph:
            ok = [k for k, v in ph.items() if v["result"] in ("PASS", "WARN")]
            bad = [v["name"] for v in ph.values() if v["result"] == "FAIL"]
            r["areas"]["phone"] = {"result": "FAIL" if bad else "PASS" if len(ok) == len(ph) else "partial",
                                   "at": max((v["at"] for v in ph.values()), default=""),
                                   "why": "; ".join(bad) if bad else f"{len(ok)} of {len(ph)} done"}
        need = REQUIRED + (["bt"] if r["bt_module"] or "bt" in r["areas"] else [])
        r["not_needed"] = marks.get(mac, [])
        r["todo"] = [a for a in need if r["areas"].get(a, {}).get("result") != "PASS" and a not in r["not_needed"]]
        r["working"] = not r["todo"]
        r["pretested"] = mac in pre
        r["note"] = notes.get(mac, "")
        r["only_module"] = set(r["areas"]) <= {"flash", "wifi"} and r["pretested"]
    return recs


def module_records() -> list[dict]:
    """Every Bluetooth module seen, by its own address: the boards it was tested on and how it did.
    A module that passed on any board is good; on a new board, the pair still gets tested."""
    try:
        notes = json.loads(NOTES.read_text())
    except Exception:
        notes = {}
    mods: dict[str, dict] = {}
    for mac, r in board_records().items():
        for addr, p in r.get("bt_pairs", {}).items():
            m = mods.setdefault(addr, {"addr": addr, "boards": [], "note": notes.get(addr, "")})
            m["boards"].append({"mac": mac, "board_note": r["note"], **p})
        att = r.get("bt_attached", "")
        if att:
            mods.setdefault(att, {"addr": att, "boards": [], "note": notes.get(att, "")})
    for m in mods.values():
        m["boards"].sort(key=lambda x: x["at"], reverse=True)
        m["good"] = any(x["result"] == "PASS" for x in m["boards"])
        # where it was last tested (a module only reports in when its board is tested)
        m["on"] = [m["boards"][0]["mac"]] if m["boards"] else \
            [mac for mac, r in board_records().items() if r.get("bt_attached") == m["addr"]]
        m["last"] = m["boards"][0]["at"] if m["boards"] else ""
    return sorted(mods.values(), key=lambda m: m["last"], reverse=True)


# --------------------------------------------------------------- jobs ----
def wait_boot(timeout: float = 90) -> dict:
    """After flashing: wait for the new firmware's console without touching the chip. Its first
    boot after an erase formats the 7 MB audio storage (about 12 s on some flash chips), and
    anything that resets the chip meanwhile (esptool does) starts that over."""
    stage("boot")
    step("Wait for the new firmware to start")
    port = state["board"]["port"]
    t0 = time.time()
    with PhoneConsole(port) as con:
        if not con.is_alive(timeout):
            set_check("boot", "Firmware started", "FAIL", f"no console after {timeout:.0f} s", "Flash")
            raise RuntimeError(f"the new firmware's console didn't answer within {timeout:.0f} s")
        secs = time.time() - t0
        info = kv(con.send("board_info", timeout_s=5))
    set_check("boot", "Firmware started", "PASS" if secs < 60 else "WARN",
              f"console answered {secs:.0f} s after flashing"
              + (" (the first boot formats the audio storage)" if secs > 15 else ""), "Flash")
    key, why = fb.detect_board(info)
    with lock:
        state["board"].update({k: info[k] for k in ("pcb", "pcb_hw", "lines", "ip", "host", "wifi") if k in info})
        if key:
            state["board"].update(type=key, type_why=why)
    log(f"  {info}")
    return info


# ------------------------------------------------------- diagnosis ----
GPIO_RE = re.compile(r"GPIO(\d+): \d with pull-down, \d with pull-up -> (.*)")


def gpio_state(lines: list[str]) -> str:
    """'high', 'low' or 'floating' from gpiotest's answer."""
    t = " ".join(lines)
    m = GPIO_RE.search(t)
    w = m.group(2) if m else t
    return "high" if "HIGH" in w else "low" if "LOW" in w else "floating" if "floating" in w else "?"


def bt_diagnose(why: str) -> None:
    """The Bluetooth module didn't answer or its test failed: check power, the UART joints and
    bridges between J2's pins, to point at the joint to look at."""
    port = state["board"]["port"]
    step("Bluetooth: find out why (" + why + ")")
    g = "Bluetooth diagnosis"
    out = console(port, "bt_enable")
    was_on = "enabled" in " ".join(out["bt_enable"]) and "disabled" not in " ".join(out["bt_enable"])
    if was_on:
        console(port, "bt_enable 0")
    try:
        cmds = ["gpiotest 17", "gpiotest 16", "gpiotest 15", "pinshort 16 17", "pinshort 15 16", "pinshort 15 17",
                "bt401_probe"]
        out = console(port, *cmds, timeout=12)
    finally:
        if was_on:
            console(port, "bt_enable 1")
    tx, rx, mfb = (gpio_state(out[c]) for c in ("gpiotest 17", "gpiotest 16", "gpiotest 15"))
    talk = " ".join(out["bt401_probe"])
    heard = sum(int(n) for n in re.findall(r"\((\d+) byte", talk))
    if heard:
        set_check("btd_tx", "Module power and its UART", "PASS",
                  f"it answered ({heard} bytes): it has power, and both UART joints work", g)
    elif tx == "high":
        set_check("btd_tx", "Module power and its TX joint", "WARN",
                  "GPIO17 reads high, but the DevKit's own USB-UART chip holds it high too, so that doesn't prove "
                  "the module has power: measure 3.3 V between its VCC pad 13 and GND", g)
    elif tx == "low":
        set_check("btd_tx", "Module power and its TX joint", "FAIL",
                  "GPIO17 (the module's TX) is held low: a bridge to GND on that line, or the module is unpowered "
                  "and pulling it down", g)
    else:
        set_check("btd_tx", "Module power and its TX joint", "FAIL",
                  "nothing drives GPIO17: the module has no power (measure 3.3 V between its VCC pad 13 and GND, "
                  "and at J2) or its TX pad / that J2 pin isn't soldered", g)
    set_check("btd_rx", "Board TX line (GPIO16 to the module's RX)", "PASS" if rx == "floating" else "FAIL",
              "nothing else drives it (as expected)" if rx == "floating" else
              f"held {rx} from outside: a bridge from the module's RX pad or that J2 pin to a neighbour or a rail", g)
    set_check("btd_mfb", "GPIO15 (MFB)", "PASS" if mfb in ("floating", "low") else "WARN",
              f"reads {mfb}" + ("" if mfb in ("floating", "low") else ": something holds it high (a bridge to 3.3 V?)"), g)
    bridges = []
    for c in ("pinshort 16 17", "pinshort 15 16", "pinshort 15 17"):
        t = " ".join(out[c])
        if "=>" in t and "not joined" not in t:
            a, b = c.split()[1:]
            bridges.append(f"GPIO{a}-GPIO{b}")
    set_check("btd_bridge", "Bridges between J2's signal pins", "FAIL" if bridges else "PASS",
              ("joined: " + ", ".join(bridges) + ": look for a solder bridge on the module's pads or J2") if bridges
              else "GPIO15, 16 and 17 are separate", g)
    if not heard:
        set_check("btd_uart", "Module answers on the UART", "FAIL",
                  "no answer: check 3.3 V and GND at the module (pads 13 and GND, and J2), then its TX/RX pads and "
                  "J2's GPIO16/17 pins; power-cycle the board in case it's asleep", g)
    with lock:
        res = {c["id"]: c["result"] for c in state["checks"]}
    if heard and res.get("bt_board_to_Mac") == "FAIL":
        set_check("btd_audio_up", "Audio board to module", "FAIL",
                  "the module talks and pairs, but little of line 0's audio reaches it: check the joints from line 0's "
                  "mic out through J2 to the module's MIC input, and J2's GND (a bad ground does this too)", g)
    if heard and res.get("bt_Mac_to_board") == "FAIL":
        set_check("btd_audio_down", "Audio module to board", "FAIL",
                  "the module talks and pairs, but its audio doesn't reach line 0: check the module's DAC/speaker "
                  "output through J2 to line 0's earpiece side, and J2's GND", g)


USB_UART_VIDS = {0x10C4: "CP210x", 0x1A86: "CH34x", 0x0403: "FTDI"}


def usb_diagnose(err: str) -> None:
    """A flash or boot step failed: is the board powered, on USB, does the chip answer, its flash,
    and what does it print when it boots?"""
    step("Find out why: power, USB, chip, flash, boot")
    g = "Diagnosis"
    from serial.tools import list_ports
    ports = list_ports.comports()
    prot = protected_macs()
    ours = [p for p in ports if p.vid == 0x303A and (p.serial_number or "").upper() not in prot]
    if not ours:
        uart = [p for p in ports if p.vid in USB_UART_VIDS]
        set_check("dx_usb", "Board on USB", "FAIL",
                  ("a USB-serial chip is connected (" + USB_UART_VIDS[uart[0].vid] + "): that's the DevKit's UART "
                   "port, use the other USB-C port (labelled USB)") if uart else
                  "nothing from Espressif on USB: check the DevKit's red power LED (no light: no 5 V, try another "
                  "cable or port), and that the cable carries data, not only charge", g)
        return
    port = ours[0].device
    set_check("dx_usb", "Board on USB", "PASS",
              f"{port}, MAC {ours[0].serial_number}: it has power and its USB works", g)
    if (ours[0].serial_number or "").upper() in prot:
        return
    out = esptool(port, "flash_id")
    if "Chip is" not in out:
        set_check("dx_chip", "Chip answers (ROM bootloader)", "FAIL",
                  "USB is there but the chip doesn't answer esptool: hold BOOT, press and release RST, release BOOT, "
                  "and run again. Still nothing: check that EN and GPIO9 (BOOT) aren't bridged to GND or 3.3 V", g)
        return
    set_check("dx_chip", "Chip answers (ROM bootloader)", "PASS", re.search(r"Chip is (.*)", out).group(1), g)
    man = re.search(r"Manufacturer: (\w+)", out)
    dev = re.search(r"Device: (\w+)", out)
    size = re.search(r"Detected flash size: (\S+)", out)
    bad = not man or man.group(1).lower() in ("ff", "00")
    set_check("dx_flash", "Flash chip answers", "FAIL" if bad else "PASS",
              f"maker {man.group(1) if man else '?'}, device {dev.group(1) if dev else '?'}, "
              f"{size.group(1) if size else '?'}" + (": the module's flash doesn't answer (a bad module)" if bad else ""), g)
    if bad:
        return
    guard(port, "restart it to read its boot log")
    log_text = boot_log(port, 40)
    boots = log_text.count("rst:")
    crash = [l for l in log_text.splitlines()
             if re.search(r"Guru Meditation|abort\(\)|Brownout|brownout|assert failed|panic|Task watchdog", l)]
    ready = "console ready" in log_text
    if crash:
        set_check("dx_boot", "Boot log", "FAIL", f"{boots} boot(s) in 40 s; " + " | ".join(crash[:3]), g)
    elif boots > 1:
        set_check("dx_boot", "Boot log", "FAIL", f"{boots} boots in 40 s: it keeps restarting. Last reset: "
                  + re.findall(r"rst:(\S+ \([^)]*\))", log_text)[-1], g)
    elif not log_text.strip():
        set_check("dx_boot", "Boot log", "FAIL", "it printed nothing after a reset: unplug the USB for a few "
                  "seconds (a C6 can get stuck in its download mode) and run again", g)
    else:
        set_check("dx_boot", "Boot log", "PASS" if ready else "WARN",
                  "boots once and its console starts" if ready else
                  "boots, but the console didn't start within 40 s: last line " + log_text.strip().splitlines()[-1][-120:], g)


def boot_log(port: str, secs: float) -> str:
    """Reset the chip into its firmware and record what it prints."""
    import serial
    s = serial.Serial()
    s.port, s.baudrate, s.timeout, s.dtr, s.rts = port, 115200, 0.2, False, False
    s.open()
    s.rts = True
    time.sleep(0.1)
    s.rts = False
    buf, end = b"", time.time() + secs
    while time.time() < end:
        try:
            buf += s.read(4096)
        except Exception:     # the USB port re-enumerates after the reset
            s.close()
            time.sleep(1)
            try:
                s = serial.Serial(port, 115200, timeout=0.2)
            except Exception:
                pass
    s.close()
    text = re.sub(r"\x1b\[[0-9;]*m", "", buf.decode(errors="replace"))
    for l in text.splitlines()[-40:]:
        log("  | " + l)
    return text


def job_flash(board_choice: str, detected: bool = False) -> None:
    """Erase and flash the current tree, then wait for the new firmware to come up."""
    b = state["board"] if detected else detect()
    key = board_choice if board_choice != "auto" else b.get("type")
    if not key:
        raise RuntimeError(f"can't tell the board type ({b.get('type_why')}): pick it in the menu")
    flash(key)
    wait_boot()


FLASH_TEST_BLOCK = 256 * 1024


def flash_test() -> None:
    """Write random data at the start, middle and end of the flash, then read it all back. Catches a
    dead or flaky chip, and one smaller than it claims (the end would wrap onto the start)."""
    stage("flashtest")
    b = state["board"]
    port = b["port"]
    size = {"16MB": 16, "8MB": 8, "4MB": 4}.get(b.get("flash", ""), 0) << 20
    if not size:
        set_check("flash_size", "Flash size", "FAIL", f"esptool reports {b.get('flash', '?')}", "Module")
        raise RuntimeError("unknown flash size")
    set_check("flash_size", "Flash size", "PASS" if size >= 8 << 20 else "FAIL",
              f"{b['flash']}, maker ID {b.get('flash_vendor', '?')}", "Module")
    tmp = Path(tempfile.mkdtemp(prefix="bench_flash_"))
    try:
        offsets = [0, size // 2, size - FLASH_TEST_BLOCK]
        args = []
        for i, off in enumerate(offsets):
            f = tmp / f"w{i}.bin"
            f.write_bytes(os.urandom(FLASH_TEST_BLOCK))
            args += [hex(off), str(f)]
        guard(port, "test its flash")
        step("Write test data at the start, middle and end of the flash")
        if run([sys.executable, "-m", "esptool", "--chip", "esp32c6", "-p", port, "write_flash", "-u", *args]) != 0:
            set_check("flash_rw", "Flash write/read", "FAIL", "esptool write failed", "Module")
            raise RuntimeError("flash write failed")
        step("Read it back")
        bad = []
        for i, off in enumerate(offsets):
            r = tmp / f"r{i}.bin"
            if run([sys.executable, "-m", "esptool", "--chip", "esp32c6", "-p", port, "read_flash",
                    hex(off), hex(FLASH_TEST_BLOCK), str(r)]) != 0 or \
                    r.read_bytes() != (tmp / f"w{i}.bin").read_bytes():
                bad.append(hex(off))
        set_check("flash_rw", "Flash write/read", "FAIL" if bad else "PASS",
                  f"different at {', '.join(bad)}" if bad else
                  f"3 × {FLASH_TEST_BLOCK // 1024} KB random data at 0, {size // 2 >> 20} MB and the last block", "Module")
        if bad:
            raise RuntimeError("the flash didn't read back what was written")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def job_module(board_choice: str) -> None:
    """A bare ESP32-C6 module before it's soldered on: chip and flash, a flash write/read test,
    our firmware flashed and its console answering, and Wi-Fi."""
    detect(read_firmware=False)
    flash_test()
    flash(board_choice if board_choice != "auto" else "smd6", full=True)
    wait_boot()
    join_wifi()
    with lock:
        bad = [c["name"] for c in state["checks"] if c["result"] == "FAIL"]
    if not bad:
        # Leave it ready for its board: the firmware and formatted storage stay, the bench Wi-Fi goes,
        # and the ledger lets Do everything skip the full erase and (same build) the flash.
        port, mac = state["board"]["port"], state["board"]["mac"]
        guard(port, "erase its settings")
        step("Erase its settings (the bench Wi-Fi), keep the firmware")
        erase_settings(port)
        led = pretested()
        led[mac] = {"at": datetime.datetime.now().strftime("%Y-%m-%d %H:%M"), "board": board_choice,
                    "flash": state["board"].get("flash"), "flash_vendor": state["board"].get("flash_vendor")}
        PRETESTED.parent.mkdir(parents=True, exist_ok=True)
        PRETESTED.write_text(json.dumps(led, indent=1))
        set_check("pretested", "Recorded as pre-tested", "PASS",
                  "settings erased, firmware kept: Do everything on its board skips the full erase", "Module")
    with lock:
        state["verdict"] = ("FAIL: " + "; ".join(bad)) if bad else "PASS: module OK, ready to solder on"


def job_full(board_choice: str, detected: bool = False) -> None:
    job_flash(board_choice, detected)
    ip = join_wifi()
    checks()
    confirm_hw()
    audio(ip)
    console(state["board"]["port"], "selftest save")


def job_all(board_choice: str, bt_fitted: bool = False, retest: bool = False) -> None:
    """Flash, check, upload audio, the Bluetooth test when a module answers and the line test.
    The board is left on the bench Wi-Fi and paired with this Mac for the phone checks and a
    listening test; Reset for shipping (at the bottom of the Test run tab) comes after those."""
    b = detect()
    rec = board_record(b.get("mac", ""))
    if rec and rec["working"] and not retest:
        with lock:
            _close_stage()
            for st in state["stages"]:
                if st["status"] == "pending":
                    st.update(status="skip", detail="already tested")
            state["verdict"] = (f"ALREADY TESTED: this board passed everything (last tested {rec['last']}), "
                                "so nothing was run. See the Boards tab; tick Test again to run it all anyway.")
        return
    if rec and not retest:
        log(f"  tested before: {', '.join(a for a, v in rec['areas'].items() if v['result'] == 'PASS')} passed; "
            f"to test: {', '.join(rec['todo'])}")
    base = (rec or {}).get("areas", {})
    if not retest and all(base.get(a, {}).get("result") == "PASS" for a in ("flash", "checks", "audio")):
        # Flashed, checked and loaded before: the firmware and audio are still on it (a reset for
        # shipping erases only the settings). No erase or flash; join Wi-Fi and re-run the quick
        # board checks (they read the self-test for the phone checks), then whatever is left.
        log("  flashed, checked and audio loaded before: not erased or flashed again")
        for k in ("build", "erase", "flash", "boot"):
            skip_stage(k, f"passed {base['flash']['at']}: not erased or flashed again (tick Test again for that)")
        join_wifi()
        checks()
        confirm_hw()
        skip_stage("audio", f"uploaded {base['audio']['at']}: still on the board")
    else:
        job_full(board_choice, detected=True)
    line_stage(None if retest else rec)
    bt_stage(bt_fitted, None if retest else rec)
    restart_normal()
    all_verdict()


def restart_normal() -> None:
    """Leave the board as a user gets it: restarted (the confirmed hardware applies, no test mode
    left over), on the bench Wi-Fi, so its web UI works for poking at it. Its settings stay: only
    the Reset for shipping button at the bottom erases them."""
    port = state["board"]["port"]
    stage("normal")
    step("Restart the board normally")
    try:
        console(port, "reboot", timeout=3)
    except Exception:
        pass               # the port drops as it restarts
    time.sleep(5)
    end, info = time.time() + 60, {}
    while time.time() < end:
        try:
            info = kv(console(port, "board_info", boot_wait=10)["board_info"])
            if info.get("wifi") == "connected" and info.get("ip"):
                break
        except Exception:
            pass
        time.sleep(3)
    with lock:
        state["board"].update({k: info[k] for k in ("ip", "host", "wifi") if k in info})
    try:
        read_selftest(port)   # the restart cleared the firmware's self-test: the phone checks need it
    except Exception as e:
        log(f"  (couldn't start the self-test: {e})")
    ok = info.get("wifi") == "connected"
    set_check("normal", "Restarted normally", "PASS" if ok else "FAIL",
              f"running normally on Wi-Fi: http://{info.get('host') or info.get('ip')}" if ok
              else f"after the restart, Wi-Fi: {info.get('wifi', 'no answer')}", "Board")


def bt_stage(bt_fitted: bool, rec: dict | None = None) -> None:
    """The Bluetooth test when the self-test found the module (or BT401 fitted is ticked). With
    the board's record (rec), a test that passed before with this same module isn't run again."""
    prev = (rec or {}).get("areas", {}).get("bt", {})
    if prev.get("result") == "PASS" and rec.get("bt_module"):
        try:
            out = " ".join(console(state["board"]["port"], "bt401_state")["bt401_state"])
        except Exception:
            out = ""
        m = re.search(r"own address: '([0-9A-Fa-f:]{17})'", out)
        if m and m.group(1).upper() == rec["bt_module"]:
            skip_stage("bt", f"passed {prev['at']} with this module ({rec['bt_module']}): not run again")
            return
    with lock:
        bt = next((c for c in state["checks"] if c["id"] == "st_btlink"), None)
        hw = " ".join(c["detail"] for c in state["checks"] if c["id"] == "hwcfg")
    if bt and bt["result"] == "PASS":
        if "BT401" in hw:
            # The audio needs line 0 off-hook: with the line-test adapter in, the fixture is the far
            # end and it runs now; otherwise pairing only, and the audio is a real-phone test.
            bluetooth(keep_paired=True, pair_only=not fixture_port())
            with lock:
                failed = any(c["id"] == "bt_pairing" and c["result"] == "FAIL" and "crashed" not in c["detail"]
                             for c in state["checks"])
            if failed:
                bt_diagnose("its test failed")
        else:
            skip_stage("bt", "only the BT401 has a bench test")
    elif bt_fitted:
        stage("bt")
        set_check("bt_module", "Bluetooth module answers", "FAIL",
                  "the BT401 fitted box is ticked, but the firmware found no module", "Bluetooth")
        bt_diagnose("a module is fitted but didn't answer")
    else:
        skip_stage("bt", "no module fitted (tick BT401 fitted to test one)")


def line_stage(rec: dict | None = None) -> None:
    prev = (rec or {}).get("areas", {}).get("line", {})
    if prev.get("result") == "PASS":
        skip_stage("line", f"passed {prev['at']}: not run again")
        return
    if fixture_port():
        line_test(0)
    else:
        skip_stage("line", "no test fixture on USB")


def all_verdict() -> None:
    with lock:
        bad = [c["name"] for c in state["checks"] if c["result"] == "FAIL"]
        ip = state["board"].get("ip", "")
        paired = any(c["id"] == "bt_pairing" and c["result"] == "PASS" for c in state["checks"])
        left = f"running normally on Wi-Fi ({ip})" + (" and paired with this Mac" if paired else "")
        audio_done = any(c["id"] == "bt_Mac_to_board" and c["result"] == "PASS" for c in state["checks"])
        unplugged = any(c["id"] == "lt0_hook" and c["result"] == "----" for c in state["checks"])
        state["verdict"] = ("FAIL: " + "; ".join(bad) + f". Board {left}: fix it and run again." if bad else
                            ("The line test didn't run: the adapter isn't connected. Plug it in between the "
                             "fixture's line and this board's line 0, then press Run again on the Line test step. "
                             if unplugged else "")
                            + f"PASS: automatic tests done. Board {left}. Next: swap the line-test adapter for a "
                            "real phone and do the real-phone tests below"
                            + (" (with Bluetooth audio)" if paired and not audio_done else "")
                            + ", then Reset for shipping.")


RERUNNABLE = {"bt", "line"}


def rerun(key: str, bt_fitted: bool) -> None:
    """Run one step of the last Do everything again (after re-seating the Bluetooth module, say):
    its old checks are dropped, and the run's verdict is worked out again."""
    if key not in RERUNNABLE:
        raise RuntimeError(f"can't re-run the {key} step on its own")
    with lock:
        st = next((x for x in state["stages"] if x["key"] == key), None)
        if not st or state.get("run_job") != "all":
            raise RuntimeError("no Do everything run to re-run a step of")
        mac = state["board"].get("mac", "")
        state["checks"] = [c for c in state["checks"] if c.get("stage") != key]
        st.update(status="pending", detail="", started=None, ended=None)
    if key == "line":
        line_stage()
        # with the adapter in now, the Bluetooth audio can run too (the fixture as the far end)
        with lock:
            hook = any(c["id"] == "lt0_hook" and c["result"] == "PASS" for c in state["checks"])
            paired = any(c["id"] == "bt_pairing" and c["result"] == "PASS" for c in state["checks"])
            heard = any(c["id"] == "bt_Mac_to_board" and c["result"] == "PASS" for c in state["checks"])
        if hook and paired and not heard:
            bluetooth(keep_paired=True)
        finish_stages()
        all_verdict()
        return
    if key == "bt":
        # Detecting restarts the board, so its Bluetooth driver starts over with the re-seated module.
        b = detect()
        if mac and b.get("mac") != mac:
            raise RuntimeError(f"a different board is on USB ({b.get('mac')}, the run was {mac}): use Do everything")
        step("Does the Bluetooth module answer now?")
        out = " ".join(console(b["port"], "bt401_state", boot_wait=30)["bt401_state"])
        for _ in range(10):        # the driver needs a few seconds after boot to hear the module
            if re.search(r"own name: '[^']+'", out):
                break
            time.sleep(2)
            out = " ".join(console(b["port"], "bt401_state")["bt401_state"])
        answers = bool(re.search(r"own name: '[^']+'", out))
        with lock:
            for c in state["checks"]:
                if c["id"] == "st_btlink":   # the self-test's link check, now that it's re-seated
                    c.update(result="PASS" if answers else "FAIL",
                             detail=("answered when the Bluetooth step was run again" if answers
                                     else "still no answer when the Bluetooth step was run again"))
            if answers and not any(c["id"] == "st_btlink" for c in state["checks"]):
                state["checks"].append({"id": "st_btlink", "name": "Bluetooth module link", "result": "PASS",
                                        "detail": "answered when the Bluetooth step was run again",
                                        "group": "Bluetooth", "stage": "checks"})
        bt_stage(bt_fitted)
    else:
        line_stage()
    finish_stages()
    all_verdict()


STEP_AREAS = {"wifi", "checks", "audio", "bt", "line", "phone"}


def board_step(mac: str, area: str) -> None:
    """Run one part's test again on the board on USB, from the Boards table. The board must be
    the one in that row; results from another board on the page are cleared first."""
    if area not in STEP_AREAS:
        raise RuntimeError(f"{area} can't be run on its own: use Do everything")
    with lock:
        old = state["board"].get("mac", "")
    b = detect()
    if b.get("mac") != mac:
        raise RuntimeError(f"the board on USB is {b.get('mac')}, not {mac}: plug that one in")
    if old != mac:
        with lock:
            state.update(checks=[], human=[], verdict="", stages=[], run_job="")
    if area == "wifi":
        join_wifi()
    elif area == "checks":
        checks()
    elif area == "audio":
        audio(join_wifi())
    elif area == "bt":
        note_bt_module(b["port"])
        bluetooth(keep_paired=True)
        with lock:
            failed = any(c["id"].startswith("bt_") and c["result"] == "FAIL" and "crashed" not in c["detail"]
                         and "on-hook" not in c["detail"] for c in state["checks"])
        if failed:
            bt_diagnose("its test failed")
    elif area == "line":
        if not fixture_port():
            raise RuntimeError("the test fixture isn't on USB")
        line_test(0)
    elif area == "phone":
        read_selftest(b["port"])    # the Phone checks card on the Test run tab takes it from here


def job_query() -> None:
    """Read the board's MAC and show its saved record: nothing is written to it."""
    old = state["board"].get("mac")
    b = detect()
    if b["mac"] != old:
        with lock:   # another board: the last board's results don't apply to it
            state.update(checks=[], human=[], verdict="", stages=[])
    rec = board_record(b["mac"])
    if not rec:
        log(f"  {b['mac']}: no results saved for this board yet")
    elif rec.get("working"):
        log(f"  {b['mac']}: already tested and working (last tested {rec.get('last', '?')})")
    else:
        log(f"  {b['mac']}: still to test: {', '.join(rec.get('todo', []))}")


JOBS = {
    "query": lambda a: job_query(),
    "all": lambda a: job_all(a.get("board", "auto"), bool(a.get("bt_fitted")), bool(a.get("retest"))),
    "detect": lambda a: detect(),
    "full": lambda a: job_full(a.get("board", "auto")),
    "flash": lambda a: job_flash(a.get("board", "auto")),
    "flashwifi": lambda a: (job_flash(a.get("board", "auto")), join_wifi()),
    "module": lambda a: job_module(a.get("board", "auto")),
    "checks": lambda a: (detect(), checks()),
    "wifi": lambda a: join_wifi(),
    "audio": lambda a: audio(join_wifi()),
    "bluetooth": lambda a: bluetooth(),
    "btdiag": lambda a: bt_diagnose("asked for"),
    "usbdiag": lambda a: usb_diagnose(""),
    "linetest": lambda a: line_test(int(a.get("line", 0))),
    "human": lambda a: human(a["id"], a["how"]),
    "humangroup": lambda a: human_group(int(a.get("line", 0)), a.get("part", "up")),
    "save": lambda a: console(state["board"]["port"], "selftest save"),
    "confirm": lambda a: confirm_hw(),
    "ship": lambda a: reset_for_shipping(),
    "rerun": lambda a: rerun(a.get("stage", ""), bool(a.get("bt_fitted"))),
    "boardstep": lambda a: board_step(a.get("mac", ""), a.get("area", "")),
}
LABELS = {"query": "Query board", "all": "Do everything", "detect": "Detect", "full": "Flash and run all checks", "flash": "Flash",
          "flashwifi": "Flash and join Wi-Fi", "module": "Module pre-test", "checks": "Run checks", "wifi": "Join Wi-Fi",
          "audio": "Upload audio", "bluetooth": "Bluetooth test", "btdiag": "Bluetooth diagnosis",
          "usbdiag": "Board diagnosis", "linetest": "Line test", "human": "Phone check", "humangroup": "Phone checks",
          "save": "Save results on the board", "confirm": "Confirm hardware", "ship": "Reset for shipping",
          "rerun": "Run a step again", "boardstep": "Test one part"}


def start_job(name: str, args: dict) -> str | None:
    with lock:
        if state["busy"]:
            return "busy"
        state.update(busy=True, job=LABELS[name], step="", summary="", shipped=None, reminder="")
        if name in PLANS:
            state["sd_card"] = ""
        if name in PLANS:
            # a new board: start from a clean page
            state.update(checks=[], human=[], verdict="", board={}, log=[], stage="",
                         run_id=state["run_id"] + 1, run_job=name, run_started=time.time(),
                         stages=[{"key": k, "name": STAGES[k], "status": "pending", "detail": "",
                                  "started": None, "ended": None} for k in PLANS[name]])

    def body():
        err = None
        try:
            if name not in ("query", "detect", "checks", "all", "usbdiag", *PLANS) and not state["board"].get("port"):
                detect()
            JOBS[name](args)
            with lock:
                bad = [c for c in state["checks"] if c["result"] == "FAIL"]
                state["summary"] = f"{LABELS[name]}: " + (f"{len(bad)} failed" if bad else "done")
        except Exception as e:
            err = str(e)
            log(f"ERROR: {e}")
            with lock:
                state["summary"] = f"{LABELS[name]}: stopped: {e}"
                if name in ("all", "module"):
                    state["verdict"] = f"STOPPED: {e}"
                if name == "ship" or (name == "all" and state["stage"] == "ship"):
                    state["shipped"] = {"ok": False, "mac": state["board"].get("mac", ""), "at": time.time(), "why": err}
        finally:
            if name in PLANS and err and state["stage"] in ("detect", "flashtest", "erase", "flash", "boot"):
                try:
                    usb_diagnose(err)
                except Exception as e:
                    log(f"(diagnosis stopped: {e})")
            if name in PLANS or name == "rerun":
                finish_stages(err)
            if (name in PLANS and name != "all") or name == "ship":   # Do everything leaves the board in use
                with lock:
                    state["reminder"] = {"yes": "Take the microSD card out of the board",
                                         "maybe": "Take the microSD card out of the board, if you put one in "
                                                  "(the card test failed)"}.get(state["sd_card"], "")
            if name in ("checks", "bluetooth", "ship", "audio", "linetest", "rerun", "human", "humangroup", "boardstep", *PLANS):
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
            run = re.search(r"run=(\d+)", self.path)
            with lock:
                # a new run cleared the log: send it all again
                reset = since > len(state["log"]) or (run is not None and int(run.group(1)) != state["run_id"])
                s = dict(state, log=state["log"][0 if reset else since:], log_len=len(state["log"]),
                         log_reset=reset, now=time.time())
            cfg = load_config()
            s["config"] = {"wifi_ssid": cfg.get("wifi_ssid", ""), "has_pass": bool(cfg.get("wifi_pass")),
                           "fixture_mac": cfg.get("fixture_mac", ""), "fixture_line": cfg.get("fixture_line", 1),
                           "protected": sorted(protected_macs())}
            try:
                s["fixture_port"] = fixture_port() or ""
            except Exception:
                s["fixture_port"] = ""
            s["record"] = board_record(state["board"].get("mac", ""))
            self.reply(200, json.dumps(s).encode())
        elif self.path == "/api/boards":
            self.reply(200, json.dumps({"areas": AREAS, "steps": sorted(STEP_AREAS), "modules": module_records(),
                                        "boards": sorted(board_records().values(),
                                                         key=lambda r: r["last"], reverse=True)}).encode())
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
            cfg["fixture_mac"] = body.get("fixture_mac", "").strip().upper()
            cfg["fixture_line"] = int(body.get("fixture_line", 1) or 1)
            if body.get("wifi_pass"):
                cfg["wifi_pass"] = body["wifi_pass"]
            CONFIG.write_text(json.dumps(cfg))
            CONFIG.chmod(0o600)
            self.reply(200, b"{}")
        elif self.path == "/api/not_needed":
            try:
                marks = json.loads(MARKS.read_text())
            except Exception:
                marks = {}
            mac, area = body.get("mac", ""), body.get("area", "")
            cur = set(marks.get(mac, []))
            (cur.add if body.get("on") else cur.discard)(area)
            marks[mac] = sorted(cur)
            RESULTS.mkdir(parents=True, exist_ok=True)
            MARKS.write_text(json.dumps(marks, indent=1))
            self.reply(200, b"{}")
        elif self.path == "/api/board_note":
            try:
                notes = json.loads(NOTES.read_text())
            except Exception:
                notes = {}
            mac, note = body.get("mac", ""), body.get("note", "").strip()[:80]
            if note:
                notes[mac] = note
            else:
                notes.pop(mac, None)
            RESULTS.mkdir(parents=True, exist_ok=True)
            NOTES.write_text(json.dumps(notes, indent=1))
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
