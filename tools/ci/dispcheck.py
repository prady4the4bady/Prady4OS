#!/usr/bin/env python3
"""DDR-1242 P1: run one boot of user/displaytest.c and compare what the emulated
display shows with what the program drew. Usage: dispcheck.py <image>

The program prints "PRADYOS_DSP_SHOT n=<n> ." and waits. This takes a screenshot
through QMP, compares every pixel, and answers with a click. The boot itself is
judged by boot_test.sh from EXTRA_SENTINEL."""
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

W, H = 1024, 768
# The same as AREA in user/displaytest.c. Area k has pattern k + 2.
AREA = [(100, 100, 64, 48), (900, 700, 80, 40), (300, 650, 50, 50)] \
    + [(10 + 150 * k, 10, 20, 20) for k in range(6)] \
    + [(100 * k, 300, 40, 40) for k in range(5)] \
    + [(500, 400, 70, 30)] \
    + [(600 + 100 * k, 500, 33, 17) for k in range(3)]
# What each screenshot must show in addition to the one before. Area 1 is drawn
# but never flushed: it comes only with 8, where everything is sent again.
NEW = {1: [], 2: [0], 3: [2], 4: [3, 4, 5, 6, 7, 8], 6: [9, 10, 11, 12, 13],
       8: [14, 1, 15, 16, 17]}


def paint(pic, x0, y0, w, h, seed):
    for y in range(y0, y0 + h):
        row = bytearray()
        g = (y * 5 + seed * 53) & 255
        for x in range(x0, x0 + w):
            row += bytes(((x * 3 + seed * 29) & 255, g, ((x ^ y) + seed * 17) & 255))
        at = (y * W + x0) * 3
        pic[at:at + 3 * w] = row


def ppm(path):
    with open(path, "rb") as f:
        raw = f.read()
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", raw)
    if not m:
        return None, b""
    return (int(m[1]), int(m[2])), raw[m.end():]


class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(30)
        self.s.connect(path)
        self.f = self.s.makefile("rw")
        self.f.readline()
        self.cmd("qmp_capabilities")

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if "error" in r:
                raise RuntimeError("%s: %s" % (name, r["error"]))
            if "return" in r:
                return r["return"]

    def click(self):
        for down in (True, False):
            self.cmd("input-send-event", events=[
                {"type": "btn", "data": {"button": "left", "down": down}}])
            time.sleep(0.1)


def compare(n, want, path):
    size, got = ppm(path)
    if size != (W, H):
        return "the screen is %s" % (size,)
    if got == want:
        return None
    bad = [k for k in range(0, len(want), 3) if got[k:k + 3] != want[k:k + 3]]
    where = {next((a for a, (x, y, w, h) in enumerate(AREA)
                   if x <= k // 3 % W < x + w and y <= k // 3 // W < y + h), None)
             for k in bad}
    names = sorted("area %d" % a if a is not None else "the rest" for a in where)
    return "%d pixels differ, in %s" % (len(bad), ", ".join(names))


def main():
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock, shot = os.path.join(tmp, "qmp"), "build/gatelogs/display.ppm"
    log = "build/gatelogs/smoke-display-serial.log"
    open(log, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, SERIAL_LOG=log, KEEP_SERIAL="1")
    boot = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
    want = bytearray(W * H * 3)
    paint(want, 0, 0, W, H, 1)
    qmp, seen, fail = None, [], 0
    try:
        while boot.poll() is None:
            time.sleep(0.05)
            with open(log, "rb") as f:
                text = f.read()
            asked = [int(n) for n in re.findall(rb"PRADYOS_DSP_SHOT n=(\d+) \.", text)]
            if len(asked) <= len(seen):
                continue
            n = asked[len(seen)]
            seen.append(n)
            qmp = qmp or Qmp(sock)
            # Without a name QEMU takes the VGA card, which shows the BIOS.
            qmp.cmd("screendump", filename=os.path.abspath(shot), device="gpu0", head=0)
            for a in NEW.get(n, []):
                paint(want, *AREA[a], a + 2)
            err = compare(n, bytes(want), shot)
            print("[display] shot %d: %s" % (n, "FAIL - " + err if err else "ok"), flush=True)
            if err:
                fail = 1
                os.replace(shot, "build/gatelogs/display-%d.ppm" % n)
            qmp.click()
    except (OSError, RuntimeError, ValueError) as e:
        if boot.poll() is None:
            print("[display] FAIL - %s" % e, flush=True)
            fail = 1
    rc = boot.wait()
    if os.path.exists(sock):
        os.unlink(sock)
    os.rmdir(tmp)
    if seen != sorted(NEW):
        print("[display] FAIL - screenshots %s, not %s" % (seen, sorted(NEW)))
        fail = 1
    if rc or fail:
        sys.exit(rc or 1)
    print("[display] PASS")


main()
