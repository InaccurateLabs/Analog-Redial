#!/usr/bin/env python3
"""Times a chat model the way a phone call uses it: model load, time to the first token, time to the first full
sentence (when text-to-speech can start), and generation speed.

  llm_bench.py MODEL [MODEL...]        # each model: a cold start (unloaded first), then four short questions
"""
import json, re, subprocess, sys, time, urllib.request

URL = "http://127.0.0.1:11434/api/chat"
SYSTEM = ("You are a friendly voice assistant on a telephone. Answer in one or two short sentences, in plain words, "
          "with no lists, no markdown and no emoji. If you do not know, say so.")
PROMPTS = ["What is the capital of Australia?",
           "Why is the sky blue?",
           "Can you give me an idea for dinner tonight? I have chicken, rice and some broccoli.",
           "Tell me a short joke."]
SENT = re.compile(r"[.!?](\s|$)")


def chat(model, prompt, system=SYSTEM):
    body = json.dumps({"model": model, "stream": True, "think": False,
                       "messages": [{"role": "system", "content": system}, {"role": "user", "content": prompt}],
                       "options": {"temperature": 0.7, "num_predict": 120}}).encode()
    req = urllib.request.Request(URL, body, {"Content-Type": "application/json"})
    t0 = time.time()
    first = sent = None
    text, final = "", {}
    with urllib.request.urlopen(req, timeout=300) as r:
        for line in r:
            d = json.loads(line)
            piece = d.get("message", {}).get("content", "")
            if piece and first is None:
                first = time.time() - t0
            text += piece
            if sent is None and SENT.search(text):
                sent = time.time() - t0
            if d.get("done"):
                final = d
    total = time.time() - t0
    tps = final.get("eval_count", 0) / max(final.get("eval_duration", 1) / 1e9, 1e-6)
    return dict(first=first or total, sent=sent or total, total=total, tps=tps,
                load=final.get("load_duration", 0) / 1e9, text=text.strip())


def sh(*a):
    return subprocess.run(a, capture_output=True, text=True).stdout.strip()


for model in sys.argv[1:]:
    print(f"\n== {model}")
    sh("docker", "exec", "ollama", "ollama", "stop", model)
    time.sleep(2)
    r = chat(model, "Say hello.")
    print("   cold start (unloaded -> answering): load %.1fs, first token %.1fs" % (r["load"], r["first"]))
    rows = []
    for p in PROMPTS:
        r = chat(model, p)
        rows.append(r)
        print("   first token %.2fs | first sentence %.2fs | %5.1f tok/s | %s" % (r["first"], r["sent"], r["tps"], r["text"][:72]))
    med = lambda k: sorted(x[k] for x in rows)[len(rows) // 2]
    print("   MEDIAN: first token %.2fs, first sentence %.2fs, %.1f tok/s" % (med("first"), med("sent"), med("tps")))
    print("   GPU:", sh("docker", "exec", "ollama", "ollama", "ps").splitlines()[-1][:110])
