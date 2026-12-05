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
    and on (Settings -> General -> Board hardware, and Settings -> Bluetooth).
  - A phone on line 0 with the handset lifted (or a ~600 ohm load across tip
    and ring), so the line carries audio.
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
    end = time.time() + wait_s
    while True:
        text = "\n".join(con.send("bt401_state"))
        m = re.search(r"own name: '([^']*)'", text)
        if "task: running" in text and m and m.group(1):
            return m.group(1), "connected=1" in text
        if time.time() > end:
            if "task: running" not in text:
                sys.exit("FAIL: the BT401 driver isn't running (Bluetooth off, or the board isn't set to BT401)\n" + text)
            return "", False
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


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_common_args(ap)
    ap.add_argument("--keep-paired", action="store_true", help="leave the board paired with this Mac")
    args = ap.parse_args()
    if not shutil.which("blueutil"):
        sys.exit("needs blueutil: brew install blueutil")
    if blueutil("--power").strip() != "1":
        sys.exit("turn Bluetooth on on this Mac first")

    port = pick_port(args.port)
    results: list[tuple[str, bool, str]] = []
    addr = None
    with PhoneConsole(port, args.baud) as con:
        name, _ = board_bt_name(con)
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

        addr = find_device(name, 2)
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
            blueutil("--pair", addr, "0000", timeout=60)
            for _ in range(3):
                blueutil("--connect", addr, timeout=30)
                if wait_connected(10):
                    break
        connected = blueutil("--is-connected", addr) == "1"
        results.append(("pairing", connected, addr))
        if not connected:
            return report(results)

        out_dev = in_dev = None
        for _ in range(15):                                # CoreAudio takes a moment to list it
            out_dev = find_audio_device(name, "output")
            in_dev = find_audio_device(name, "input")
            if out_dev is not None:
                break
            time.sleep(1)
        print(f"Mac audio devices: output {out_dev}, input {in_dev}")

        con.send("bt401_dac on")
        try:
            # ---- Mac -> board ----
            if out_dev is None:
                results.append(("Mac to board", False, "no Bluetooth output device on the Mac"))
            else:
                fs_out = int(sd.query_devices(out_dev)["default_samplerate"])
                quiet = board_level(con, MAC_TO_BOARD_HZ, 1000)
                t = np.arange(int(fs_out * 4)) / fs_out
                tone = (0.3 * np.sin(2 * np.pi * MAC_TO_BOARD_HZ * t)).astype(np.float32)
                player = threading.Thread(target=play_blocking, args=(tone, fs_out, out_dev))
                player.start()
                time.sleep(1.5)                            # past the start of the stream
                loud = board_level(con, MAC_TO_BOARD_HZ, 1500)
                player.join()
                ok = quiet is not None and loud is not None and loud - quiet >= PASS_MARGIN_DB
                results.append(("Mac to board", ok, f"{MAC_TO_BOARD_HZ} Hz on line 0: {loud} dBFS, {quiet} dBFS without it"))

            # ---- board -> Mac ----
            if in_dev is None:
                results.append(("board to Mac", False, "no Bluetooth microphone on the Mac"))
            else:
                fs_in = int(sd.query_devices(in_dev)["default_samplerate"])
                # opening the mic switches the link to hands-free: the tone starts 2.5 s in
                x = record_blocking(fs_in, in_dev, 6, 2.5, lambda: con.send(f"toneout {BOARD_TO_MAC_HZ} 2500 0"))
                quiet = tone_db(x[: int(fs_in * 2)], fs_in, BOARD_TO_MAC_HZ)
                loud = tone_db(x[int(fs_in * 3): int(fs_in * 5)], fs_in, BOARD_TO_MAC_HZ)
                ok = loud - quiet >= PASS_MARGIN_DB
                results.append(("board to Mac", ok, f"{BOARD_TO_MAC_HZ} Hz at the Mac: {loud:.1f} dBFS, {quiet:.1f} dBFS without it"))
        finally:
            con.send("bt401_dac auto")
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
