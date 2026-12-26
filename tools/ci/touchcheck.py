#!/usr/bin/env python3
"""DDR-1245: play gestures on the emulated touch screen for user/touchtest.c.
Usage: touchcheck.py <image>

After each it presses q, and the program prints what it saw. boot_test.sh judges
those lines from EXTRA_SENTINEL. This judges the pointer's picture from QEMU's
trace (T7) and that the machine slept (T9)."""
import os
import re
import subprocess
import sys
import tempfile
import time

from dispcheck import Pointer, Qmp

LOG, TRACE = "build/gatelogs/smoke-touch-serial.log", "build/gatelogs/touch-trace.log"


class Gestures:
    def __init__(self, qmp, vnc, run):
        self.qmp, self.run, self.number, self.at = qmp, run, 0, 0
        self.trace = Pointer(qmp, vnc, TRACE)
        self.fail = 0

    def text(self):
        with open(LOG, "rb") as f:
            return f.read().decode(errors="replace")

    def wait(self, pattern):
        end = time.time() + 100
        while time.time() < end and self.run.poll() is None:
            m = re.compile(pattern).search(self.text(), self.at)
            if m:
                self.at = m.end()
                return m
            time.sleep(0.05)
        raise RuntimeError("no line %s" % pattern)

    def key(self, k):
        self.qmp.cmd("send-key", keys=[{"type": "qcode", "data": k}])

    def end(self, n):
        time.sleep(0.3)
        self.key("q")
        print("[touch] " + self.wait(r"PRADYOS_TCH_%d .*" % n)[0], flush=True)

    # A finger. Down gives it a new number, as a screen does.
    def send(self, slot, kind, number, x, y):
        def mtt(**d):
            return {"type": "mtt", "data": dict(slot=slot, axis="x", value=0, **d) | {"tracking-id": number}}
        events = [mtt(type=kind)]
        if kind != "end":
            for axis, value in (("x", x), ("y", y)):
                events.append({"type": "mtt", "data": {"type": "data", "slot": slot, "tracking-id": number,
                                                       "axis": axis, "value": value}})
        self.qmp.cmd("input-send-event", events=events)
        time.sleep(0.05)

    def down(self, slot, x, y):
        self.number += 1
        self.send(slot, "begin", self.number, x, y)

    def move(self, slot, x, y):
        self.send(slot, "update", self.number - 1 + slot if self.two else self.number, x, y)

    def up(self, slot):
        self.send(slot, "end", -1, 0, 0)

    two = False

    def mouse(self, x, y):
        self.trace.go([(x, y)])

    def button(self, name):
        for d in (True, False):
            self.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"button": name, "down": d}}])
            time.sleep(0.1)

    def check(self, what, ok, seen):
        print("[touch] %s: %s" % (what, "ok" if ok else "FAIL - %s" % (seen,)), flush=True)
        self.fail |= not ok

    def play(self):
        self.wait(r"PRADYOS_TCH_READY picture=0 \.")
        self.down(0, 8000, 16000)                       # T1: 250, 375
        self.up(0)
        self.end(1)

        self.down(0, 8000, 16000)                       # T2
        self.move(0, 10000, 16000)
        self.move(0, 12000, 20000)                      # 375, 468
        self.up(0)
        self.end(2)

        for n, way in ((3, 1), (4, -1)):                # T3: 82 pixels
            self.down(0, 8000, 16000)
            self.down(1, 10000, 16000)
            self.two = True
            for k in range(1, 8):
                self.move(0, 8000, 16000 + way * 500 * k)
                self.move(1, 10000, 16000 + way * 500 * k)
            self.two = False
            self.up(0)
            self.up(1)
            self.end(n)

        self.down(0, 8000, 16000)                       # T4
        time.sleep(1.5)
        self.end(5)
        self.up(0)
        self.end(6)
        self.down(0, 8000, 16000)
        time.sleep(0.2)
        self.up(0)
        self.end(7)

        self.down(0, 8000, 16000)                       # T5: 4 pixels each way
        self.move(0, 8150, 16180)
        self.up(0)
        self.end(8)

        self.down(0, 8000, 16000)                       # T6
        self.move(0, 12000, 20000)
        self.down(1, 20000, 10000)
        self.two = True
        self.move(1, 24000, 8000)
        self.up(0)
        self.move(1, 28000, 4000)
        self.move(1, 20000, 10000)
        self.two = False
        self.end(9)
        self.up(1)
        self.down(0, 16000, 8000)                       # 500, 187
        self.up(0)
        self.end(10)

        self.mouse(24000, 24000)                        # T8: 750, 562
        self.button("left")
        self.button("wheel-up")
        self.end(11)

        self.trace.commands()                           # T7
        self.mouse(24320, 24000)
        shown = self.trace.commands()
        self.down(0, 8000, 16000)
        self.up(0)
        gone = self.trace.commands()
        self.mouse(24640, 24000)
        back = self.trace.commands()
        self.check("T7 the picture of a mouse", shown and shown[-1][1:3] == (760, 562) and shown[-1][3], shown)
        self.check("T7 none for a finger", len(gone) == 1 and gone[0][3] == 0, gone)
        self.check("T7 again for a mouse", back and back[-1][1:3] == (770, 562) and back[-1][3], back)
        self.end(12)

        self.down(0, 8000, 16000)                       # T9
        self.move(0, 12000, 20000)
        time.sleep(0.2)
        self.key("s")
        end = time.time() + 60
        while time.time() < end and not any(e["event"] == "SUSPEND" for e in self.qmp.events):
            self.qmp.cmd("query-status")
            time.sleep(0.1)
        self.up(0)
        self.wait(r"PRADYOS_TCH_SLEEP r=0 \.")
        self.qmp.cmd("query-status")
        names = [e["event"] for e in self.qmp.events if e["event"] in ("SUSPEND", "WAKEUP")]
        self.check("T9 the machine slept", names == ["SUSPEND", "WAKEUP"], names)
        self.end(13)
        self.down(0, 16000, 8000)
        self.up(0)
        try:
            self.end(14)
        except OSError:
            pass                                        # boot_test.sh ends QEMU at the last line


def main():
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock, vnc = os.path.join(tmp, "qmp"), os.path.join(tmp, "vnc")
    for path in (LOG, TRACE):
        open(path, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, QEMU_GATE_VNC=vnc, QEMU_GATE_TRACE=TRACE,
               QEMU_TOUCH="1", SERIAL_LOG=LOG, KEEP_SERIAL="1")
    run = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
    g, fail = None, 0
    try:
        while run.poll() is None and not os.path.exists(sock):
            time.sleep(0.1)
        g = Gestures(Qmp(sock), vnc, run)
        g.play()
        fail = g.fail
    except (OSError, RuntimeError, ValueError) as e:
        print("[touch] FAIL - %s" % e, flush=True)
        fail = 1
    rc = run.wait()
    for left in (sock, vnc):
        if os.path.exists(left):
            os.unlink(left)
    os.rmdir(tmp)
    if rc or fail:
        sys.exit(rc or 1)
    print("[touch] PASS")


if __name__ == "__main__":
    main()
