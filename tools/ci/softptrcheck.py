#!/usr/bin/env python3
"""DDR-1252: the arrow that the compositor paints on a framebuffer without a GPU.
Usage: softptrcheck.py <QMP socket> <log> <QEMU's process>, from gop_gate.sh."""
import os
import re
import sys
import time

from dispcheck import Qmp, ppm
from panelcheck import H, W, Graphs, pixel

SHOT = "build/gatelogs/softptr.ppm"


class Running:
    def __init__(self, pid):
        self.pid = pid

    def poll(self):
        try:
            os.kill(self.pid, 0)
        except OSError:
            return 1


class Soft(Graphs):
    def say(self, arm):
        print("[gop]   %s ok" % arm, flush=True)

    def shot(self):
        self.qmp.cmd("screendump", filename=os.path.abspath(SHOT))
        size, pic = ppm(SHOT)
        if size != (W, H):
            raise RuntimeError("the picture is %s" % (size,))
        return bytes(pic)

    def arrow(self, pic, x, y):
        """The pixels of the arrow with its tip at x,y if it is there; the tablet rounds by one."""
        for ax, ay in ((x + d, y + e) for d in (0, -1, 1) for e in (0, -1, 1)):
            want = {(ax + k, ay + j): b"\xff\xff\xff" if c == "." else b"\x20\x20\x20"
                    for j, row in enumerate(self.shape) for k, c in enumerate(row)
                    if c != " " and ax + k < W and ay + j < H}
            if all(pixel(pic, *p) == c for p, c in want.items()):
                return set(want)

    def there(self, arm, x, y):
        self.until(lambda: None if self.arrow(self.shot(), x, y) else "%s: no arrow at %d,%d" % (arm, x, y))

    def run(self):
        with open("user/compositor.c") as f:
            table = re.search(r"g_arrow\[ARROW_H\] = \{(.*?)\};", f.read(), re.S).group(1)
        self.shape = re.findall(r'"([^"]*)"', table)
        self.size = (W, H)
        self.wait("PRADYOS_INPUT_READY")
        self.wait("PRADYOS_WM_GONE id=2 title=GAMMA")
        time.sleep(26)                          # the first agent's graphs run out

        def moves():
            pics, at = [], ((640, 400), (300, 600), (640, 400))
            for x, y in at:
                self.go(self.point(x, y))
                time.sleep(1)
                pics.append(self.shot())
            spots = [self.arrow(p, *a) for p, a in zip(pics, at)]
            if not all(spots):
                return "M1: the arrow is there in %s" % [bool(s) for s in spots]
            other = [(k // 3 % W, k // 3 // W) for k in range(0, 3 * W * H, 3)
                     if pics[0][k:k + 3] != pics[1][k:k + 3]]
            other = [p for p in other if p not in spots[0] | spots[1]]
            if other:
                return "M1: %d other pixels differ, the first at %s" % (len(other), other[0])
            if pics[0] != pics[2]:
                return "M1: back at the first place the picture is another one"
        self.until(moves)
        self.say("M1")
        self.click(self.point(300, 600))
        self.wait("PRADYOS_RIPPLE_OK")
        self.there("M2", 300, 600)
        self.say("M2")

        at = len(self.text())
        self.press_all("meta_l", "m")
        self.press_all("ret")
        self.wait("PRADYOS_COMPOSITOR_MODE MANUAL", at)
        self.there("M3", 300, 600)
        before = self.shot()
        tile = self.wait(r"PRADYOS_WM_BAR n=2 id=0 title=ALPHA is=shown tile=(\d+),(\d+)\s", at)
        x, y = (int(v) * (n - 1) // 32767 for v, n in zip(tile.groups(), self.size))
        at = len(self.text())
        self.go(self.point(x, y))
        self.wait("PRADYOS_WM_BIG id=0 ", at)
        time.sleep(1)
        self.there("M3, on the tile", x, y)
        self.go(self.point(300, 600))
        self.until(lambda: None if self.shot() == before else "M3: the picture is not as it was")
        self.say("M3")

        x, y = (v * (n - 1) // 32767 for v, n in zip(self.spot("BETA", "dg"), self.size))
        at = len(self.text())
        self.go(self.point(x, y))
        self.button(True)
        self.wait("PRADYOS_DRAG_START id=1", at)
        self.go(self.point(x + 200, y + 200))
        self.there("M4, dragging", x + 200, y + 200)
        self.button(False)
        self.wait("PRADYOS_DRAG id=1 ", at)
        time.sleep(1)
        self.there("M4", x + 200, y + 200)
        self.say("M4")


if __name__ == "__main__":
    try:
        Soft(Qmp(sys.argv[1]), [], sys.argv[2], Running(int(sys.argv[3]))).run()
    except (OSError, RuntimeError, ValueError, IndexError) as e:
        print("[gop]   FAIL - %s" % e, flush=True)
        sys.exit(1)
