#!/usr/bin/env python3
"""DDR-1281 P1, gate smoke-vga: a picture without UEFI. Usage: vgacheck.py <image>

Five boots with the old BIOS and no virtio GPU. What counts is what QEMU shows of the
card, its size among it, not what the kernel wrote into memory. boot_test.sh looks for
the forbidden lines as in every gate."""
import os
import re
import subprocess
import sys
import tempfile
import time

from dispcheck import Qmp, ppm
from shortcheck import Short

LOG, SHOT = "build/gatelogs/smoke-vga-serial.log", "build/gatelogs/vga.ppm"
COLORS = [b"\xff\0\0", b"\0\xff\0", b"\0\0\xff", b"\xff\xff\0"]
LAST = "PRADYOS_COMPOSITOR_EXIT"
TAG = "[vga]"


class Vga(Short):

    def say(self, arm):
        print("%s %s ok" % (TAG, arm), flush=True)

    def shot(self):
        self.qmp.cmd("screendump", filename=os.path.abspath(SHOT))
        return ppm(SHOT)

    def card(self):
        """Where QEMU put the card's picture memory."""
        for bus in self.qmp.cmd("query-pci"):
            for d in bus["devices"]:
                if d["class_info"]["class"] == 0x300:
                    return max((r["size"], r["address"]) for r in d["regions"] if r["type"] == "memory")[1]
        raise RuntimeError("QEMU has no VGA card")

    def line(self, w, h):
        self.size, self.sovereign = (w, h), True
        self.wait(re.escape("[fb] vga %dx%d stride=%d fmt=1 base=0x%016X used=1" % (w, h, w, self.card())))

    def colors(self, w, h):
        """The kernel's four quarters, to the last pixel of each, before the desktop draws."""
        self.wait(r"\[fb\] vga pattern drawn")
        at = self.picture()
        for n, want in enumerate(COLORS):
            x, y = n % 2 * (w // 2), n // 2 * (h // 2)
            for px, py in ((x, y), (x + w // 2 - 1, y), (x, y + h // 2 - 1), (x + w // 2 - 1, y + h // 2 - 1)):
                if at(px, py) != want:
                    raise RuntimeError("at %d,%d is %s, not %s" % (px, py, at(px, py).hex(), want.hex()))

    def desktop(self):
        self.wait("PRADYOS_COMPOSITOR_OK 1280x800")
        self.wait("PRADYOS_AMBIANCE_OK")

        def painted():
            at = self.picture()
            left = [n for n in range(4) if at(320 + n % 2 * 640, 200 + n // 2 * 400) in COLORS]
            return "the desktop has not painted quarters %s" % left if left else None
        self.until(painted)

    def leave(self):
        """The desktop's own question on the screen, then out: the boot's last line."""
        at = self.here()
        self.chord("q")
        self.asks(at, "exit")
        self.box(True)
        try:
            self.press("ret")
        except (OSError, RuntimeError):
            pass                                # boot_test.sh ends QEMU at that line
        self.wait(LAST, at)

    def sleeps(self):
        at = self.here()
        self.chord("z")
        self.wait("PRADYOS_COMPOSITOR_SLEEP", at)
        end = time.time() + 30
        while not self.suspends():
            if time.time() > end:
                raise RuntimeError("the machine does not sleep")
            time.sleep(0.2)
        time.sleep(1)
        self.qmp.cmd("system_wakeup")
        self.wait("PRADYOS_COMPOSITOR_WOKE r=0", at)
        self.window()                           # of the test window, in its color

    # --- the boots ---
    def first(self):
        self.line(1280, 800)
        self.say("V1")
        self.colors(1280, 800)
        self.say("V2")
        self.desktop()
        self.say("V3")
        self.wait("PRADYOS_INPUT_OK a", tries=3, act=lambda: self.press("a"))
        self.window()
        self.sleeps()
        self.leave()
        self.say("V4")

    def small(self):
        self.line(800, 600)
        self.colors(800, 600)
        self.say("V5")

    def vmware(self):
        self.line(1280, 800)
        self.colors(1280, 800)
        self.say("V6")

    def harness(self):
        self.wait("PRADYOS_COMPOSITOR_NODEV")
        size, _ = self.shot()
        if "[fb] vga" in self.text() or "[fb] gop none" not in self.text() or size != (720, 400):
            raise RuntimeError("a mode was set: the screen is %s" % (size,))
        self.say("V7")

    def product(self):
        self.line(1280, 800)
        self.desktop()
        self.leave()
        self.say("V8")


def boot(name, run, wanted, **env):
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock = os.path.join(tmp, "qmp")
    open(LOG, "w").close()
    vm = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]],
                          env=dict(os.environ, QEMU_GATE_QMP=sock, SERIAL_LOG=LOG, KEEP_SERIAL="1",
                                   EXTRA_SENTINEL="\n".join(wanted), **env))
    check, good = None, False
    try:
        while vm.poll() is None and not os.path.exists(sock):
            time.sleep(0.2)
        check = Vga(Qmp(sock), [], LOG, vm)
        run(check)
        good = True
    except (OSError, RuntimeError, ValueError, IndexError, KeyError) as e:
        print("%s FAIL %s - %s" % (TAG, name, e), flush=True)
        try:
            check.qmp.cmd("quit")               # do not wait for the timeout
        except (AttributeError, OSError, RuntimeError, ValueError):
            pass
    rc = vm.wait()
    if os.path.exists(sock):
        os.unlink(sock)
    os.rmdir(tmp)
    return good and rc == 0


def main():
    late = ["PRADYOS_AMBIANCE_OK"]
    pc = dict(QEMU_MACHINE="pc", QEMU_PROBES="vga")
    ok = [boot("V1-V4", Vga.first, [LAST], **pc),
          boot("V5", Vga.small, late, QEMU_PCI="-vga none -device VGA,vgamem_mb=2", **pc),
          boot("V6", Vga.vmware, late, QEMU_PCI="-vga vmware", **pc),
          boot("V7", Vga.harness, ["PRADYOS_COMPOSITOR_NODEV", "PRISM_READY"]),
          boot("V8", Vga.product, [LAST], QEMU_MACHINE="pc", QEMU_TESTDISKS="0", QEMU_PROBEPACK="none")]
    if not all(ok):
        sys.exit(1)
    print("[vga] PASS")


if __name__ == "__main__":
    main()
