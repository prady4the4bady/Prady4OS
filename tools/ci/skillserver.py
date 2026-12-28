#!/usr/bin/env python3
"""DDR-1256 P9: the machine that has the skills, for smoke-agent-skill.

QEMU starts one per connection, with the socket as stdin and stdout. DIR/skills.json is
{"<name>": "<text>"}; only these names are answered.
"""
import json
import os
import sys


def main():
    inp, out = sys.stdin.buffer, sys.stdout.buffer
    name = inp.readline().split()[1].decode()[1:]
    while inp.readline().strip():
        pass
    with open(os.path.join(sys.argv[1], "skills.json")) as f:
        text = json.load(f).get(name)
    if text is None:
        out.write(b"HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n")
    else:
        text = text.encode()
        out.write(b"HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n" % len(text) + text)
    out.flush()


main()
