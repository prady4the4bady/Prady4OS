#!/usr/bin/env python3
"""DDR-1242: run one boot of user/displaytest.c and compare what the emulated
display shows with what the program drew. Usage: dispcheck.py <image> [pointer|monitors]

The program prints "PRADYOS_DSP_SHOT n=<n> ." and waits. This looks, compares
exactly, and answers with a click. The boot itself is judged by boot_test.sh from
EXTRA_SENTINEL. With "pointer" the shots 10 to 18 are for the device's pointer:
its image comes from QEMU's VNC server, its places from QEMU's trace. With
"monitors" the shots 20 to 30 are for the outputs: two VNC servers, one for each,
are asked for another size, as a user does who resizes a window."""
import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time

W, H = 1024, 768
# The same as AREA in user/displaytest.c. Area k has pattern k + 2.
AREA = [(100, 100, 64, 48), (900, 700, 80, 40), (300, 650, 50, 50)] \
    + [(10 + 150 * k, 10, 20, 20) for k in range(6)] \
    + [(100 * k, 300, 40, 40) for k in range(5)] \
    + [(500, 400, 70, 30)] \
    + [(600 + 100 * k, 500, 33, 17) for k in range(3)]
# What each screenshot must show in addition to the one before. Area 1 is drawn
# but never flushed: it comes only with 8, where everything is sent again.
NEW = {1: [], 2: [0], 3: [2], 4: [3, 4, 5, 6, 7, 8], 6: [9, 10, 11, 12, 13],
       8: [14, 1, 15, 16, 17]}


def paint(pic, x0, y0, w, h, seed):
    for y in range(y0, y0 + h):
        row = bytearray()
        g = (y * 5 + seed * 53) & 255
        for x in range(x0, x0 + w):
            row += bytes(((x * 3 + seed * 29) & 255, g, ((x ^ y) + (x >> 8) * 41 + seed * 17) & 255))
        at = (y * W + x0) * 3
        pic[at:at + 3 * w] = row


def ppm(path):
    with open(path, "rb") as f:
        raw = f.read()
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", raw)
    if not m:
        return None, b""
    return (int(m[1]), int(m[2])), raw[m.end():]


class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(30)
        self.s.connect(path)
        self.f = self.s.makefile("rw")
        self.f.readline()
        self.cmd("qmp_capabilities")

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if "error" in r:
                raise RuntimeError("%s: %s" % (name, r["error"]))
            if "return" in r:
                return r["return"]

    def click(self):
        for down in (True, False):
            self.cmd("input-send-event", events=[
                {"type": "btn", "data": {"button": "left", "down": down}}])
            time.sleep(0.1)


def compare(want, path):
    size, got = ppm(path)
    if size != (W, H):
        return "the screen is %s" % (size,)
    if got == want:
        return None
    bad = [k for k in range(0, len(want), 3) if got[k:k + 3] != want[k:k + 3]]
    where = {next((a for a, (x, y, w, h) in enumerate(AREA)
                   if x <= k // 3 % W < x + w and y <= k // 3 // W < y + h), None)
             for k in bad}
    names = sorted("area %d" % a if a is not None else "the rest" for a in where)
    return "%d pixels differ, in %s" % (len(bad), ", ".join(names))


class Vnc:
    """A client that asks for nothing but the pointer's image."""
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(10)
        self.s.connect(path)
        self.take(12)
        self.s.sendall(b"RFB 003.008\n")
        self.take(self.take(1)[0])
        self.s.sendall(b"\x01")                 # no password
        if self.take(4) != bytes(4):
            raise RuntimeError("VNC refuses")
        self.s.sendall(b"\x01")
        self.take(20)
        self.take(struct.unpack(">I", self.take(4))[0])
        self.s.sendall(struct.pack(">BxHii", 2, 2, 0, -314))    # raw, pointer with alpha

    def take(self, n):
        out = b""
        while len(out) < n:
            part = self.s.recv(n - len(out))
            if not part:
                raise RuntimeError("VNC ended")
            out += part
        return out

    def images(self):
        """All pointer images that came since the last call, as (tip, bytes)."""
        out = []
        self.s.settimeout(0.5)
        while True:
            try:
                kind = self.take(1)[0]
            except socket.timeout:
                self.s.settimeout(10)
                return out
            self.s.settimeout(10)
            if kind != 0:
                raise RuntimeError("VNC message %d" % kind)
            for _ in range(struct.unpack(">xH", self.take(3))[0]):
                x, y, w, h, enc = struct.unpack(">HHHHi", self.take(12))
                if enc != -314 or (w, h) != (64, 64):
                    raise RuntimeError("VNC rectangle %s" % ((x, y, w, h, enc),))
                self.take(4)
                out.append(((x, y), self.take(w * h * 4)))
            self.s.settimeout(0.5)


def image(seed):
    return bytes((k * 7 + (k >> 8) * 31 + seed) & 255 for k in range(64 * 64 * 4))


class Pointer:
    """Shots 10 to 18."""
    PLACES = [(0, 0), (32767, 32767), (16000, 9000), (5000, 30000), (20001, 12345)]
    THREE = [(100, 200), (30000, 300), (400, 25000)]
    HIDDEN = [(9999, 8888), (7777, 22222)]

    def __init__(self, qmp, vnc, trace):
        self.qmp, self.trace = qmp, trace
        self.path, self.vnc, self.read = vnc, None, 0

    def commands(self, only=0):
        """What the device carried out since the last call: (kind, x, y, image).
        With None for all outputs: (kind, output, x, y, image)."""
        time.sleep(0.3)
        with open(self.trace) as f:
            lines = f.read().splitlines()
        new, self.read = lines[self.read:], len(lines)
        out = []
        for line in new:
            m = re.search(r"scanout (\d+), x (\d+), y (\d+), (\w+), res 0x(\w+)", line)
            if not m or only is not None and int(m[1]) != only:
                raise RuntimeError("trace: " + line)
            at = (int(m[2]), int(m[3]), int(m[5], 16))
            out.append((m[4],) + (at if only is not None else (int(m[1]),) + at))
        return out

    def go(self, places):
        for x, y in places:
            self.qmp.cmd("input-send-event", events=[
                {"type": "abs", "data": {"axis": "x", "value": x}},
                {"type": "abs", "data": {"axis": "y", "value": y}}])
            time.sleep(0.1)

    @staticmethod
    def pixels(kind, places):
        return [(kind, x * W >> 15, y * H >> 15, 3) for x, y in places]

    def step(self, n):
        """None, or what is wrong."""
        if n == 10:
            self.vnc = Vnc(self.path)
            self.vnc.images()
            self.commands()
            return None
        pic, cmd = self.vnc.images(), self.commands()
        if n == 11:                             # C1: in the middle, where it starts
            want_pic, want = [((0, 0), image(1))], [("update", W // 2, H // 2, 3)]
        elif n == 12:                           # C2
            self.go(self.PLACES)
            want_pic, want = [], self.pixels("move", self.PLACES)
            cmd += self.commands()
        elif n == 13:                           # C3: the device's answers are held
            self.go(self.THREE)
            want_pic, want = [], self.pixels("move", self.THREE[:1])
            cmd += self.commands()
        elif n == 14:
            want_pic, want = [], self.pixels("move", self.THREE[2:])
        elif n == 15:                           # C6: nothing changed
            want_pic, want = [], []
        elif n == 16:                           # C4
            want_pic, want = [((0, 0), image(2))], self.pixels("update", self.THREE[2:])
        elif n == 17:                           # C5: hidden
            want_pic, want = pic, [("update",) + self.pixels("", self.THREE[2:])[0][1:3] + (0,)]
            self.go(self.HIDDEN)
            cmd += self.commands()
        else:
            want_pic, want = [((0, 0), image(3))], self.pixels("update", self.HIDDEN[1:])
        if cmd != want:
            return "the device got %s, not %s" % (cmd, want)
        if pic != want_pic:
            return "%d images, tips %s, not the right %d" % (len(pic), [p[0] for p in pic], len(want_pic))
        return None


def asks_size(path, w, h):
    """Ask for this size of the output that the server at `path` shows. 0, 0: none."""
    v = Vnc(path)
    v.s.sendall(struct.pack(">BxHi", 2, 1, -308))
    v.s.sendall(struct.pack(">BxHHBx", 251, w, h, 1) + struct.pack(">IHHHHI", 0, 0, 0, w, h, 0))
    return v                                    # stays connected


class Monitors:
    """Shots 20 to 30: what each output shows, then the next change."""
    BIG, TWO = (0, 0, 1280, 800), (1280, 0, 800, 600)
    # shot: whole screen's pattern, outputs, areas on top; then output and new size
    SHOTS = {20: (1, [(0, 0, 1024, 768), None], [], (0, 1280, 800)),
             21: (2, [BIG, None], [], (1, 800, 600)),
             22: (3, [BIG, TWO], [], None),
             23: (3, [BIG, TWO], [((1200, 100, 160, 50), 4)], None),
             24: (None, None, None, (1, 0, 0)),
             25: (6, [BIG, None], [], None),
             26: (None, None, None, (0, 800, 600)), 27: (None, None, None, (1, 640, 480)),
             28: (None, None, None, (1, 0, 0)), 29: (None, None, None, (0, 1024, 768)),
             30: (7, [(0, 0, 1024, 768), None], [], None)}

    def __init__(self, qmp, vnc, trace):
        self.qmp, self.vnc, self.keep = qmp, vnc, []
        self.hand = Pointer(qmp, vnc[0], trace)

    def look(self, k):
        path = "build/gatelogs/monitor-%d.ppm" % k
        self.qmp.cmd("screendump", filename=os.path.abspath(path), device="gpu0", head=k)
        return ppm(path)

    @staticmethod
    def pattern(out, areas):
        x0, y0, w, h = out
        pic = bytearray(w * h * 3)
        for (ax, ay, aw, ah), seed in areas:
            for y in range(max(y0, ay), min(y0 + h, ay + ah)):
                g, z, row = (y * 5 + seed * 53) & 255, seed * 17, bytearray()
                left, right = max(x0, ax), min(x0 + w, ax + aw)
                for x in range(left, right):
                    row += bytes(((x * 3 + seed * 29) & 255, g, ((x ^ y) + (x >> 8) * 41 + z) & 255))
                at = ((y - y0) * w + left - x0) * 3
                pic[at:at + len(row)] = row
        return bytes(pic)

    def step(self, n):
        seed, outs, areas, change = self.SHOTS[n]
        err = None
        for k, out in enumerate(outs or []):
            size, got = self.look(k)
            if not out:                         # QEMU's own notice: white text on black
                black = sum(got[i:i + 3] == b"\0\0\0" for i in range(0, len(got), 3))
                if black * 3 < len(got) * 0.95:
                    err = err or "output %d shows a picture" % k
            elif size != out[2:]:
                err = err or "output %d is %s" % (k, size)
            else:
                want = self.pattern(out, [((0, 0, 4096, 2160), seed)] + areas)
                if got != want:
                    bad = [i // 3 for i in range(0, len(want), 3) if got[i:i + 3] != want[i:i + 3]]
                    err = err or "output %d: %d pixels differ, first at %d,%d" % (
                        k, len(bad), bad[0] % size[0], bad[0] // size[0])
        if n == 23:                             # H6
            self.hand.commands(None)
            self.hand.go([(3000, 10000), (25000, 10000), (3000, 32000), (25000, 32000)])
            got = self.hand.commands(None)
            want = [("move", 0, 190, 244, 3),
                    ("update", 0, 190, 244, 0), ("update", 1, 306, 244, 3),
                    ("update", 1, 306, 244, 0), ("update", 0, 190, 781, 3),
                    ("update", 0, 190, 781, 0), ("update", 1, 306, 599, 3)]
            if got != want:
                err = err or "the device got %s, not %s" % (got, want)
        elif n == 25:                           # its output is gone
            got = self.hand.commands(None)
            if got != [("update", 0, 976, 781, 3)]:
                err = err or "the device got %s" % (got,)
        if change:
            self.keep.append(asks_size(self.vnc[change[0]], *change[1:]))
        return err


def main():
    monitors, pointer = (sys.argv[2:] == [k] for k in ("monitors", "pointer"))
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock, shot = os.path.join(tmp, "qmp"), "build/gatelogs/display.ppm"
    vnc, trace = os.path.join(tmp, "vnc"), "build/gatelogs/pointer-trace.log"
    log = "build/gatelogs/smoke-%s-serial.log" % (sys.argv[2] if sys.argv[2:] else "display")
    shots = list(range(10, 19)) if pointer else sorted(Monitors.SHOTS if monitors else NEW)
    open(log, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, SERIAL_LOG=log, KEEP_SERIAL="1")
    if pointer or monitors:
        open(trace, "w").close()
        env.update(QEMU_GATE_VNC=vnc, QEMU_GATE_TRACE=trace)
    if monitors:
        env.update(QEMU_GATE_VNC2=vnc + "2")
    boot = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
    want = bytearray(W * H * 3)
    paint(want, 0, 0, W, H, 1)
    qmp, hand, seen, fail = None, None, [], 0
    try:
        while boot.poll() is None:
            time.sleep(0.05)
            with open(log, "rb") as f:
                text = f.read()
            asked = [int(n) for n in re.findall(rb"PRADYOS_DSP_SHOT n=(\d+) \.", text)]
            if len(asked) <= len(seen):
                continue
            n = asked[len(seen)]
            seen.append(n)
            qmp = qmp or Qmp(sock)
            if monitors:
                hand = hand or Monitors(qmp, [vnc, vnc + "2"], trace)
                err = hand.step(n)
                print("[display] shot %d: %s" % (n, "FAIL - " + err if err else "ok"), flush=True)
                fail |= bool(err)
                qmp.click()
                continue
            # Without a name QEMU takes the VGA card, which shows the BIOS.
            qmp.cmd("screendump", filename=os.path.abspath(shot), device="gpu0", head=0)
            for a in NEW.get(n, []):
                paint(want, *AREA[a], a + 2)
            err = compare(bytes(want), shot)            # C7: no pointer in the picture
            if pointer:
                hand = hand or Pointer(qmp, vnc, trace)
                err = hand.step(n) or err
            print("[display] shot %d: %s" % (n, "FAIL - " + err if err else "ok"), flush=True)
            if err:
                fail = 1
                os.replace(shot, "build/gatelogs/display-%d.ppm" % n)
            qmp.click()
    except (OSError, RuntimeError, ValueError) as e:
        if boot.poll() is None:
            print("[display] FAIL - %s" % e, flush=True)
            fail = 1
    rc = boot.wait()
    for left in (sock, vnc, vnc + "2"):
        if os.path.exists(left):
            os.unlink(left)
    os.rmdir(tmp)
    if seen != shots:
        print("[display] FAIL - screenshots %s, not %s" % (seen, shots))
        fail = 1
    if rc or fail:
        sys.exit(rc or 1)
    print("[display] PASS")


main()
