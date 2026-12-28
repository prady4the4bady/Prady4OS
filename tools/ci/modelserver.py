#!/usr/bin/env python3
"""DDR-1256: a model that answers from a script, for the gates of the domain agents.

QEMU starts one per connection (guestfwd=tcp:...-cmd:python3 tools/ci/modelserver.py DIR),
with the socket as stdin and stdout. It speaks as much of Ollama's /api/generate as an
agent needs. DIR/script.json is [{"goal": text, "answers": [...]}, ...]: the first entry
whose goal is in the question answers, and the k-th question for it gets answer k. Every
question is added to DIR/questions.jsonl. @ACTION@ in an answer becomes the number of the
first waiting action in the question. The answer is sent in two pieces.
An answer can also be {"raw": text}, bytes (latin-1) that go into the JSON string as they are, or
{"http": text}, all the bytes of the answer (DDR-1258 P4).
"""
import fcntl
import json
import os
import re
import sys
import time


def main():
    d = sys.argv[1]
    inp, out = sys.stdin.buffer, sys.stdout.buffer
    size = 0
    while True:
        line = inp.readline()
        if not line.strip():
            break
        if line.lower().startswith(b"content-length:"):
            size = int(line.split(b":")[1])
    req = json.loads(inp.read(size))
    with open(os.path.join(d, "script.json")) as f:
        script = json.load(f)
    with open(os.path.join(d, "questions.jsonl"), "a+") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        f.seek(0)
        old = [json.loads(x) for x in f]
        rule = next((r for r in script if r["goal"] in req["prompt"]), None)
        goal = rule["goal"] if rule else None
        k = sum(q["goal"] == goal for q in old)
        ans = rule["answers"][k] if rule and k < len(rule["answers"]) else None
        num = re.search(r"actions that wait: (\d+)", req["prompt"])
        if isinstance(ans, str) and num:
            ans = ans.replace("@ACTION@", num.group(1))
        f.write(json.dumps({"goal": goal, "model": req["model"], "prompt": req["prompt"], "answer": ans}) + "\n")
    if ans is None:
        out.write(b"HTTP/1.0 500 No Answer\r\nContent-Length: 0\r\n\r\n")
        out.flush()
        return
    if isinstance(ans, dict) and "http" in ans:
        out.write(ans["http"].encode("latin-1"))
        out.flush()
        return
    raw = ans["raw"].encode("latin-1") if isinstance(ans, dict) else None
    body = json.dumps({"model": req["model"], "created_at": "2026-01-01T00:00:00Z", "response": "@RAW@" if raw is not None else ans,
                       "done": True, "context": list(range(200))}, separators=(",", ":")).encode()
    if raw is not None:
        body = body.replace(b"@RAW@", raw)
    msg = b"HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n" % len(body) + body
    cut = msg.index(b'"response"') + 20
    out.write(msg[:cut])
    out.flush()
    time.sleep(0.2)
    out.write(msg[cut:])
    out.flush()


main()
