#!/usr/bin/env python3
"""DDR-1242: run one boot of user/displaytest.c and compare what the emulated
display shows with what the program drew. Usage: dispcheck.py <image> [pointer]

The program prints "PRADYOS_DSP_SHOT n=<n> ." and waits. This looks, compares
exactly, and answers with a click. The boot itself is judged by boot_test.sh from
EXTRA_SENTINEL. With "pointer" the shots 10 to 18 are for the device's pointer:
its image comes from QEMU's VNC server, its places from QEMU's trace."""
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
            row += bytes(((x * 3 + seed * 29) & 255, g, ((x ^ y) + seed * 17) & 255))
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

    def commands(self):
        """What the device carried out since the last call: (kind, x, y, image)."""
        time.sleep(0.3)
        with open(self.trace) as f:
            lines = f.read().splitlines()
        new, self.read = lines[self.read:], len(lines)
        out = []
        for line in new:
            m = re.search(r"scanout (\d+), x (\d+), y (\d+), (\w+), res 0x(\w+)", line)
            if not m or m[1] != "0":
                raise RuntimeError("trace: " + line)
            out.append((m[4], int(m[2]), int(m[3]), int(m[5], 16)))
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


def main():
    pointer = sys.argv[2:] == ["pointer"]
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock, shot = os.path.join(tmp, "qmp"), "build/gatelogs/display.ppm"
    vnc, trace = os.path.join(tmp, "vnc"), "build/gatelogs/pointer-trace.log"
    log = "build/gatelogs/smoke-%s-serial.log" % ("pointer" if pointer else "display")
    shots = list(range(10, 19)) if pointer else sorted(NEW)
    open(log, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, SERIAL_LOG=log, KEEP_SERIAL="1")
    if pointer:
        open(trace, "w").close()
        env.update(QEMU_GATE_VNC=vnc, QEMU_GATE_TRACE=trace)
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
    for left in (sock, vnc):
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
