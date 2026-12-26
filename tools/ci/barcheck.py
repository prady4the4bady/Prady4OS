#!/usr/bin/env python3
"""DDR-1251 P2: the windows' tiles, in the picture and under the mouse.
Usage: barcheck.py <image>

ALPHA (0) and BETA (1) are the windows of user/surfacetest.c."""
import re
import time

from panelcheck import H, W, Graphs, main, pixel

BAR, TILE, DIM = b"\x24\x20\x20", b"\x40\x3A\x3A", b"\x30\x2C\x2C"


class Bar(Graphs):
    name = "taskbar"

    def big(self, since, wid):
        m = self.wait(r"PRADYOS_WM_BIG id=%d x=(\d+) y=(\d+) w=(\d+) h=(\d+) ms=(\d+) \." % wid, since)
        *box, ms = map(int, m.groups())
        return tuple(box), ms

    def glass(self, pic, x, y, w, h):
        """Is there a whole frame in the accent's color?"""
        lit = self.accents()
        c = pixel(pic, x + w - 1, y + h - 1)
        if c not in lit:
            return "%s at the corner %d,%d" % (c.hex(), x + w - 1, y + h - 1)
        bad = [p for p in [(k, j) for k in range(x, x + w) for j in (y, y + h - 1)] +
               [(k, j) for k in (x, x + w - 1) for j in range(y, y + h)] if pixel(pic, *p) != c]
        if bad:
            return "the frame of %d,%d %d x %d is open at %s" % (x, y, w, h, bad[0])
        if y + h < H and pixel(pic, x + w - 1, y + h) == c or pixel(pic, x + w - 1, y - 1) == c:
            return "the frame at %d,%d goes on" % (x, y)

    def said(self, since, wid, title, state):
        """The tile's middle, for the tablet."""
        m = self.wait(r"PRADYOS_WM_BAR n=2 id=%d title=%s is=%s tile=(\d+),(\d+)\s" % (wid, title, state), since)
        return tuple(map(int, m.groups()))

    def manual(self, alpha, beta):
        """The bar with the two tiles; what each is."""
        pic, top = self.shot(), H - 23
        for k, state in enumerate((alpha, beta)):
            x, want = 88 + 100 * k, DIM if state == "hidden" else TILE
            row = {pixel(pic, x + d, top) for d in range(96)}
            if row != {want}:
                return "tile %d begins with %s, not %s" % (k, sorted(c.hex() for c in row), want.hex())
            if not any(pixel(pic, x + d, y) != want for d in range(8, 40) for y in range(top + 5, top + 14)):
                return "tile %d has no name" % k
            line = {pixel(pic, x + d, H - 7) for d in range(2, 94)}
            if (line <= set(self.accents()) and len(line) == 1) != (state == "front"):
                return "tile %d has %s under its name" % (k, sorted(c.hex() for c in line))
        rest = {pixel(pic, x, y) for x in range(284, 384) for y in range(top, top + 18)}
        if rest != {BAR}:
            return "the rest of the bar is %s" % sorted(c.hex() for c in rest)[:4]
        start = {pixel(pic, x, top) for x in range(6, 78)}
        if len(start) != 1 or not start <= set(self.accents()):
            return "the start button is %s" % sorted(c.hex() for c in start)[:4]

    def hide(self, title, wid):
        at = len(self.text())
        self.click(self.spot(title, "min"))
        self.wait("PRADYOS_WM_MIN id=%d\\s" % wid, at)
        return at

    def run(self):
        self.size, self.sovereign = (W, H), 1
        away = self.point(640, 400)
        self.wait("PRADYOS_INPUT_READY")
        self.wait("PRADYOS_WM_GONE id=2 title=GAMMA")
        time.sleep(26)                          # the first agent's graphs run out
        self.hide("ALPHA", 0)
        at = self.hide("BETA", 1)
        tiles = [tuple(map(int, self.wait(r"PRADYOS_WM_DOCK n=2 id=%d title=%s tile=(\d+),(\d+)\s" % t, at).groups()))
                 for t in ((0, "ALPHA"), (1, "BETA"))]
        self.go(away)
        time.sleep(2)
        before = self.shot()

        at = len(self.text())
        self.go(tiles[0])
        box, ms = self.big(at, 0)

        def first():
            pic = self.shot()
            if box != (8, 756, 144, 36):
                return "it says %s" % (box,)
            return self.glass(pic, *box) or self.glass(pic, 156, 762, 120, 30)
        self.until(first)
        self.say("T1")
        self.go(away)
        self.until(lambda: None if self.shot() == before else "T2: the picture is not as it was")
        self.say("T2")
        if not 160 <= ms <= 2000:
            raise RuntimeError("T3: %d ms" % ms)
        self.say("T3")

        at = len(self.text())
        self.go(tiles[0])
        self.big(at, 0)
        at = len(self.text())
        self.go(self.point(112, 780))
        box, _ = self.big(at, 1)
        if box != (96, 756, 144, 36):
            raise RuntimeError("T4: it says %s" % (box,))
        self.click(self.point(112, 780))
        self.wait(r"PRADYOS_WM_UNMIN id=1\s", at)
        self.wait(r"PRADYOS_WM_DOCK n=1 id=0 title=ALPHA ", at)
        self.go(away)
        self.say("T4")

        at = len(self.text())
        self.sovereign = 0
        self.press_all("meta_l", "m")
        self.press_all("ret")
        self.wait("PRADYOS_COMPOSITOR_MODE MANUAL", at)
        tiles = [self.said(at, 0, "ALPHA", "hidden"), self.said(at, 1, "BETA", "front")]
        self.until(lambda: self.manual("hidden", "front"))
        self.say("T5")

        def tap(k, line, alpha, beta):
            at = len(self.text())
            self.click(tiles[k])
            self.wait(line + r"\s", at)
            self.go(away)
            self.until(lambda: self.manual(alpha, beta))
        tap(1, "PRADYOS_WM_MIN id=1", "hidden", "hidden")
        tap(1, "PRADYOS_WM_UNMIN id=1", "hidden", "front")
        tap(0, "PRADYOS_WM_UNMIN id=0", "front", "shown")
        tap(1, "PRADYOS_WM_FRONT id=1", "shown", "front")
        self.say("T6")

        at = len(self.text())
        self.go(tiles[0])
        box, _ = self.big(at, 0)

        def grown():
            pic = self.shot()
            if box != (88, H - 32, 144, 27):
                return "it says %s" % (box,)
            row = {pixel(pic, x, H - 32) for x in range(88, 232)}
            if row != {TILE} or pixel(pic, 232, H - 32) == TILE or pixel(pic, 88, H - 33) == TILE:
                return "the upper line is %s" % sorted(c.hex() for c in row)
        self.until(grown)
        self.say("T7")
        self.end()


if __name__ == "__main__":
    main(Bar, "mode=sovereign\ntask=test\nslot=0\n")
