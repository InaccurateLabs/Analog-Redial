#!/usr/bin/env python3
"""Bluetooth bench test for a board with a BT401: this Mac plays the phone.

Pairs the Mac with the board's BT401, then checks audio both ways:

  1. Mac -> board: the Mac plays 1 kHz through the BT401; the board measures
     it on line 0 (the BT401's output feeds line 0's earpiece side, and part of
     it comes back on the SLIC's mic side).
  2. Board -> Mac: the board plays 700 Hz on line 0; the BT401's microphone
     input (line 0's mic side) carries it to the Mac, which records it.

Before running:
  - The board on USB, its firmware new enough to have `tonelevel`,
    `toneout` and `bt401_dac` (bring-up console), Bluetooth set to BT401
    and on (Settings -> Hardware -> Board hardware, and Settings -> Bluetooth).
  - A phone on line 0 with the handset lifted (or a ~600 ohm load across tip
    and ring), so the line carries audio. Better: the bench's test fixture on
    line 0 through a phone test board (--fixture-port): it plays the far-end
    phone, so both tones take the real call path instead of the leakage across
    the line chip, which depends on what's plugged in.
  - Bluetooth on on this Mac. `brew install blueutil` once.
  - Python packages, once:  python3 -m venv bt_venv &&
    bt_venv/bin/pip install sounddevice numpy pyserial
    then run with  bt_venv/bin/python bt_test.py

The Mac unpairs the board at the end (--keep-paired keeps it).
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys

import threading
import time

from phone_serial import PhoneConsole, add_common_args, pick_port

try:
    import numpy as np
    import sounddevice as sd
except ImportError:
    sys.exit("needs numpy and sounddevice: see the instructions at the top of this file")

MAC_TO_BOARD_HZ = 1000
BOARD_TO_MAC_HZ = 700
PASS_MARGIN_DB = 15.0   # the tone must stand this far above the level with no tone


def blueutil(*args: str, timeout: float = 30) -> str:
    r = subprocess.run(["blueutil", *args], capture_output=True, text=True, timeout=timeout)
    return (r.stdout + r.stderr).strip()


def board_bt_name(con: PhoneConsole, wait_s: float = 25) -> tuple[str, bool]:
    """The module's name once the firmware has heard it (a just-restarted board takes a few seconds)."""
    name, conn, _ = board_bt_id(con, wait_s)
    return name, conn


def board_bt_id(con: PhoneConsole, wait_s: float = 25) -> tuple[str, bool, str]:
    """The module's name, whether it's connected, and its address as blueutil writes it
    (aa-bb-...; "" until the firmware has heard it)."""
    end = time.time() + wait_s
    while True:
        text = "\n".join(con.send("bt401_state"))
        m = re.search(r"own name: '([^']*)'", text)
        a = re.search(r"own address: '([0-9A-Fa-f:]{17})'", text)
        if "task: running" in text and m and m.group(1) and (a or time.time() > end - wait_s / 2):
            return m.group(1), "connected=1" in text, a.group(1).lower().replace(":", "-") if a else ""
        if time.time() > end:
            if "task: running" not in text:
                sys.exit("FAIL: the BT401 driver isn't running (Bluetooth off, or the board isn't set to BT401)\n" + text)
            return "", False, ""
        time.sleep(2)


def find_device(name: str, seconds: int = 12) -> str | None:
    """The address of a device called `name`: paired list first, then an inquiry."""
    for line in blueutil("--paired").splitlines() + blueutil("--inquiry", str(seconds), timeout=seconds + 20).splitlines():
        if f'name: "{name}"' in line:
            m = re.search(r"address: ([0-9a-f-]{17})", line)
            if m:
                return m.group(1)
    return None


def find_audio_device(name: str, kind: str) -> int | None:
    # PortAudio reads the device list once; refresh it, since the Bluetooth device appears after we start.
    sd._terminate()
    sd._initialize()
    for i, d in enumerate(sd.query_devices()):
        if name.lower() in d["name"].lower() and d[f"max_{kind}_channels"] > 0:
            return i
    return None


# Blocking streams only: sd.play()/sd.rec() give PortAudio a Python "finished" callback, and when
# opening the Bluetooth mic makes macOS reconfigure the headset device, CoreAudio can call it after
# Python freed it (a segfault in Pa_CloseStream). A blocking stream registers no Python callback.
def play_blocking(tone: np.ndarray, fs: int, dev: int) -> None:
    with sd.OutputStream(samplerate=fs, device=dev, channels=1, dtype="float32") as s:
        s.write(tone.reshape(-1, 1))


def record_blocking(fs: int, dev: int, secs: float, at_s: float, action) -> np.ndarray:
    """Record secs of audio; run action() in a thread once at_s seconds have been read."""
    total, got, chunks, t = int(fs * secs), 0, [], None
    with sd.InputStream(samplerate=fs, device=dev, channels=1, dtype="float32") as s:
        while got < total:
            data, _ = s.read(min(1024, total - got))
            chunks.append(data[:, 0].copy())
            got += len(data)
            if t is None and got >= fs * at_s:
                t = threading.Thread(target=action)
                t.start()
    if t:
        t.join()
    return np.concatenate(chunks)


def tone_db(x: np.ndarray, fs: float, hz: float) -> float:
    """RMS level of one frequency in dBFS (a Hann-windowed DFT bin)."""
    x = x.astype(np.float64)
    w = np.hanning(len(x))
    spec = np.fft.rfft(x * w)
    k = int(round(hz * len(x) / fs))
    amp = np.max(np.abs(spec[max(k - 2, 0):k + 3])) * 2 / np.sum(w)
    return 20 * np.log10(amp / np.sqrt(2) + 1e-9)


def board_level(con: PhoneConsole, hz: int, ms: int) -> float | None:
    out = " ".join(con.send(f"tonelevel {hz} {ms} 0", timeout_s=ms / 1000 + 4))
    m = re.search(r"Hz (-?[\d.]+) dBFS", out)
    return float(m.group(1)) if m else None


def offhook(con: PhoneConsole, line: int) -> bool:
    for l in con.send("status"):
        m = re.match(rf"line {line}: state=\S+ offhook=(\d)", l)
        if m:
            return m.group(1) == "1"
    return False


def line_level(con: PhoneConsole, hz: int, ms: int, line: int) -> float | None:
    out = " ".join(con.send(f"tonelevel {hz} {ms} {line}", timeout_s=ms / 1000 + 4))
    m = re.search(r"Hz (-?[\d.]+) dBFS", out)
    return float(m.group(1)) if m else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_common_args(ap)
    ap.add_argument("--keep-paired", action="store_true", help="leave the board paired with this Mac")
    ap.add_argument("--pair-only", action="store_true", help="pair and connect only: no audio (needs no phone)")
    ap.add_argument("--fixture-port", help="the bench's test fixture, wired to line 0 through the line-test "
                    "adapter: it plays the far-end phone, so the audio takes the real call path")
    ap.add_argument("--fixture-line", type=int, default=1, help="the fixture's line on the adapter (default 1)")
    args = ap.parse_args()
    if not shutil.which("blueutil"):
        sys.exit("needs blueutil: brew install blueutil")
    if blueutil("--power").strip() != "1":
        sys.exit("turn Bluetooth on on this Mac first")

    port = pick_port(args.port)
    results: list[tuple[str, bool, str]] = []
    addr = None
    with PhoneConsole(port, args.baud) as con:
        name, busy, own = board_bt_id(con)
        if not name:
            sys.exit("FAIL: the BT401 hasn't reported its name: is it answering? (bt401_probe)")
        print(f"Board's Bluetooth name: {name}")

        # ---- pair and connect ----
        def wait_connected(secs: int) -> bool:
            for _ in range(secs):
                if blueutil("--is-connected", addr) == "1":
                    return True
                time.sleep(1)
            return False

        # Every board's module has the same name, so the Mac's paired list can hold modules from
        # other boards under it: go by this module's own address, and forget the others.
        addr = own or find_device(name, 2)
        if own:
            for line in blueutil("--paired").splitlines():
                m = re.search(r"address: ([0-9a-f-]{17}),.*name: \"([^\"]*)\"", line)
                if m and m.group(2) == name and m.group(1) != own and "not connected" in line:
                    print(f"Forgetting {m.group(1)}: another board's module with the same name")
                    blueutil("--unpair", m.group(1))

        def other_link() -> bool:
            """The module is connected, but not to this Mac: a phone has it (it takes one at a time)."""
            return board_bt_name(con, 2)[1] and not (addr and blueutil("--is-connected", addr) == "1")

        if busy and other_link():
            # The BT401 reconnects to the last phone it knew when it powers up, and holds one link
            # at a time: drop that one, or the Mac can't connect.
            print("The module is connected to another device (a phone?): disconnecting it")
            con.send("bt401_at BA01")
            time.sleep(3)
        if addr and blueutil("--is-connected", addr) != "1":
            # Paired before: try that first (re-pairing a device the Mac already knows fails).
            print(f"Connecting to {addr} (paired before) ...")
            blueutil("--connect", addr, timeout=30)
            if not wait_connected(10):
                print("  that pairing doesn't work any more: forgetting it and pairing again")
                blueutil("--unpair", addr)
                time.sleep(2)
        if not addr or blueutil("--is-connected", addr) != "1":
            con.send("bt401_at BA06")                      # discoverable
            time.sleep(2)
            addr = addr or find_device(name)
            if not addr:
                results.append(("pairing", False, "the Mac didn't find the board in a scan"))
                return report(results)
            print(f"Pairing with {addr} ...")
            out = blueutil("--pair", addr, "0000", timeout=60)
            if out:
                print("  " + out)
            for _ in range(3):
                blueutil("--connect", addr, timeout=30)
                if wait_connected(10):
                    break
        connected = blueutil("--is-connected", addr) == "1"
        why = addr
        if not connected and other_link():
            why = (f"{addr}: the module is connected to another device (your phone?), and it takes one at a "
                   "time: turn that phone's Bluetooth off or forget the board on it, then run again")
        results.append(("pairing", connected, why))
        if args.pair_only:
            if connected and not args.keep_paired:
                blueutil("--disconnect", addr)
                blueutil("--unpair", addr)
            return report(results)
        if not connected:
            return report(results)

        out_dev = in_dev = None
        for _ in range(40):           # CoreAudio takes a while to list it after a fresh pairing
            out_dev = find_audio_device(name, "output")
            in_dev = find_audio_device(name, "input")
            if out_dev is not None and in_dev is not None:
                break
            time.sleep(1)
        print(f"Mac audio devices: output {out_dev}, input {in_dev}")
        if out_dev is None or in_dev is None:
            print("  the Mac's audio devices: " + ", ".join(d["name"] for d in sd.query_devices()))

        # The audio only flows with line 0 off-hook: a lifted handset, or the phone test board's relay closed.
        if not offhook(con, 0):
            msg = "line 0 is on-hook, so it carries no audio: lift the handset of the phone on line 0, or connect the phone test board"
            results += [("Mac to board", False, msg), ("board to Mac", False, msg)]
            if not args.keep_paired and addr:
                blueutil("--disconnect", addr)
                blueutil("--unpair", addr)
            return report(results)
        fix = PhoneConsole(args.fixture_port, args.baud).__enter__() if args.fixture_port else None
        fline = args.fixture_line
        if fix:
            fix.is_alive(10)
            if not offhook(fix, fline):
                print("The fixture's line is on-hook: a phone is on line 0, not the adapter; measuring on the board")
                fix.__exit__(None, None, None)
                fix = None
        if fix:
            # The fixture is the far-end phone: no dial tone on either line while the tones run.
            for c, l in ((con, 0), (fix, fline)):
                c.is_alive(10)
                c.send("testmode 1")
                c.send(f"silence {l}")
            print(f"Far end: the test fixture's line {fline}, through the phone test board")
        con.send("bt401_dac on")
        try:
            # ---- Mac -> board ----
            if out_dev is None:
                results.append(("Mac to board", False, "no Bluetooth output device on the Mac"))
            else:
                fs_out = int(sd.query_devices(out_dev)["default_samplerate"])
                where, lvl = (("at the fixture", lambda ms: line_level(fix, MAC_TO_BOARD_HZ, ms, fline)) if fix else
                              ("on line 0", lambda ms: board_level(con, MAC_TO_BOARD_HZ, ms)))
                quiet = lvl(1000)
                t = np.arange(int(fs_out * 4)) / fs_out
                tone = (0.3 * np.sin(2 * np.pi * MAC_TO_BOARD_HZ * t)).astype(np.float32)
                player = threading.Thread(target=play_blocking, args=(tone, fs_out, out_dev))
                player.start()
                time.sleep(1.5)                            # past the start of the stream
                loud = lvl(1500)
                player.join()
                ok = quiet is not None and loud is not None and loud - quiet >= PASS_MARGIN_DB
                results.append(("Mac to board", ok, f"{MAC_TO_BOARD_HZ} Hz {where}: {loud} dBFS, {quiet} dBFS without it"))

            # ---- board -> Mac ----
            if in_dev is None:
                results.append(("board to Mac", False, "no Bluetooth microphone on the Mac"))
            else:
                fs_in = int(sd.query_devices(in_dev)["default_samplerate"])
                # opening the mic switches the link to hands-free: the tone starts 2.5 s in
                src = (lambda: fix.send(f"toneout {BOARD_TO_MAC_HZ} 2500 {fline}")) if fix else \
                      (lambda: con.send(f"toneout {BOARD_TO_MAC_HZ} 2500 0"))
                x = record_blocking(fs_in, in_dev, 6, 2.5, src)
                quiet = tone_db(x[: int(fs_in * 2)], fs_in, BOARD_TO_MAC_HZ)
                loud = tone_db(x[int(fs_in * 3): int(fs_in * 5)], fs_in, BOARD_TO_MAC_HZ)
                ok = loud - quiet >= PASS_MARGIN_DB
                results.append(("board to Mac", ok, f"{BOARD_TO_MAC_HZ} Hz at the Mac"
                                + (" (played by the fixture)" if fix else "")
                                + f": {loud:.1f} dBFS, {quiet:.1f} dBFS without it"))
        finally:
            con.send("bt401_dac auto")
            if fix:
                for c in (con, fix):
                    c.send("testmode 0")
                fix.__exit__(None, None, None)
            if not args.keep_paired and addr:
                blueutil("--disconnect", addr)
                blueutil("--unpair", addr)
    return report(results)


def report(results: list[tuple[str, bool, str]]) -> int:
    print()
    for what, ok, detail in results:
        print(f"  {'PASS' if ok else 'FAIL'}  {what:14s} {detail}")
    allok = bool(results) and all(ok for _, ok, _ in results)
    print("\nBluetooth test:", "PASS" if allok else "FAIL")
    return 0 if allok else 1


if __name__ == "__main__":
    sys.exit(main())
