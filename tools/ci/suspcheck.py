#!/usr/bin/env python3
"""DDR-1243: run one boot of user/suspendtest.c. Usage: suspcheck.py <image>

QEMU's own SUSPEND and WAKEUP events say whether the machine really slept. This
also compares the screen before and after, moves the pointer, presses a key, and
wakes the machine from the sleep without an alarm. boot_test.sh judges the
program's lines from EXTRA_SENTINEL."""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

from dispcheck import H, W, Qmp, compare, paint

LOG, SHOT = "build/gatelogs/smoke-suspend-serial.log", "build/gatelogs/suspend.ppm"


def stamp(e):
    return e["timestamp"]["seconds"] + e["timestamp"]["microseconds"] / 1e6


class Check:
    def __init__(self, qmp):
        self.qmp, self.fail, self.woken = qmp, 0, False
        self.want = bytearray(W * H * 3)
        paint(self.want, 0, 0, W, H, 1)

    def say(self, what, err):
        print("[suspend] %s: %s" % (what, "FAIL - " + err if err else "ok"), flush=True)
        self.fail |= bool(err)

    def events(self, name):
        return [stamp(e) for e in self.qmp.events if e["event"] == name]

    def look(self, text):
        """While the machine sleeps without an alarm, wake it."""
        self.qmp.cmd("query-status")
        if (not self.woken and b"PRADYOS_SUS_NOALARM" in text
                and len(self.events("SUSPEND")) == 2 and len(self.events("WAKEUP")) == 1):
            time.sleep(1)
            self.qmp.cmd("system_wakeup")
            self.woken = True

    def silent(self):
        """The kernel writes a line at least every five seconds that it runs."""
        for name in ("SUSPEND", "WAKEUP"):
            print("[suspend] %s at %s" % (name, ["%.3f" % t for t in self.events(name)]))
        print("[suspend] silent at %.3f, %s" % (time.time(), self.qmp.cmd("query-status")))
        for _ in range(3):
            print(self.qmp.cmd("human-monitor-command", **{"command-line": "info registers -a"}))
            time.sleep(0.2)
        sys.stdout.flush()

    def shot(self, n, text):
        self.qmp.cmd("screendump", filename=os.path.abspath(SHOT), device="gpu0", head=0)
        err = compare(bytes(self.want), SHOT)
        if err:
            shutil.copy(SHOT, "build/gatelogs/suspend-%d.ppm" % n)
        self.say("S7 picture %d" % n, err)
        down, up = self.events("SUSPEND"), self.events("WAKEUP")
        if n == 2:
            ok = len(down) == len(up) == 1 and 2 <= up[0] - down[0] <= 6
            self.say("S1 QEMU's events", None if ok else "down %s, up %s" % (down, up))
            self.qmp.cmd("input-send-event", events=[
                {"type": "abs", "data": {"axis": "x", "value": 8000}},
                {"type": "abs", "data": {"axis": "y", "value": 20000}}])
            self.qmp.cmd("send-key", keys=[{"type": "qcode", "data": "q"}])
            time.sleep(0.5)
        if n == 3:
            said = int(re.search(rb"PRADYOS_SUS_SLEEPS n=(\d+) \.", text)[1])
            self.say("S9 as many sleeps as QEMU saw",
                     None if len(down) == len(up) == said else
                     "%d said, %d down, %d up" % (said, len(down), len(up)))
            late = self.qmp.cmd("human-monitor-command", **{"command-line": "xp /1bx 0x10010"})
            late = int(late.split()[1], 16)
            self.say("S13 no CPU ran what lay at 0x10000", "%d times" % late if late else None)
        self.qmp.click()


def main():
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock = os.path.join(tmp, "qmp")
    open(LOG, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, SERIAL_LOG=LOG, KEEP_SERIAL="1")
    boot = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
    check, seen, fail, size, since = None, [], 0, 0, time.time()
    try:
        while boot.poll() is None and not os.path.exists(sock):
            time.sleep(0.2)
        while boot.poll() is None:
            check = check or Check(Qmp(sock))
            with open(LOG, "rb") as f:
                text = f.read()
            if len(text) != size:
                size, since = len(text), time.time()
            elif since and time.time() > since + 40:
                check.silent()
                since = 0                       # once
            check.look(text)
            for n in [int(n) for n in re.findall(rb"PRADYOS_SUS_SHOT n=(\d+) \.", text)][len(seen):]:
                seen.append(n)
                check.shot(n, text)
            time.sleep(0.1)
    except (OSError, RuntimeError, ValueError) as e:
        if seen != [1, 2, 3]:                   # else QEMU has ended, as it should
            print("[suspend] FAIL - %s" % e, flush=True)
            fail = 1
    rc = boot.wait()
    if os.path.exists(sock):
        os.unlink(sock)
    os.rmdir(tmp)
    if seen != [1, 2, 3]:
        print("[suspend] FAIL - screenshots %s" % seen)
        fail = 1
    if rc or fail or check.fail:
        sys.exit(rc or 1)
    print("[suspend] PASS")


main()
