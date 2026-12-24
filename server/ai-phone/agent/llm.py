"""Ollama chat, streamed. The request runs in a thread; the words come back through an asyncio queue, and cancelling
the consumer (the caller interrupted) closes the connection so the model stops generating."""
import asyncio
import http.client
import json
import threading
from urllib.parse import urlsplit


async def stream_chat(base_url, model, messages, temperature=0.7, num_predict=160):
    u = urlsplit(base_url)
    loop = asyncio.get_running_loop()
    q = asyncio.Queue()
    stop = threading.Event()
    body = json.dumps({"model": model, "messages": messages, "stream": True, "think": False,
                       "options": {"temperature": temperature, "num_predict": num_predict}})

    def worker():
        conn = None
        try:
            conn = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=120)
            conn.request("POST", "/api/chat", body, {"Content-Type": "application/json"})
            resp = conn.getresponse()
            if resp.status != 200:
                raise RuntimeError(f"Ollama answered {resp.status}: {resp.read(200)!r}")
            while not stop.is_set():
                line = resp.readline()
                if not line:
                    break
                d = json.loads(line)
                piece = d.get("message", {}).get("content", "")
                if piece:
                    loop.call_soon_threadsafe(q.put_nowait, piece)
                if d.get("done"):
                    break
        except Exception as e:                      # reported to the consumer below
            loop.call_soon_threadsafe(q.put_nowait, e)
        finally:
            if conn:
                conn.close()
            loop.call_soon_threadsafe(q.put_nowait, None)

    threading.Thread(target=worker, daemon=True, name="ollama-stream").start()
    try:
        while True:
            item = await q.get()
            if item is None:
                return
            if isinstance(item, Exception):
                raise item
            yield item
    finally:
        stop.set()


def warm_up(base_url, model):
    """Loads the model into GPU memory (blocking; run in a thread) so the first answer doesn't wait for it."""
    u = urlsplit(base_url)
    try:
        conn = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=120)
        conn.request("POST", "/api/generate", json.dumps({"model": model, "prompt": "", "stream": False}),
                     {"Content-Type": "application/json"})
        conn.getresponse().read()
        conn.close()
    except Exception:
        pass
