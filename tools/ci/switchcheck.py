#!/usr/bin/env python3
"""DDR-1251 P4: the pulse of a mode switch takes its time by the clock, and a maximized
window fits the new mode. Usage: switchcheck.py <image>"""
from barcheck import BAR
from panelcheck import H, W, Graphs, main, pixel


class Switch(Graphs):
    name = "switch"

    def turn(self, name):
        """Switch; where the log was before."""
        at = len(self.text())
        self.press_all("meta_l", "m")
        self.press_all("ret")
        self.wait("PRADYOS_COMPOSITOR_MODE " + name, at)
        frames, ms = map(int, self.wait(r"PRADYOS_TOGGLE_ANIM_OK frames=(\d+) ms=(\d+) \.", at).groups())
        print("[switch]   %s: %d frames, %d ms" % (name, frames, ms), flush=True)
        if frames < 2 or not 400 <= ms <= 400 + 2.5 * ms / frames:
            raise RuntimeError("S1: %d frames, %d ms" % (frames, ms))
        return at

    def sized(self, arm, since, w, h):
        try:
            self.wait(r"PRADYOS_WM_MAX id=1 w=%d h=%d\s" % (w, h), since)
            m = self.wait(r"PRADYOS_EV_RESIZE_OK w=%d h=%d\s" % (w, h), since)
            self.wait("PRADYOS_WM_GEOM id=1 title=BETA .*rzsw=", m.end())   # where its boxes are now
        except RuntimeError as e:
            raise RuntimeError("%s: %s" % (arm, e))

    def free(self):
        pic = self.shot()
        seen = {pixel(pic, x, y) for x in range(300, 1000) for y in range(H - 24, H - 4)}
        if seen != {BAR}:
            return "S2: the taskbar shows %s" % sorted(c.hex() for c in seen)[:4]

    def place(self, title):
        return [self.spot(title, f) for f in ("dg", "rze", "rzs")]

    def run(self):
        self.size = (W, H)
        self.wait("PRADYOS_INPUT_READY")
        self.wait("PRADYOS_WM_GONE id=2 title=GAMMA")
        alpha, beta = self.place("ALPHA"), self.place("BETA")
        first = at = len(self.text())
        self.click(self.spot("BETA", "mx"))
        self.sized("the start", at, 1024, 760)
        at = self.turn("MANUAL")
        self.sized("S2", at, 1024, 720)
        self.until(self.free)
        self.say("S2")
        at = self.turn("SOVEREIGN")
        self.sized("S3", at, 1024, 760)
        self.say("S1")
        self.say("S3")
        if "PRADYOS_WM_MAX id=0" in self.text()[first:] or self.place("ALPHA") != alpha:
            raise RuntimeError("S4: ALPHA was at %s and is at %s" % (alpha, self.place("ALPHA")))
        self.say("S4")
        at = len(self.text())
        self.click(self.spot("BETA", "mx"))
        self.wait(r"PRADYOS_WM_UNMAX id=1\s", at)
        self.until(lambda: None if self.place("BETA") == beta else
                   "S5: BETA was at %s and is at %s" % (beta, self.place("BETA")))
        self.say("S5")
        self.end()


if __name__ == "__main__":
    main(Switch, "mode=sovereign\ntask=test\nslot=0\n")
