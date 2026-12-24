"""Speech to text through an OpenAI-style /v1/audio/transcriptions endpoint (faster-whisper in a container)."""
import http.client
import json
import struct
import uuid
from urllib.parse import urlsplit


def wav(pcm, rate=8000):
    n = len(pcm)
    return (b"RIFF" + struct.pack("<I", 36 + n) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, rate, rate * 2, 2, 16)
            + b"data" + struct.pack("<I", n) + pcm)


def transcribe(base_url, model, pcm, language="en", timeout=60):
    """The words in 8 kHz 16-bit mono audio, or "" if nothing came back. Blocking: run in a thread."""
    boundary = uuid.uuid4().hex
    parts = []
    for name, value in (("model", model), ("language", language), ("response_format", "json"), ("temperature", "0")):
        parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="{name}"\r\n\r\n{value}\r\n'.encode())
    parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="call.wav"\r\n'
                 f"Content-Type: audio/wav\r\n\r\n".encode() + wav(pcm) + b"\r\n")
    parts.append(f"--{boundary}--\r\n".encode())
    body = b"".join(parts)
    u = urlsplit(base_url)
    conn = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=timeout)
    try:
        conn.request("POST", "/v1/audio/transcriptions", body,
                     {"Content-Type": "multipart/form-data; boundary=" + boundary})
        resp = conn.getresponse()
        data = resp.read()
        if resp.status != 200:
            return ""
        return json.loads(data).get("text", "").strip()
    except Exception:
        return ""
    finally:
        conn.close()
