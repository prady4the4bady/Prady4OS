#!/usr/bin/env python3
"""DDR-1281 P2, gate smoke-ps2mouse: the PS/2 mouse. Usage: ps2check.py <image>

QEMU's `pc` with no other pointing device. QEMU's own mouse gets movements, buttons and
the wheel; the witness is the desktop, which prints where a button went down, and the
test window BETA, which prints the keys that it gets."""
import sys
import time

import vgacheck
from vgacheck import LAST, Vga, boot

BITS = {"left": 1, "right": 2, "middle": 4}


class Mouse(Vga):
    at = (640, 400)                             # where the pointer starts

    def move(self, dx, dy, *more):
        self.qmp.cmd("input-send-event", events=[
            {"type": "rel", "data": {"axis": a, "value": v}} for a, v in (("x", dx), ("y", dy))] + list(more))
        self.at = (self.at[0] + dx, self.at[1] + dy)

    def turn(self, name, down):
        self.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"button": name, "down": down}}])

    def pressed(self, name):
        """This button and no other, at the place where the pointer should be."""
        since = self.here()
        self.turn(name, True)
        m = self.wait(r"PRADYOS_BTN_STATE buttons=(\d+) prev=(\d+) x=(-?\d+) y=(-?\d+)", since)
        self.turn(name, False)
        self.wait(r"PRADYOS_BTN_STATE buttons=0 prev=%d " % BITS[name], since)
        got = tuple(map(int, m.groups()))
        if got != (BITS[name], 0) + self.at:
            raise RuntimeError("%s button at %s: the desktop saw %s" % (name, self.at, got))

    def start(self):
        self.size, self.sovereign = (1280, 800), True
        self.wait(r"\[ps2\] mouse wheel=1\s")
        self.say("M1")
        self.desktop()
        self.wait("PRADYOS_INPUT_READY")
        self.wait("PRADYOS_INPUT_OK a", tries=3, act=lambda: self.press("a"))
        self.window()

    def all(self):
        bad = self.wait(r"\[ps2\] reports bad=(\d+) \.").group(1)
        if bad != "0":
            raise RuntimeError("M7: step %s of the report rules" % bad)
        self.say("M7")
        self.start()

        # Before any click: BETA has the focus.
        since, keys = self.here(), "thequickbrownfoxjumps"
        for n, k in enumerate(keys):
            self.move(3, -2 if n % 2 else 5, *({"type": "key", "data": {
                "down": d, "key": {"type": "qcode", "data": k}}} for d in (True, False)))
            time.sleep(0.05)
        self.typed(since, keys)
        self.say("M5, the keys")

        for name, dx, dy in (("middle", 0, 0), ("middle", 200, 90), ("right", -431, 13), ("middle", 5, -300),
                             ("left", -7, 260)):
            self.move(dx, dy)
            time.sleep(0.3)
            self.pressed(name)
        self.say("M2, M3, M5")

        since = self.here()
        for name, want in (("wheel-up", 1), ("wheel-down", -1)):
            self.turn(name, True)
            self.turn(name, False)
            self.wait(r"PRADYOS_SCROLL d=%d\s" % want, since)
        self.say("M4")

        self.sleeps()
        time.sleep(1)
        self.move(60, -40)
        time.sleep(0.3)
        self.pressed("middle")
        self.say("M6")
        self.leave()


def main():
    vgacheck.Vga, vgacheck.TAG = Mouse, "[ps2mouse]"
    vgacheck.LOG = "build/gatelogs/smoke-ps2mouse-serial.log"
    if not boot("-", Mouse.all, [LAST], QEMU_MACHINE="pc", QEMU_PROBES="vga,ps2mouse",
                QEMU_GATE_TABLET="0"):
        sys.exit(1)
    print("[ps2mouse] PASS")


if __name__ == "__main__":
    main()
