#!/usr/bin/env python3
"""DDR-1251 P1: the graphs in the agents' cards, read back from the emulated display.
Usage: panelcheck.py <image>

What is known here is only the load of user/agent_base.c, "load": 6 seconds of computing
with 1 MiB, three actions, 6 seconds of sleep with 3 MiB, and again. PRAX does it, since
there are stars behind that card, which G6 needs."""
import os
import re
import subprocess
import sys
import tempfile
import time

from dispcheck import Qmp, ppm
from screenkeyscheck import Panel

ROOT = "build/panelroot.img"
W, H = 1280, 800
LOAD, OTHER, N, TALL = 1, 5, 24, 14
BARS = CPU, MEM, ACT = b"\x50\xD0\x50", b"\x50\xA0\xF0", b"\xF0\xB0\x30"
BETA = b"\x40\x40\xE0"


def pixel(pic, x, y):
    return pic[(y * W + x) * 3:][:3]


def heights(pic, card):
    """Three lists of 24 heights: processor, memory, actions."""
    out = []
    for k, color in enumerate(BARS):
        row = []
        for c in range(N):
            x, low = W - 210 + 10 + 52 * k + 2 * c, 70 + 44 * card + 32
            full = [pixel(pic, x, low - y) == pixel(pic, x + 1, low - y) == color for y in range(TALL)]
            row.append(full.index(False) if False in full else TALL)
        out.append(row)
    return out


def runs(row, ok):
    """(start, length) of the runs that neither begin nor end at the edge."""
    out, at = [], None
    for c, h in enumerate(row):
        if ok(h):
            at = c if at is None else at
        else:
            if at:
                out.append((at, c - at))
            at = None
    return out


class Graphs(Panel):
    name = "agentpanel"

    clock = "00:30"                             # NIGHT

    def say(self, arm):
        print("[%s] %s ok" % (self.name, arm), flush=True)

    def once(self, arm):
        if arm not in self.said:
            self.said.add(arm)
            self.say(arm)

    def shot(self):
        path = "build/gatelogs/%s.ppm" % self.name
        self.qmp.cmd("screendump", filename=os.path.abspath(path), device="gpu0", head=0)
        size, pic = ppm(path)
        if size != (W, H):
            raise RuntimeError("the picture is %s" % (size,))
        return bytes(pic)

    def wave(self):
        cpu, mem, act = heights(self.shot(), LOAD)
        seen = "processor %s memory %s actions %s" % (cpu, mem, act)

        def rounds(row, *kinds):
            for ok in kinds:
                r = runs(row, ok)
                if not r or any(not 5 <= n <= 7 for _, n in r):
                    return r
        bad = rounds(cpu, lambda h: h >= 7, lambda h: h <= 2)
        if bad is not None:
            return "G1: runs %s; %s" % (bad, seen)
        self.once("G1")
        bad = rounds(mem, lambda h: h == 11, lambda h: h == 4)
        if bad is not None or set(mem) != {4, 11}:
            return "G2: runs %s; %s" % (bad, seen)
        up = [c for c in range(2, N - 1) if (mem[c - 1], mem[c]) == (4, 11)]
        near = {c + d for c in up for d in (-1, 0, 1)}
        if any(sum(act[c - 1:c + 2]) != 6 for c in up) or any(act[c] for c in range(2, N - 1) if c not in near):
            return "G3: %s" % seen

    def same_scale(self):
        """G2 in every part of a round: the scale does not follow the newest sample."""
        for _ in range(6):
            mem = heights(self.shot(), LOAD)[1]
            if not {4, 11} <= set(mem) or sum(h not in (4, 11) for h in mem) > 1:
                raise RuntimeError("G2: memory %s" % mem)
            time.sleep(2)

    def pair(self):
        """Two pictures 4 seconds apart: what moved, and what else is different."""
        t0, a = time.time(), self.shot()
        time.sleep(4)
        t1, b = time.time(), self.shot()
        ha, hb = heights(a, LOAD), heights(b, LOAD)
        by = [s for s in range(1, 12) if all(x[s:] == y[:N - s] for x, y in zip(ha, hb))]
        if len(by) != 1 or abs(by[0] - (t1 - t0)) > 1.5:
            return "G5: in %.1f s the graphs moved by %s: %s, then %s" % (t1 - t0, by, ha, hb)
        self.once("G5")
        other = [(x, y) for y in range(H) if a[3 * W * y:3 * W * (y + 1)] != b[3 * W * y:3 * W * (y + 1)]
                 for x in range(W) if pixel(a, x, y) != pixel(b, x, y)
                 and pixel(a, x, y) not in BARS and pixel(b, x, y) not in BARS]
        if other:
            return "G6: %d other pixels differ, the first at %s" % (len(other), other[0])

    def agent(self, times):
        cpu, _, act = heights(self.shot(), OTHER)
        if sum(act) != 2 * times or sum(h > 0 for h in cpu) > 2 * times:
            return "G7: after %d clicks processor %s actions %s" % (times, cpu, act)

    def covered(self):
        a = self.shot()
        time.sleep(3)
        b = self.shot()
        if heights(a, LOAD)[0] == heights(b, LOAD)[0]:
            return "G8: the graph beside the window stands still"
        for pic in a, b:
            bad = sum(pixel(pic, x, y) != BETA for y in range(70 + 44 * LOAD, 70 + 44 * LOAD + 36)
                      for x in range(1158, 1208))
            if bad:
                return "G8: %d pixels of the window are something else" % bad

    @staticmethod
    def few(look):
        for _ in range(5):
            err = look()
            if not err:
                return
        raise RuntimeError(err)

    def press_all(self, *keys):
        for down in (True, False):
            self.qmp.cmd("input-send-event", events=[
                {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": k}}} for k in keys])
        time.sleep(1)

    def run(self):
        self.size, self.said = (W, H), set()
        self.wait("PRADYOS_INPUT_READY")
        self.wait("PRADYOS_WM_GONE id=2 title=GAMMA")
        time.sleep(N + 1)                       # the graphs have to fill first
        self.until(self.wave)
        self.same_scale()
        self.say("G2")
        self.say("G3")
        busy = [i for i in range(8) if i != LOAD and any(map(any, heights(self.shot(), i)))]
        if busy:
            raise RuntimeError("G4: the cards %s are not empty" % busy)
        self.say("G4")
        self.few(self.pair)                     # the machine's own second and ours may meet badly
        self.say("G6")
        for times in 1, 2:
            at = len(self.text())
            self.click(self.point(W - 180, 70 + 44 * OTHER + 9))
            self.wait(r"PRADYOS_AGENT_TRIGGER name=RUFLO slot=%d pid=[1-9]" % OTHER, at)
            self.until(lambda: self.agent(times))
        self.say("G7")
        x, y = self.spot("BETA", "dg")
        at = len(self.text())
        self.go((x, y))
        self.button(True)
        self.wait("PRADYOS_DRAG_START id=1", at)
        self.go((x + 1010 * 32767 // (W - 1), y - 35 * 32767 // (H - 1)))
        time.sleep(1)
        self.button(False)
        self.wait(r"PRADYOS_DRAG id=1 x=11[45]\d ", at)
        self.few(self.covered)                  # until() would outlast the boot
        self.say("G8")
        self.end()

    def end(self):
        self.press_all("meta_l", "q")
        self.press_all("ret")


def main(kind, config):
    """Boot the image with this configuration, and let `kind` look at it."""
    cfg, log = "build/gatelogs/%s.cfg" % kind.name, "build/gatelogs/smoke-%s-serial.log" % kind.name
    with open(cfg, "w") as f:
        f.write(config)
    subprocess.run(["build/mkfs.sfs", ROOT, "--blocks", "4096", "--file", "/etc/aether/config=" + cfg], check=True)
    open(log, "w").close()
    check, fail = None, 1
    with tempfile.TemporaryDirectory() as tmp:  # a socket path has at most 107 bytes
        sock = os.path.join(tmp, "qmp")
        env = dict(os.environ, QEMU_GATE_QMP=sock, SERIAL_LOG=log, KEEP_SERIAL="1", QEMU_SFSROOT="1",
                   QEMU_SFSROOT_IMG=ROOT, QEMU_RTC="2026-01-01T%s:00" % kind.clock)
        boot = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
        try:
            while boot.poll() is None and not os.path.exists(sock):
                time.sleep(0.2)
            check = kind(Qmp(sock), [], log, boot)
            check.run()
            fail = 0
        except (OSError, RuntimeError, ValueError, IndexError) as e:
            print("[%s] FAIL - %s" % (kind.name, e), flush=True)
            try:
                check.qmp.cmd("quit")           # do not wait for the timeout
            except (AttributeError, OSError, ValueError):
                pass
        rc = boot.wait()
    if rc or fail:
        sys.exit(rc or 1)
    print("[%s] PASS" % kind.name)


if __name__ == "__main__":
    main(Graphs, "mode=sovereign\ntask=load\nslot=%d\n" % LOAD)
