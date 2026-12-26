#!/usr/bin/env python3
"""DDR-1248: the desktop's shortcuts and their questions. Usage: shortcheck.py <image>

Keys go in through QEMU. The witnesses are the test window BETA, which has the focus and
prints each character that it gets, the picture, and QEMU's own suspend events."""
import os
import re
import subprocess
import sys
import tempfile
import time

from dispcheck import Qmp
from screenkeyscheck import BACK, Panel

LOG = "build/gatelogs/smoke-shortcuts-serial.log"
ACTS = "PRADYOS_(COMPOSITOR_(EXIT|POWEROFF|REBOOT|SLEEP|MODE)|MODE_CONFIRM|ASK|WM_RESTORE|CADENCE_TEST)"
BOX = (460, 230, 360, 72)
BETA = ((190, 190), b"\x40\x40\xE0")            # a place in the window, and its color


class Short(Panel):
    def say(self, arm):
        print("[shortcuts] %s ok" % arm, flush=True)

    def keys(self, *edges):
        """All at once: "+k" down, "-k" up, "k" both."""
        out = []
        for e in edges:
            name = e.lstrip("+-")
            for down in [e[0] == "+"] if e != name else [True, False]:
                out.append({"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": name}}})
        self.qmp.cmd("input-send-event", events=out)

    def chord(self, key):
        self.keys("+meta_l", key, "-meta_l")

    def asks(self, since, what):
        self.wait(r"PRADYOS_ASK what=%s box=%d,%d,%d,%d \." % ((what,) + BOX), since)

    def ends(self, since, what, how):
        self.wait(r"PRADYOS_ASK_END what=%s answer=%s \." % (what, how), since)

    def box(self, there):
        x, y, w, h = BOX

        def look():
            at, lit = self.picture(), self.accents()
            frame = {at(*p) for p in ((x, y), (x + w - 1, y), (x, y + h - 1), (x + w - 1, y + h - 1), (x + 1, y + 1))}
            inside = {at(*p) for p in ((x + 2, y + 2), (x + w - 3, y + 2), (x + 2, y + h - 3), (x + w - 3, y + h - 3))}
            if not there:
                return "the box is still there" if inside == {BACK} else None
            if len(frame) != 1 or not frame <= set(lit) or inside != {BACK}:
                return "no box: frame %s, inside %s" % (frame, inside)
            for top in (y + 10, y + 36):        # two lines
                n = sum(min(at(px, py)) > 0x90 for py in range(top, top + 24) for px in range(x + 4, x + w - 4))
                if n < 100:
                    return "%d bright pixels from line %d" % (n, top)
        self.until(look)

    def window(self):
        self.until(lambda: None if self.picture()(*BETA[0]) == BETA[1] else
                   "at %s is %s, not the window" % (BETA[0], self.picture()(*BETA[0]).hex()))

    def suspends(self):
        self.qmp.cmd("query-status")
        return sum(e.get("event") == "SUSPEND" for e in self.qmp.events)

    def run(self):
        self.size, self.sovereign = (1280, 800), True
        self.wait("PRADYOS_INPUT_READY")
        self.wait("PRADYOS_WM_GONE id=2 title=GAMMA")
        # user/inputtest.c is there on every boot, waits for one key and ends.
        sent = []
        self.wait("PRADYOS_INPUT_OK a", tries=3, act=lambda: sent.append(self.press("a")))
        self.typed(0, "a" * len(sent))
        self.window()

        at, text = self.here(), "smqpzbrkacdefghijlnotuvwxy"
        self.press(*text)
        self.typed(at, text)
        self.keys("+shift", "q", "p", "-shift")
        self.typed(at, text + "QP")
        acts = re.search(ACTS + ".*", self.text()[at:])
        if acts:
            raise RuntimeError("the desktop took a letter: %s" % acts.group())
        self.say("C1")

        at = self.here()
        self.chord("q")
        self.asks(at, "exit")
        self.box(True)
        self.press("esc")
        self.ends(at, "exit", "esc")
        self.box(False)
        self.window()
        self.press("g")
        self.typed(at, "g")
        self.say("C2")

        for name in ("MANUAL", "SOVEREIGN"):
            at = self.here()
            self.chord("m")
            self.asks(at, "mode")
            self.press("ret")
            self.wait("PRADYOS_COMPOSITOR_MODE %s" % name, at)
            self.sovereign = name == "SOVEREIGN"
            self.box(False)
            self.window()
            self.press("n")
            self.typed(at, "n")
        self.say("C3")

        at = self.here()
        self.chord("p")
        self.asks(at, "poweroff")
        self.press("x")
        self.ends(at, "poweroff", "key")
        self.press("y")
        self.typed(at, "y")
        at = self.here()
        self.chord("p")
        self.asks(at, "poweroff")
        self.chord("q")
        self.ends(at, "poweroff", "key")
        self.asks(at, "exit")
        self.press("esc")
        self.ends(at, "exit", "esc")
        self.say("C4")

        at = self.here()
        self.chord("b")
        self.asks(at, "reboot")
        since = time.time()
        self.box(True)
        self.ends(at, "reboot", "expired")
        took = time.time() - since
        if not 9 <= took <= 30:
            raise RuntimeError("the question closed after %.1f s" % took)
        self.box(False)
        self.press("ret", "g")
        self.typed(at, "\ng")
        self.say("C5")

        at = self.here()                        # while it repaints, the rest arrives
        self.keys("+meta_l", "r", "-meta_l", "+alt", "tab", "-alt", "w")
        self.wait("PRADYOS_WM_CYCLE id=0", at)
        self.typed(at, "w", 0)
        self.typed(at, "")
        self.say("C6")
        self.keys("+alt", "tab", "-alt")
        self.wait("PRADYOS_WM_CYCLE id=1", at)

        at = self.here()
        self.keys("+meta_l", "z", "z", "-meta_l")
        self.wait("PRADYOS_COMPOSITOR_SLEEP", at)
        end = time.time() + 30
        while not self.suspends():
            if time.time() > end:
                raise RuntimeError("the machine does not sleep")
            time.sleep(0.2)
        time.sleep(2)
        self.qmp.cmd("system_wakeup")
        self.wait("PRADYOS_COMPOSITOR_WOKE r=0", at)
        self.press("o")
        self.typed(at, "o")
        self.window()
        time.sleep(3)
        n = self.suspends()
        if n != 1:
            raise RuntimeError("the machine slept %d times" % n)
        self.say("C8")

        for want in (1, 2):
            at = self.here() if want == 1 else at
            self.keys("+meta_l", "+k", "+k", "+k", "+k", "+k", "-k", "-meta_l")
            now = self.here()
            self.press("u")
            self.typed(now, "u")
            n = self.text()[at:].count("PRADYOS_CADENCE_TEST")
            if n != want:
                raise RuntimeError("a held key acted %d times, not %d" % (n, want))
        self.say("C7")

        at = self.here()
        self.chord("q")
        self.asks(at, "exit")
        try:
            self.press("ret")
        except (OSError, RuntimeError):
            pass                                # boot_test.sh ends QEMU at the desktop's last line
        self.wait("PRADYOS_COMPOSITOR_EXIT", at)
        self.say("C9")


def main():
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock = os.path.join(tmp, "qmp")
    open(LOG, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, SERIAL_LOG=LOG, KEEP_SERIAL="1")
    boot = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
    check, fail = None, 1
    try:
        while boot.poll() is None and not os.path.exists(sock):
            time.sleep(0.2)
        check = Short(Qmp(sock), [], LOG, boot)
        check.run()
        fail = 0
    except (OSError, RuntimeError, ValueError, IndexError) as e:
        print("[shortcuts] FAIL - %s" % e, flush=True)
        try:
            check.qmp.cmd("quit")               # do not wait for the timeout
        except (AttributeError, OSError, ValueError):
            pass
    rc = boot.wait()
    if os.path.exists(sock):
        os.unlink(sock)
    os.rmdir(tmp)
    if rc or fail:
        sys.exit(rc or 1)
    print("[shortcuts] PASS")


if __name__ == "__main__":
    main()
