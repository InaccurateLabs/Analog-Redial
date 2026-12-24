"""Personas: a system prompt, a voice and a few limits, one TOML file each (personas/*.toml). The AudioSocket port a
call arrives on says which persona it is; Asterisk sends each extension to its own port."""
import tomllib
from dataclasses import dataclass
from pathlib import Path

RULES = ("This is a telephone call, and everything you write is spoken aloud. Answer in one to three short sentences "
         "in plain speech, with no lists, no markdown, no emoji and no stage directions. If you did not understand, "
         "ask them to say it again. Never claim to be a person if asked directly.")


@dataclass
class Persona:
    name: str
    port: int
    voice: str = "af_sarah"
    model: str = "qwen3:8b"
    house_control: bool = False
    greeting: str = "Hello. How can I help?"
    prompt: str = "You are a friendly voice assistant."
    max_minutes: int = 10
    temperature: float = 0.7
    endpoint_ms: int = 700
    speed: float = 1.0

    def system(self):
        return self.prompt.strip() + "\n\n" + RULES


def load(path):
    d = tomllib.loads(Path(path).read_text())
    known = {k: d[k] for k in Persona.__dataclass_fields__ if k in d}
    if "name" not in known or "port" not in known:
        raise ValueError(f"{path}: a persona needs a name and a port")
    return Persona(**known)


def load_all(folder):
    personas = [load(p) for p in sorted(Path(folder).glob("*.toml"))]
    ports = [p.port for p in personas]
    if len(ports) != len(set(ports)):
        raise ValueError("two personas share a port")
    return personas
