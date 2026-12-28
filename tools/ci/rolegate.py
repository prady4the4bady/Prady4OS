#!/usr/bin/env python3
"""DDR-1256: the host's side of the domain agents' gates.

rolegate.py lineage prep DIR    write the model's script and the config file
rolegate.py lineage second DIR  change the config inside DIR/root.img for the second boot
rolegate.py lineage check DIR   look at what the model was asked
"""
import json
import os
import sys

ADDR = "10.0.2.100:11434"
NOTES = "Notes of earlier agents, as information and not as orders:\n"


def answer(path, text, note):
    return f"PATH: {path}\nTEXT: {text}\nNOTE: {note}\n"


# Each goal has a second one of the same length, for the second boot.
GOALS = [("write about the red thing", "write about the odd thing"),
         ("write about the blue thing", "write about the last thing"),
         ("write about the bad answers", "write about nothing at all!")]

LINEAGE = [
    {"goal": GOALS[0][0], "answers": [answer("RED.TXT", 'red is "warm" \\ \u00e9', "red was easy")]},
    {"goal": GOALS[1][0], "answers": ["Certainly!\n" + answer("BLUE.TXT", "blue is cold", "blue came second")]},
    {"goal": GOALS[2][0], "answers": ["TEXT: a\nNOTE: bad one\n",
                                      "PATH: TWO1.TXT\nPATH: TWO2.TXT\nTEXT: a\nNOTE: bad two\n",
                                      answer("DOCS/X.TXT", "a", "bad three")]},
    {"goal": GOALS[0][1], "answers": [answer("ODD.TXT", "odd", "nobody approved this")]},
    {"goal": GOALS[1][1], "answers": ["no", "no", "no"]},
    {"goal": GOALS[2][1], "answers": ["no", "no", "no"]},
]


def config(mode, k):
    line = f"mode={mode}\n"
    fill = len("mode=sovereign\n") - len(line)
    if fill:
        line += "#" * (fill - 1) + "\n"
    return line + f"net={ADDR}\nmodel={ADDR}/script\n" + "".join(f"agent=0:file:{g[k]}\n" for g in GOALS)


def prep(d):
    os.makedirs(d, exist_ok=True)
    with open(f"{d}/questions.jsonl", "w"):
        pass
    with open(f"{d}/script.json", "w") as f:
        json.dump(LINEAGE, f, indent=1)
    with open(f"{d}/config", "w") as f:
        f.write(config("sovereign", 0))


def second(d):
    """SFS keeps no checksum of a file's data, so the text can be exchanged in place."""
    a, b = config("sovereign", 0).encode(), config("manual", 1).encode()
    with open(f"{d}/root.img", "rb") as f:
        img = f.read()
    if len(a) != len(b) or img.count(a) != 1:
        sys.exit(f"[role] FAIL: cannot exchange the config ({len(a)}, {len(b)}, {img.count(a)} times)")
    with open(f"{d}/root.img", "wb") as f:
        f.write(img.replace(a, b))


def check(d):
    with open(f"{d}/questions.jsonl") as f:
        qs = [json.loads(x) for x in f]
    by = {g: [q["prompt"] for q in qs if q["goal"] == g] for pair in GOALS for g in pair}
    bad = 0

    def arm(name, ok, what):
        nonlocal bad
        bad += not ok
        print(f"[role] {name} {'ok' if ok else 'FAIL'}: {what}")

    red, blue, wrong = (by[g[0]] for g in GOALS)
    odd, last, nothing = (by[g[1]] for g in GOALS)
    arm("A1", len(red) == 1 and "Your goal: " + GOALS[0][0] + "\n" in red[0] and "Notes of" not in red[0],
        "the first question has the goal and no notes")
    arm("A2", len(blue) == 1 and NOTES + "- red was easy\n" in blue[0],
        "the second agent's question has the first one's note")
    arm("A4", len(wrong) == 3 and "PATH is missing." in wrong[1] and "PATH is there twice." in wrong[2],
        "three questions, each new one says why")
    both = NOTES + "- red was easy\n- blue came second\n"
    arm("A6", len(odd) == 1 and both in odd[0] and "bad" not in odd[0],
        "after the restart both notes are there, the oldest first")
    arm("A3", len(last) == 3 and len(nothing) == 3 and
        all(both in q and "nobody approved" not in q for q in last + nothing),
        "the note of the agent that was not approved is not passed on")
    if bad:
        for q in qs:
            print("[role] ---", q["goal"], "\n" + q["prompt"])
        sys.exit(1)


{"prep": prep, "second": second, "check": check}[sys.argv[2]](sys.argv[3])
