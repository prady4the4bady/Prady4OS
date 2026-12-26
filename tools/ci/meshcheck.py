#!/usr/bin/env python3
"""DDR-1251 P3: DAY's three glows go around by the clock, at a bounded cost.
Usage: meshcheck.py <image>

The picture is compared with what the design says: the gradient of DDR-723, then the
glows of DDR-716, each on its circle."""
import math
import os
import time

from dispcheck import ppm
from panelcheck import Graphs, main

SHOT, W, H = "build/gatelogs/mesh.ppm", 800, 600
BG, ROUND, N = (0x0D, 0x1B, 0x2A), 20.0, 400
GLOWS = [(W // 4, H // 4, W * 30 // 100, (0x8F, 0xC8, 0xFF), .20),
         (W // 2, H * 2 // 3, W * 25 // 100, (0xFF, 0xFF, 0xFF), .12),
         (W * 3 // 4, H // 3, W * 28 // 100, (0x1E, 0x50, 0xA0), .18)]
# beside the two windows, the name, and the cards
PLACES = [(x, y) for x in range(240, 571, 30) for y in range(70, 571, 25)]


def scene(t):
    """The color of every place at the moment t of a round."""
    out = []
    at = [(cx + W / 16 * math.cos(2 * math.pi * (t - i / 3)), cy + W / 16 * math.sin(2 * math.pi * (t - i / 3)),
           r * r, c, a) for i, (cx, cy, r, c, a) in enumerate(GLOWS)]
    for x, y in PLACES:
        v = y / H
        f = 1 + .25 * v / .35 if v < .35 else 1.25 - .7 * (v - .35) / .65
        rgb = [b * f for b in BG]
        for gx, gy, r2, c, a in at:
            d = (x - gx) ** 2 + (y - gy) ** 2
            if d < r2:
                k = a * (1 - d / r2)
                rgb = [p * (1 - k) + q * k for p, q in zip(rgb, c)]
        out += rgb
    return out


class Mesh(Graphs):
    name = "mesh"
    clock = "10:30"                             # DAY

    def shot(self):
        self.qmp.cmd("screendump", filename=os.path.abspath(SHOT), device="gpu0", head=0)
        size, pic = ppm(SHOT)
        if size != (W, H):
            raise RuntimeError("the picture is %s" % (size,))
        return bytes(pic)

    def moment(self):
        """(when, which moment of the round, how far off the worst place is)"""
        when, pic = time.time(), self.shot()
        got = [v for x, y in PLACES for v in pic[(y * W + x) * 3:][:3]]
        off = [sum(abs(a - b) for a, b in zip(got, want)) for want in self.scenes]
        k = off.index(min(off))
        return when, k / N, max(abs(a - b) for a, b in zip(got, self.scenes[k]))

    def goes(self, arm, pictures):
        seen = []
        for k in range(pictures):
            if k:
                time.sleep(max(0, seen[0][0] + 5 * k - time.time()))
            seen.append(self.moment())
            if seen[-1][2] > 6:
                raise RuntimeError("%s: no moment of a round looks like this: %.3f is off by %.1f" %
                                   (arm or "Z1", *seen[-1][1:]))
        text = " ".join("%.1f:%.3f" % (t - seen[0][0], m) for t, m, _ in seen)
        print("[mesh]   seconds:moment %s, worst %.1f" % (text, max(s[2] for s in seen)), flush=True)
        for (t0, a, _), (t1, b, _) in zip(seen, seen[1:]):
            far = (b - a - (t1 - t0) / ROUND + .5) % 1 - .5
            if abs(far) > 3 / ROUND:
                raise RuntimeError("%s: %s" % (arm or "Z2", text))

    def run(self):
        self.size = (W, H)
        self.scenes = [scene(k / N) for k in range(N)]
        self.wait("PRADYOS_INPUT_READY")
        self.wait("PRADYOS_WM_GONE id=2 title=GAMMA")
        self.go(self.point(20, 400))
        time.sleep(2)
        at = len(self.text())
        self.goes(None, 5)
        self.say("Z1")
        self.say("Z2")
        m = self.wait(r"PRADYOS_MESH steps=(\d+) ms=(\d+) of=(\d+) \.", at)
        steps, ms, of = map(int, m.groups())
        print("[mesh]   %d steps, %d of %d ms" % (steps, ms, of), flush=True)
        if steps < 8 or ms * 100 > 15 * of:
            raise RuntimeError("Z3: %d steps, %d of %d ms" % (steps, ms, of))
        self.say("Z3")

        def switch(name):
            at = len(self.text())
            self.press_all("meta_l", "m")
            self.press_all("ret")
            self.wait("PRADYOS_COMPOSITOR_MODE " + name, at)
            time.sleep(3)
        switch("MANUAL")
        at, a = len(self.text()), self.shot()
        time.sleep(5)
        if self.shot() != a:
            raise RuntimeError("Z4: Manual's picture changes")
        time.sleep(17)
        if "PRADYOS_MESH" in self.text()[at:]:
            raise RuntimeError("Z4: steps are made in Manual")
        self.say("Z4")
        switch("SOVEREIGN")
        self.goes("Z5", 2)
        self.say("Z5")
        self.end()


if __name__ == "__main__":
    main(Mesh, "mode=sovereign\ntask=test\nslot=0\n")
