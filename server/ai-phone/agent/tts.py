"""Text to speech: Kokoro in this process, one voice per persona, returned as 8 kHz 16-bit audio for the phone line.
(Kokoro makes 24 kHz audio; it's low-passed and brought down to the line's rate, trimmed and level-limited.)"""
import re
import threading

import numpy as np

OUT_RATE = 8000
_FIR = None


def _lowpass_taps(rate, cutoff=3600.0, taps=101):
    n = np.arange(taps) - (taps - 1) / 2
    return np.sinc(2 * cutoff / rate * n) * np.hamming(taps)


def to_phone(samples, rate):
    """float samples at `rate` -> int16 at 8 kHz, trimmed, with a little room before the next sentence."""
    global _FIR
    x = np.asarray(samples, dtype=np.float64)
    if rate != OUT_RATE:
        if _FIR is None or _FIR[0] != rate:
            _FIR = (rate, _lowpass_taps(rate))
        x = np.convolve(x, _FIR[1], mode="same")
        if rate % OUT_RATE == 0:
            x = x[:: rate // OUT_RATE]
        else:
            t = np.arange(int(len(x) * OUT_RATE / rate)) / OUT_RATE
            x = np.interp(t, np.arange(len(x)) / rate, x)
    peak = float(np.max(np.abs(x))) if len(x) else 0.0
    if peak < 1e-4:
        return np.zeros(0, dtype=np.int16)
    loud = np.nonzero(np.abs(x) > 0.01 * peak)[0]
    m = int(0.03 * OUT_RATE)
    x = x[max(loud[0] - m, 0): loud[-1] + m + 1]
    x = x * min(0.9 / peak, 1.6)                       # up to +4 dB, never past 90 % of full scale
    return np.clip(x * 32767, -32768, 32767).astype(np.int16)


def speakable(text):
    """Dial codes written 2-1-1 are read as digits, not "two dash one dash one"."""
    return re.sub(r"(?<=\d)-(?=\d)", " ", text)


class Kokoro:
    def __init__(self, models_dir):
        from pathlib import Path
        from kokoro_onnx import Kokoro as K
        d = Path(models_dir)
        self.k = K(str(d / "kokoro-v1.0.onnx"), str(d / "voices-v1.0.bin"))
        self.lock = threading.Lock()        # one sentence at a time through the model

    def synth(self, text, voice="af_sarah", speed=1.0):
        lang = "en-gb" if voice.startswith("b") else "en-us"
        with self.lock:
            samples, rate = self.k.create(speakable(text), voice=voice, speed=speed, lang=lang)
        return to_phone(samples, rate)
