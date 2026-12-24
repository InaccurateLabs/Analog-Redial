"""Turning a model's stream of words into short spoken chunks, and cleaning text for the voice."""
import re

_ABBREV = re.compile(r"\b(Mr|Mrs|Ms|Dr|St|Jr|Sr|vs|etc|No|Mt|Ave)\.$|\b[A-Za-z]\.$|\be\.g\.$|\bi\.e\.$")
_END = re.compile(r"""[.!?…]+["')\]]*(\s+|$)""")
_SOFT = re.compile(r"[,;:](\s+)|\s[-–—]\s")
_ACTION = re.compile(r"\*[^*\n]{0,80}\*|\([^)\n]{0,80}\)|\[[^\]\n]{0,80}\]")


def clean(text):
    """What can be said: no markdown, stage directions, emoji or fancy punctuation."""
    text = _ACTION.sub(" ", text)
    text = text.replace("’", "'").replace("‘", "'").replace("“", '"').replace("”", '"').replace("…", "...")
    text = re.sub(r"[`#*_~|<>]", " ", text)
    text = "".join(c for c in text if c == "\n" or 32 <= ord(c) < 127)
    return " ".join(text.split())


class Splitter:
    """feed() model text as it arrives; get back chunks to speak. The first chunk of a reply may end at a comma
    once it is 24 characters long, so speech starts sooner; later chunks end at sentence ends (or, if a sentence
    runs past 220 characters, at a space)."""

    def __init__(self, first_soft=24, max_len=220):
        self.buf, self.first_soft, self.max_len, self.n = "", first_soft, max_len, 0

    def _cut(self, i):
        chunk, self.buf = self.buf[:i], self.buf[i:].lstrip()
        chunk = clean(chunk)
        if chunk:
            self.n += 1
        return chunk

    def feed(self, piece):
        self.buf += piece
        out = []
        while True:
            cut = None
            for m in _END.finditer(self.buf):
                if m.end() == len(self.buf) and not m.group(1):
                    break                      # the sentence may still be going: "3." then "5 miles"
                if not _ABBREV.search(self.buf[: m.start() + 1].rstrip("\"')]")):
                    cut = m.end()
                    break
            if cut is None and self.n == 0 and len(self.buf) >= self.first_soft:
                m = _SOFT.search(self.buf, self.first_soft - 4)
                if m:
                    cut = m.end()
            if cut is None and len(self.buf) > self.max_len:
                cut = self.buf.rfind(" ", 0, self.max_len) + 1 or self.max_len
            if cut is None:
                return out
            chunk = self._cut(cut)
            if chunk:
                out.append(chunk)

    def flush(self):
        chunk = self._cut(len(self.buf))
        return chunk or None


HALLUCINATIONS = {"you", "thank you", "thanks", "thanks for watching", "bye", "okay", "ok", "uh", "um", "hmm", "mm"}


def worth_answering(text, speech_ms):
    """Speech recognizers invent 'Thank you.' from a short noise; don't answer those."""
    words = re.sub(r"[^a-z' ]", "", text.lower()).strip()
    if len(words) < 2:
        return False
    return not (speech_ms < 600 and words in HALLUCINATIONS)


def dedupe(words):
    """Speech recognizers on garbled audio sometimes loop: "Tell me. Tell me. Tell me. Tell me." Keep it once."""
    parts = re.findall(r"[^.!?]+[.!?]*\s*", words)
    out = []
    for p in parts:
        if len(out) >= 2 and all(re.sub(r"\W", "", p).lower() == re.sub(r"\W", "", o).lower() for o in out[-2:]):
            continue
        out.append(p)
    return "".join(out).strip()
