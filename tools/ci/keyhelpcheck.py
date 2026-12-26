#!/usr/bin/env python3
"""DDR-1245 P2: press keys for user/keyhelptest.c, on a USB keyboard, which is then
pulled, and on the PS/2 keyboard. Usage: keyhelpcheck.py <image>

Each step ends with F12, which is held until the program's line is there, since slow
keys are on in some. boot_test.sh judges the lines from EXTRA_SENTINEL."""
import os
import re
import subprocess
import sys
import tempfile
import time

from dispcheck import Qmp

LOG = "build/gatelogs/smoke-keyhelp-serial.log"
PAD = ["kp_7", "kp_divide", "kp_multiply", "kp_subtract", "kp_add", "kp_5", "kp_decimal", "kp_enter"]


class Keys:
    def __init__(self, qmp, run):
        self.qmp, self.run, self.at, self.n = qmp, run, 0, -1

    def wait(self, pattern):
        end = time.time() + 100
        while time.time() < end and self.run.poll() is None:
            with open(LOG, "rb") as f:
                m = re.compile(pattern).search(f.read().decode(errors="replace"), self.at)
            if m:
                self.at = m.end()
                return m
            time.sleep(0.05)
        raise RuntimeError("no line %s" % pattern)

    def edge(self, key, down):
        self.qmp.cmd("input-send-event", events=[
            {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": key}}}])

    def tap(self, *keys, hold=0.05):
        for k in keys:
            self.edge(k, True)
            time.sleep(hold)
            self.edge(k, False)
            time.sleep(0.05)

    def end(self):
        self.n += 1
        time.sleep(0.1)
        self.edge("f12", True)
        m = self.wait(r"PRADYOS_KH_%d .*" % self.n)
        print("[keyhelp] " + m[0], flush=True)
        try:
            self.edge("f12", False)
        except OSError:
            pass                                # boot_test.sh ends QEMU at the last line

    def play(self):
        self.wait(r"\[xhci\] hid-armed port=")
        self.at = 0                             # the two lines come in any order
        self.wait(r"PRADYOS_KH_READY \.")
        self.tap(*PAD)                          # H13: QEMU gives the keys to this one first
        self.tap("shift", "a", "b")
        self.end()
        self.qmp.cmd("device_del", id="keys")
        time.sleep(0.3)

        self.tap(*PAD)                          # H1
        self.end()
        self.tap("shift", "a", "b")             # H2
        self.end()
        self.tap("shift", "shift", "a", "b", "shift", "c")      # H3
        self.end()
        self.tap("ctrl", "alt", "t")            # H4
        self.end()
        self.edge("shift", True)                # H5
        self.tap("a")
        self.edge("shift", False)
        self.tap("b")
        self.end()

        self.edge("x", True)                    # H6
        for _ in range(2):
            time.sleep(0.03)
            self.edge("x", True)
        time.sleep(0.04)
        self.edge("x", False)
        self.edge("y", True)
        time.sleep(1)
        self.end()                              # y is still down
        self.edge("y", False)
        self.edge("z", True)                    # H7
        self.edge("z", False)
        self.edge("z", True)
        self.edge("z", False)
        time.sleep(0.7)
        self.tap("z")
        self.end()

        self.tap(*["shift"] * 5)                # H8
        self.end()
        self.tap(*["shift"] * 5)
        self.end()
        self.tap("shift", "shift", "shift", "a", "shift", "shift")
        self.end()

        self.tap("kp_6", "kp_6", "kp_6")        # H9
        self.end()
        self.tap("kp_2", hold=1)
        self.end()
        self.tap("kp_5")
        time.sleep(0.1)
        self.tap("kp_add")
        self.end()
        self.tap("kp_0")
        self.end()
        self.tap("kp_decimal", "kp_subtract")
        self.end()

        self.end()                              # H10: the program types

        self.tap("shift", "shift", "kp_0")      # H12
        time.sleep(0.1)
        self.tap("s")
        self.wait(r"PRADYOS_KH_SLEEP r=0 \.")
        self.qmp.cmd("query-status")
        names = [e["event"] for e in self.qmp.events if e["event"] in ("SUSPEND", "WAKEUP")]
        if names != ["SUSPEND", "WAKEUP"]:
            raise RuntimeError("H12 the machine did not sleep: %s" % names)
        self.tap("a")
        self.end()


def main():
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    sock = os.path.join(tmp, "qmp")
    open(LOG, "w").close()
    env = dict(os.environ, QEMU_GATE_QMP=sock, QEMU_USB="-device usb-kbd,bus=xhci.0,id=keys", SERIAL_LOG=LOG, KEEP_SERIAL="1")
    run = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", sys.argv[1]], env=env)
    fail = 0
    try:
        while run.poll() is None and not os.path.exists(sock):
            time.sleep(0.1)
        Keys(Qmp(sock), run).play()
    except (OSError, RuntimeError, ValueError) as e:
        print("[keyhelp] FAIL - %s" % e, flush=True)
        fail = 1
    rc = run.wait()
    if os.path.exists(sock):
        os.unlink(sock)
    os.rmdir(tmp)
    if not (rc or fail):
        print("[keyhelp] PASS", flush=True)
    return 1 if rc or fail else 0


if __name__ == "__main__":
    sys.exit(main())
