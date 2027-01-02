#!/usr/bin/env python3
"""DDR-1243: run one boot of user/suspendtest.c. Usage: suspcheck.py <image> [usb]

QEMU's own SUSPEND and WAKEUP events say whether the machine really slept. This
also compares the screen before and after, moves the pointer, presses a key, and
wakes the machine from the sleep without an alarm. boot_test.sh judges the
program's lines from EXTRA_SENTINEL.

With `usb` (section 10.4) it exchanges a USB stick while the machine sleeps, holds
a key during a sleep, and types and moves the mouse after it."""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

from dispcheck import H, W, Qmp, compare, paint

LOG, SHOT = "build/gatelogs/smoke-suspend-serial.log", "build/gatelogs/suspend.ppm"
STICKS, STICK = [os.path.abspath("build/gatelogs/stick%d.img" % n) for n in range(3)], 1 << 20


def stamp(e):
    return e["timestamp"]["seconds"] + e["timestamp"]["microseconds"] / 1e6


def usb_devices():
    """Sticks 0 and 1 are there, 2 waits. A hub has the keyboard and the mouse."""
    args = []
    for n, path in enumerate(STICKS):
        with open(path, "wb") as f:
            f.truncate(STICK)
        args.append("-drive if=none,id=d%d,format=raw,file=%s" % (n, path))
    for n in range(2):
        args.append("-device usb-storage,bus=xhci.0,port=%d,drive=d%d,serial=S%d,id=stick%d" % (n + 1, n, n, n))
    return " ".join(args + ["-device usb-hub,bus=xhci.0,port=3", "-device usb-kbd,bus=xhci.0,port=3.1",
                            "-device usb-mouse,bus=xhci.0,port=3.2"])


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

    def ended(self, text):
        said = int(re.search(rb"PRADYOS_SUS_SLEEPS n=(\d+) \.", text)[1])
        down, up = self.events("SUSPEND"), self.events("WAKEUP")
        self.say("as many sleeps as QEMU saw", None if len(down) == len(up) == said else
                 "%d said, %d down, %d up" % (said, len(down), len(up)))
        late = self.qmp.cmd("human-monitor-command", **{"command-line": "xp /1bx 0x10010"})
        late = int(late.split()[1], 16)
        self.say("S13 no CPU ran what lay at 0x10000", "%d times" % late if late else None)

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
            self.ended(text)
        self.qmp.click()


class UsbCheck(Check):
    def __init__(self, qmp):
        super().__init__(qmp)
        self.steps = [(b"SUS_SWAP .", self.swap), (b"PRADYOS_SUS_HOLD .", self.hold),
                      (b"PRADYOS_SUS_PRESS .", self.press), (b"PRADYOS_SUS_SLEEPS n=7 .", self.ended)]

    def look(self, text):
        self.qmp.cmd("query-status")
        if self.steps and self.steps[0][0] in text:
            step = self.steps.pop(0)
            # Out of the list first: QEMU ends at the last wanted line, which can
            # come while the last mouse moves are still being sent.
            if step[1](text) is False:
                self.steps.insert(0, step)

    def swap(self, _):
        if len(self.events("SUSPEND")) != 6:
            return False                        # the machine is not asleep yet
        self.qmp.cmd("device_del", id="stick0")
        while not self.events("DEVICE_DELETED"):
            self.qmp.cmd("query-status")
            time.sleep(0.1)
        self.qmp.cmd("device_add", driver="usb-storage", bus="xhci.0", port="1", drive="d2",
                     serial="S2", id="stick2")
        self.qmp.cmd("system_wakeup")

    def key(self, name, down):
        self.qmp.cmd("input-send-event", events=[
            {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": name}}}])

    def hold(self, _):
        self.key("a", True)

    def press(self, _):
        self.key("a", False)
        self.key("b", True)
        time.sleep(0.2)
        self.key("b", False)
        for _ in range(5):
            self.qmp.cmd("input-send-event", events=[
                {"type": "rel", "data": {"axis": axis, "value": 9}} for axis in ("x", "y")])
            time.sleep(0.05)

    def exchanged(self):
        """The machine never wrote to the stick that it did not know."""
        with open(STICKS[2], "rb") as f:
            self.say("U2 the new stick is unchanged", None if f.read() == bytes(STICK) else "it is not")


def main():
    usb = sys.argv[2:] == ["usb"]
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock = os.path.join(tmp, "qmp")
    open(LOG, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, SERIAL_LOG=LOG, KEEP_SERIAL="1")
    if usb:
        env["QEMU_USB"] = usb_devices()
    shots = [] if usb else [1, 2, 3]
    boot = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
    check, seen, fail, size, since = None, [], 0, 0, time.time()
    try:
        while boot.poll() is None and not os.path.exists(sock):
            time.sleep(0.2)
        while boot.poll() is None:
            check = check or (UsbCheck if usb else Check)(Qmp(sock))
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
        if seen != shots or usb and (not check or len(check.steps) > 1):
            # else QEMU has ended, as it should
            print("[suspend] FAIL - %s" % e, flush=True)
            fail = 1
    rc = boot.wait()
    if os.path.exists(sock):
        os.unlink(sock)
    os.rmdir(tmp)
    if seen != shots:
        print("[suspend] FAIL - screenshots %s" % seen)
        fail = 1
    if usb and check:
        check.exchanged()
    if rc or fail or check.fail:
        sys.exit(rc or 1)
    print("[suspend] PASS")


main()
