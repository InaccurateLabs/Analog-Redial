"""Voice activity detection by loudness, for 8 kHz phone audio: no model, no dependencies.

The noise floor is the quietest tenth of the last three seconds (speech has pauses, noise doesn't), so a hissy
line raises the bar and a quiet one lowers it. Speech starts after `start_ms` above the bar and ends after `end_ms`
below it (a lower bar once speaking, so a word's quiet tail doesn't end it early)."""
import array
import collections
import math


def rms(pcm):
    a = array.array("h")
    a.frombytes(pcm[: len(pcm) & ~1])
    return math.sqrt(sum(x * x for x in a) / len(a)) if a else 0.0


class Vad:
    def __init__(self, frame_ms=20, start_ms=80, end_ms=700, min_level=300.0, ratio=3.0):
        self.start_n = max(1, start_ms // frame_ms)
        self.end_n = max(1, end_ms // frame_ms)
        self.min_level, self.ratio = min_level, ratio
        self.noise = min_level / ratio
        self.recent = collections.deque(maxlen=150)      # the last 3 s of frame levels
        self.speaking = False
        self.run = 0
        self.n = 0

    def threshold(self, mult=1.0):
        return max(self.min_level, self.noise * self.ratio) * mult

    def feed(self, level, mult=1.0):
        """One frame's loudness in; "start", "end" or None out."""
        self.recent.append(level)
        self.n += 1
        if self.n % 10 == 0 and len(self.recent) >= 50:
            self.noise = min(sorted(self.recent)[len(self.recent) // 10], 1500.0)
        loud = level > self.threshold(mult) * (0.6 if self.speaking else 1.0)
        if not self.speaking:
            self.run = self.run + 1 if loud else 0
            if self.run >= self.start_n:
                self.speaking, self.run = True, 0
                return "start"
        else:
            self.run = self.run + 1 if not loud else 0
            if self.run >= self.end_n:
                self.speaking, self.run = False, 0
                return "end"
        return None

    def reset(self, speaking=False):
        self.speaking, self.run = speaking, 0


class Burst:
    """Cutting in on someone: speech is choppy (consonants dip), so instead of unbroken loudness this wants `need` loud
    frames out of the last `window` (9 of 16: about 180 ms of speech within 320 ms)."""

    def __init__(self, window=16, need=9):
        self.recent, self.need = collections.deque(maxlen=window), need

    def feed(self, loud):
        self.recent.append(bool(loud))
        return sum(self.recent) >= self.need

    def reset(self):
        self.recent.clear()
