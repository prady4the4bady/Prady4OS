#!/usr/bin/env python3
"""DDR-1260 P1: boot ten x86-64 processor families with four processors each (F1-F4).

What a family has is asked from the emulator over QMP while the system runs, after the emulator
has removed what it cannot do. The kernel's own list must be the same.
usage: cpufam.py <image> [family ...]"""
import json
import os
import re
import socket
import subprocess
import sys
import time

FAMILIES = "qemu64 Conroe Haswell Skylake-Server SapphireRapids Denverton Opteron_G1 EPYC EPYC-Genoa max".split()
NAMES = "nx smep smap umip erms fsgsbase xsave rdrand rdseed la57".split()
SOCK = "/tmp/pradyos-cpufam-%d.sock" % os.getpid()


def ask():
    """(family, vendor, features) of the running emulator's first processor."""
    for _ in range(300):
        try:
            s = socket.socket(socket.AF_UNIX)
            s.settimeout(20)
            s.connect(SOCK)
            break
        except OSError:
            time.sleep(0.1)
    else:
        return None
    f = s.makefile("rw")

    def cmd(name, **args):
        f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        f.flush()
        while True:
            r = json.loads(f.readline())
            if "return" in r or "error" in r:
                return r["return"]

    f.readline()
    cmd("qmp_capabilities")
    path = cmd("query-cpus-fast")[0]["qom-path"]
    get = lambda p: cmd("qom-get", path=path, property=p)
    return get("family"), get("vendor"), [n for n in NAMES if get(n)]


def boot(image, family):
    log = "build/gatelogs/cpufam_%s.log" % family
    env = dict(os.environ, TIMEOUT_S="100", QEMU_CPU=family, QEMU_SMP="4", QEMU_PROBES="cputest,fpustate",
               QEMU_GATE_QMP=SOCK, SERIAL_LOG=os.path.abspath(log), KEEP_SERIAL="1",
               EXTRA_SENTINEL="PRADYOS_CPU_F4 cpus=\nPRADYOS_FPUST_F2 cpus=4 ok=8 .\n[smp] cpus online=4/4")
    with open(log + ".out", "w") as out:
        p = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", image], env=env, stdout=out, stderr=out)
        try:
            has = ask()
        except (OSError, ValueError, KeyError) as e:
            has = None
            print("[cpufam] no answer from the emulator:", e)
        rc = p.wait()
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    text = open(log, errors="replace").read() if os.path.exists(log) else ""
    m = re.search(r"\[cpu\] family=(\d+) vendor=(\S+) has(.*) \.", text)
    kernel = (int(m[1]), m[2], m[3].split()) if m else None
    umip = has and "umip" in has[2]
    want = "PRADYOS_CPU_F4 cpus=4 stopped=%d open=%d ." % ((4, 0) if umip else (0, 4))
    f4 = re.search(r"PRADYOS_CPU_F4 .*", text)
    arms = [("F1", has is not None and kernel == has, "emulator %s kernel %s" % (has, kernel)),
            ("F2", "[smp] cpus online=4/4" in text, "four processors"),
            ("F3", "PRADYOS_FPUST_F2 cpus=4 ok=8 ." in text, "vector registers on all of them"),
            ("F4", want in text, "%s, wanted %s" % (f4 and f4[0].strip(), want)),
            ("boot", rc == 0, "boot_test.sh rc=%d" % rc)]
    for name, ok, what in arms:
        if not ok:
            print("[cpufam] FAIL %s %s: %s" % (family, name, what))
    good = all(a[1] for a in arms)
    if good:
        print("[cpufam] ok %s family=%d %s: %s" % (family, kernel[0], kernel[1], " ".join(kernel[2])))
    sys.stdout.flush()
    return good


def main():
    bad = [f for f in sys.argv[2:] or FAMILIES if not boot(sys.argv[1], f)]
    print("[cpufam] %s" % ("FAIL: " + " ".join(bad) if bad else "PASS"))
    return 1 if bad else 0


sys.exit(main())
