#!/usr/bin/env python3
"""DDR-1245 P3: type on the compositor's keyboard on the screen. Usage: screenkeyscheck.py <image>

The witness for a key is the test window BETA, which has the focus and prints what it
gets, or the terminal. The table below is this file's own; from the compositor's lines
it takes only where the sign and the panel are."""
import os
import re
import subprocess
import sys
import tempfile
import time

from dispcheck import Desktop, Qmp, asks_size, ppm
from touchcheck import Gestures

LOG = "build/gatelogs/smoke-screenkeys-serial.log"
SHOT = "build/gatelogs/screenkeys.ppm"
BACK, CELL = b"\x20\x20\x28", b"\x58\x58\x60"
HELPS = ["Sticky", "Slow", "Bounce", "Mouse"]
ROWS = [
    [(k, 12) for k in HELPS] + [("Hide", 12)],
    [(k, 4) for k in "`1234567890-="] + [("\b", 8)],
    [("\t", 6)] + [(k, 4) for k in "qwertyuiop[]"] + [("\\", 6)],
    [("\x1b", 7)] + [(k, 4) for k in "asdfghjkl;'"] + [("\n", 9)],
    [("Shift", 9)] + [(k, 4) for k in "zxcvbnm,./"] + [("Up", 4), ("Del", 7)],
    [("Ctrl", 6), ("Super", 6), ("Alt", 6), (" ", 30), ("Left", 4), ("Down", 4), ("Right", 4)],
]
LOW, UP = "`1234567890-=[]\\;',./", "~!@#$%^&*()_+{}|:\"<>?"


class Finger(Gestures):
    def __init__(self, qmp):
        self.qmp, self.number = qmp, 0


class Panel(Desktop):
    def say(self, arm):
        print("[screenkeys] %s ok" % arm, flush=True)

    def where(self, since=0):
        """The newest places of the sign and the panel."""
        at = re.findall(r"PRADYOS_OSK sign=(\d+),(\d+),(\d+),(\d+) panel=(\d+),(\d+),(\d+),(\d+) \.",
                        self.text()[since:])
        n = list(map(int, at[-1])) if at else []
        return n[:4], n[4:]

    def opened(self, want, since=0):
        self.until(lambda: None if self.where(since)[1] == list(want) else
                   "the panel is at %s, not %s" % (self.where(since)[1], want))
        self.panel = want

    def cells(self):
        px, py, pw, _ = self.panel
        for r, row in enumerate(ROWS):
            u = 0
            for name, n in row:
                yield name, px + u * pw // 60, py + 40 * r, px + (u + n) * pw // 60, py + 40 * r + 40
                u += n

    def point(self, x, y):
        return x * 32767 // (self.size[0] - 1), y * 32767 // (self.size[1] - 1)

    def middle(self, name):
        return next(self.point((a + c) // 2, (b + d) // 2) for n, a, b, c, d in self.cells() if n == name)

    def button(self, down):
        """The compositor must have seen it before the next: it reads a state, not a queue."""
        since = len(self.text())
        self.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"button": "left", "down": down}}])
        self.wait("PRADYOS_BTN_STATE buttons=%d " % down, since)

    def go(self, at):
        self.qmp.cmd("input-send-event", events=[
            {"type": "abs", "data": {"axis": "x", "value": at[0]}},
            {"type": "abs", "data": {"axis": "y", "value": at[1]}}])
        time.sleep(0.05)

    def click(self, at):
        self.go(at)
        self.button(True)
        self.button(False)

    def tap(self, *names):
        for n in names:
            self.click(self.middle(n))

    def press(self, *keys, hold=0.05):          # on the PS/2 keyboard
        for k in keys:
            for down in (True, False):
                self.qmp.cmd("input-send-event", events=[
                    {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": k}}}])
                time.sleep(hold)

    def typed(self, since, want, wid=1):
        """What the window got after position `since` must be exactly this."""
        def got():
            return "".join(chr(int(c)) for c in re.findall(
                r"PRADYOS_FOCUS_KEY id=%d ch=(?s:.) code=(\d+)" % wid, self.text()[since:]))
        self.until(lambda: None if len(got()) >= len(want) else "the window got %r, not %r" % (got(), want))
        if got() != want:
            raise RuntimeError("the window got %r, not %r" % (got(), want))

    def accents(self):
        """The mode's four, one for each part of the day: the machine's clock chooses."""
        with open("user/theme_palette.h") as f:
            rows = re.findall(r"^    \{ (\{0x.*\}) \},", f.read(), re.M)
        return [bytes(int(c, 16) for c in rgb.split(","))
                for rgb in re.findall(r"\{(0x[^}]*)\}", rows[self.sovereign])]

    def picture(self):
        size, pic = self.shot()
        if size != self.size:
            raise RuntimeError("the picture is %s, not %s" % (size, self.size))
        return lambda x, y: pic[(y * size[0] + x) * 3:][:3]

    def shot(self):
        self.qmp.cmd("screendump", filename=os.path.abspath(SHOT), device="gpu0", head=0)
        return ppm(SHOT)

    def shows(self, *on):
        """Is the panel there, whole, and are just these cells in the accent's color?"""
        def look():
            at, seen = self.picture(), self.accents()
            for name, a, b, c, d in self.cells():
                want = CELL
                if name in on:
                    want = at(a + 3, b + 3)
                    if want not in seen:
                        return "%r is %s, not lit" % (name, want.hex())
                    seen = [want]               # all in the same color
                for x, y in ((a + 3, b + 3), (c - 4, b + 3), (a + 3, d - 4), (c - 4, d - 4)):
                    if at(x, y) != want:
                        return "%r is %s at %d,%d, not %s" % (name, at(x, y).hex(), x, y, want.hex())
                if at(a, b + 20) != BACK or at(a + 5, b) != BACK:
                    return "no gap before or above %r" % name
        self.until(look)

    def gone(self):
        def look():
            at = self.picture()
            if all(at(a + 3, b + 3) == CELL for _, a, b, c, d in self.cells()):
                return "the panel is still there"
        self.until(look)

    def sign(self, want):
        self.until(lambda: None if self.where()[0] == list(want) else
                   "the sign is at %s, not %s" % (self.where()[0], want))
        x, y, w, h = want

        def look():
            at = self.picture()
            if any(at(*p) != BACK for p in ((x, y), (x + w - 1, y), (x, y + h - 1), (x + w - 1, y + h - 1))):
                return "no sign at %s" % (want,)
        self.until(look)
        return self.point(x + w // 2, y + h // 2)

    def boxes(self, *want):
        """Each of the four in the bar: 0 nothing, 1 a frame, 2 filled."""
        x, y, _, h = self.where()[0]

        def look():
            at, seen = self.picture(), []
            for m in range(4):
                bx, by = x - 84 + 20 * m, y + h // 2 - 9
                out = [at(bx, by), at(bx + 17, by), at(bx, by + 17), at(bx + 17, by + 17)]
                full = at(bx + 3, by + 3)
                lit = out[0] in self.accents() and out == out[:1] * 4
                seen.append(0 if not lit else 2 if full == out[0] else 1)
            if seen != list(want):
                return "the bar shows %s, not %s" % (seen, list(want))
        self.until(look)

    def here(self):
        return len(self.text())

    def run(self):
        w, h = self.size = (1280, 800)
        self.sovereign = True
        whole = (0, h - 240, w, 240)
        self.wait("PRADYOS_INPUT_READY")
        self.wait("PRADYOS_WM_GONE id=2 title=GAMMA")
        sign = self.sign((w - 210, 24, 44, 40))
        self.panel = whole
        self.gone()
        self.click(sign)
        self.opened(whole)
        self.shows()
        self.say("O1")

        # user/inputtest.c is there on every boot, waits for one key and ends.
        taps = []
        self.wait("PRADYOS_INPUT_OK =", tries=3, act=lambda: taps.append(self.tap("=")))
        self.typed(0, "=" * len(taps))          # the window gets them too
        at, want = self.here(), "".join(k for row in ROWS for k, _ in row if len(k) == 1)
        self.tap(*want)
        self.typed(at, want)
        at, want = self.here(), "".join(k for row in ROWS for k, _ in row if len(k) == 1 and k > " ")
        want = want.replace("\x1b", "")
        for k in want:
            self.tap("Shift", k)
        self.typed(at, "".join(UP[LOW.index(k)] if k in LOW else k.upper() for k in want))
        self.say("O2")

        at = self.here()
        self.tap("Shift")
        self.shows("Shift")
        self.tap("a")
        self.shows()
        self.typed(at, "A")
        self.press("c")
        self.typed(at, "Ac")
        self.tap("d")
        self.typed(at, "Acd")
        self.say("O3")

        at = self.here()
        self.tap("Shift", "Shift", "a")
        self.typed(at, "a")
        self.shows()
        self.say("O4")

        at = self.here()
        self.tap("Sticky")
        self.shows("Sticky")
        self.press("shift")
        self.shows("Sticky", "Shift")
        self.tap("b")
        self.typed(at, "B")
        self.tap("Slow")
        self.shows("Sticky", "Slow")
        self.press("x", hold=0.1)
        self.tap("y")
        self.typed(at, "By")
        self.tap("Slow", "Bounce")
        self.shows("Sticky", "Bounce")
        self.press("x", "x", hold=0.02)
        self.typed(at, "Byx")
        self.tap("y")
        self.typed(at, "Byxy")
        self.tap("Bounce", "Mouse")
        self.shows("Sticky", "Mouse")
        self.go(self.point(700, 300))
        at = self.here()
        self.press("kp_5")
        self.wait("PRADYOS_MOUSE_OK (699|700) (299|300)\\s", at)
        self.tap("Mouse", "Sticky")
        self.shows()
        self.say("O6")

        self.tap("Hide")
        self.gone()
        key = self.middle("g")

        def drag():
            old, box = self.spot("BETA", "dg"), self.spot("BETA", "close")
            self.go(old)
            self.button(True)
            self.go((old[0] + key[0] - box[0], old[1] + key[1] - box[1]))
            time.sleep(0.5)
            self.button(False)
        at = self.here()
        self.wait(r"PRADYOS_DRAG id=1 ", at, 3, drag)
        time.sleep(1)
        box = self.spot("BETA", "close")
        if max(abs(box[k] - key[k]) for k in (0, 1)) > 130:         # 3 to 5 pixels
            raise RuntimeError("the close box is at %s, not %s" % (box, key))
        self.click(sign)
        self.opened(whole)
        self.shows()
        at = self.here()
        self.tap("g", "h")
        self.typed(at, "gh")
        if "PRADYOS_WM_CLOSE" in self.text()[at:]:
            raise RuntimeError("the window under the panel got the tap")
        self.say("O7")

        at = self.here()
        finger = Finger(self.qmp)
        finger.down(0, *self.middle("j"))
        finger.up(0)
        self.typed(at, "j")
        self.say("O8")

        self.tap("Sticky")
        self.shows("Sticky")
        self.tap("Hide")
        self.gone()
        self.boxes(0, 0, 0, 0)
        for state in (1, 2, 0):
            self.press("shift")
            self.boxes(state, 0, 0, 0)
        self.press("ctrl")
        self.boxes(0, 1, 0, 0)
        self.press("ctrl", "ctrl")
        self.boxes(0, 0, 0, 0)
        self.say("O9")

        at = self.here()
        self.click(self.point(w - 40, h - 60))
        self.wait(r"PRADYOS_MOUSE_OK 12(39|40) 7(39|40)\s", at)
        self.say("O10")

        self.click(sign)
        self.opened(whole)
        self.tap("Sticky")
        self.shows()
        at = self.here()
        self.tap("Super", "m", "\n")
        self.wait("PRADYOS_COMPOSITOR_MODE MANUAL", at)
        self.sovereign = False
        self.shows()
        self.tap("Hide")
        self.gone()
        self.click(self.sign((w - 60, h - 28, 60, 28)))
        self.opened(whole)
        self.shows()
        at = self.here()
        self.tap("y")
        self.typed(at, "y")
        self.tap("Super", "m", "\n")
        self.wait("PRADYOS_COMPOSITOR_MODE SOVEREIGN", at)
        self.sovereign = True
        self.say("O12")

        at = self.here()
        self.keep.append(asks_size(self.vnc[0], 800, 600))
        self.wait("PRADYOS_DESK w=800 h=600 ", at)
        w, h = self.size = (800, 600)
        self.opened((0, 360, 800, 240), at)
        self.shows()
        self.tap("y")
        self.typed(at, "y")
        self.say("O11")

        self.tap("Ctrl", "Alt")
        self.shows("Ctrl", "Alt")
        try:
            self.tap("t")
        except (OSError, RuntimeError):
            pass                                # boot_test.sh ends QEMU at the terminal's line
        self.wait("PRADYOS_TERM_CHORD mods=6 spawn=1", at)
        self.say("O5")


def main():
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock, vnc = os.path.join(tmp, "qmp"), os.path.join(tmp, "vnc")
    open(LOG, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, QEMU_GATE_VNC=vnc, QEMU_GATE_TRACE="/dev/null",
               SERIAL_LOG=LOG, KEEP_SERIAL="1")
    boot = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
    fail = 1
    try:
        while boot.poll() is None and not (os.path.exists(sock) and os.path.exists(vnc)):
            time.sleep(0.2)
        panel = Panel(Qmp(sock), [vnc], LOG, boot)
        panel.run()
        fail = 0
    except (OSError, RuntimeError, ValueError, IndexError) as e:
        print("[screenkeys] FAIL - %s" % e, flush=True)
        try:
            panel.qmp.cmd("quit")               # do not wait for the timeout
        except (NameError, OSError, ValueError):
            pass
    rc = boot.wait()
    for left in (sock, vnc):
        if os.path.exists(left):
            os.unlink(left)
    os.rmdir(tmp)
    if rc or fail:
        sys.exit(rc or 1)
    print("[screenkeys] PASS")


if __name__ == "__main__":
    main()
