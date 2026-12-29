#!/usr/bin/env python3
"""DDR-1260 section 7.5: the second half of smoke-aarch64 and smoke-riscv64. Usage: portcheck.py <arch> <kernel>

Writes a SOVEREIGN FS disk with the programs and a FAT32 disk, starts one machine, types on its serial
line, lets it restart, switches it off, and looks at the disks afterwards."""
import hashlib
import json
import os
import random
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time

QEMU = {"aarch64": ["qemu-system-aarch64", "-machine", "virt", "-cpu", "cortex-a72"],
        "riscv64": ["qemu-system-riscv64", "-machine", "virt", "-cpu", "rv64", "-bios", "default"]}
PCI = {"aarch64": (0x10000000, 0x3EFF0000), "riscv64": (0x40000000, 0x7FFF0000)}      # arch_port.h
WORK = "build/gatelogs/port"
LONG = "A long file name.bin"
bad = 0


def arm(name, ok, what=""):
    global bad
    bad += not ok
    print("[portcheck] %s ok=%d%s" % (name, ok, "" if ok else " " + str(what)), flush=True)


def fat32(path, name, data):
    """One file in the root of an empty volume, written here because the CI job has no mkfs.fat."""
    sectors, reserved, fatsz = 80000, 32, 625            # 1 sector per cluster: FAT32 needs 65525 of them
    clusters = (len(data) + 511) // 512
    boot = struct.pack("<3s8sHBHBHHBHHHII", b"\xeb\x58\x90", b"PORTTEST", 512, 1, reserved, 2, 0, 0, 0xF8, 0,
                       32, 64, 0, sectors)
    boot += struct.pack("<IHHIHH12sBBBI11s8s", fatsz, 0, 0, 2, 1, 6, bytes(12), 0x80, 0, 0x29, 0x1260,
                        b"PORTTEST   ", b"FAT32   ")
    boot = boot.ljust(510, b"\0") + b"\x55\xaa"
    info = (struct.pack("<I", 0x41615252) + bytes(480) + struct.pack("<III", 0x61417272, 0xFFFFFFFF, 0xFFFFFFFF)
            ).ljust(508, b"\0") + b"\0\0\x55\xaa"
    fat = [0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF] + [i + 4 for i in range(clusters - 1)] + [0x0FFFFFFF]
    table = struct.pack("<%dI" % len(fat), *fat)
    short = b"ALONGF~1BIN"
    check = 0
    for c in short:
        check = ((check & 1) << 7) + (check >> 1) + c & 0xFF
    text = name.encode("utf-16-le") + b"\0\0"
    text += b"\xff" * (-len(text) % 26)
    parts = [text[i:i + 26] for i in range(0, len(text), 26)]
    root = b""
    for i in range(len(parts), 0, -1):
        p = parts[i - 1]
        root += struct.pack("<B10sBBB12sH4s", i | (0x40 if i == len(parts) else 0), p[:10], 0x0F, 0, check,
                            p[10:22], 0, p[22:])
    root += struct.pack("<11sBBBHHHHHHHI", short, 0x20, 0, 0, 0, 0x5A21, 0x5A21, 0, 0, 0x5A21, 3, len(data))
    with open(path, "wb") as f:
        f.truncate(sectors * 512)
        for at in (0, 6):
            f.seek(at * 512)
            f.write(boot + info)
        for k in range(2):
            f.seek((reserved + k * fatsz) * 512)
            f.write(table)
        f.seek((reserved + 2 * fatsz) * 512)
        f.write(root.ljust(512, b"\0") + data)


class NoShell(Exception):
    pass


class Machine:
    def __init__(self, arch, kernel, disks):
        self.log = os.path.join(WORK, "serial.log")
        self.qmp = os.path.join(tempfile.mkdtemp(), "qmp")
        cmd = QEMU[arch] + ["-m", "512M", "-smp", "1", "-kernel", kernel, "-append", "disktest", "-nodefaults",
                            "-display", "none", "-monitor", "none", "-serial", "stdio",
                            "-qmp", "unix:%s,server=on,wait=off" % self.qmp]
        for i, d in enumerate(disks):
            # The root disk answers 1000 times a second at most. A faster one can answer before the
            # thread that asked has gone to sleep, and then T4 shows nothing about waking it.
            cmd += ["-drive", "file=%s,if=none,format=raw,id=d%d%s" % (d, i, "" if i else ",throttling.iops-total=1000"),
                    "-device", "virtio-blk-pci,drive=d%d" % i]
        self.out = open(self.log, "wb")
        self.vm = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=self.out)
        self.at = 0

    def wait(self, pattern, seconds=60):
        """The match after everything that was waited for before, or None."""
        end = time.time() + seconds
        while True:
            over = self.vm.poll() is not None or time.time() > end
            with open(self.log, "rb") as f:
                m = re.compile(pattern).search(f.read().decode("latin-1").replace("\r", ""), self.at)
            if m:
                self.at = m.end()
                return m
            if over:
                return None
            time.sleep(0.1)

    def line(self, text):
        for c in text.encode() + b"\n":              # as a person types
            try:
                self.vm.stdin.write(bytes([c]))
                self.vm.stdin.flush()
            except OSError:
                return                               # the machine is gone: the arm that waits says so
            time.sleep(0.01)

    def ask(self, command):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(20)
            s.connect(self.qmp)
            f = s.makefile("rw")
            f.readline()
            for c in ("qmp_capabilities", command):
                f.write(json.dumps({"execute": c}) + "\n")
                f.flush()
                while True:
                    r = json.loads(f.readline())
                    if "return" in r or "error" in r:
                        break
            return r.get("return")

    def says(self, command, pattern, seconds=20):
        """Type a command and see its answer on a line of its own."""
        self.line(command)
        return self.wait(pattern, seconds) is not None


def windows(m, arch):
    """T1: QEMU's own view of where the devices' memory is."""
    lo, hi = PCI[arch]
    found, disks = [], 0
    for bus in m.ask("query-pci") or []:
        for d in bus["devices"]:
            disks += d["id"]["vendor"] == 0x1AF4
            found += [(r["address"], r["size"], d["slot"]) for r in d["regions"] if r["type"] == "memory"]
    found.sort()
    apart = all(a + n <= b for (a, n, _), (b, _, _) in zip(found, found[1:]))
    inside = all(lo <= a and a + n <= hi for a, n, _ in found)
    arm("T1 windows", disks == 2 and len(found) >= 4 and apart and inside, found)


def main():
    arch, kernel = sys.argv[1:]
    os.makedirs(WORK, exist_ok=True)
    rnd = random.Random(1260)
    data = [bytes(rnd.getrandbits(8) for _ in range(200000)) for _ in range(2)]
    want = [hashlib.sha256(d).hexdigest() for d in data]
    host, sfs, fat = (os.path.join(WORK, n) for n in ("host.bin", "root.img", "fat.img"))
    with open(host, "wb") as f:
        f.write(data[0])
    note = os.path.join(WORK, "note.txt")
    with open(note, "w") as f:
        f.write("written-by-the-host-1260\n")
    b = "build/%s/" % arch
    subprocess.run(["build/mkfs.sfs", sfs, "--blocks", "4096", "--file", "/INIT.ELF=" + b + "init.elf",
                    "--file", "/PRISM.ELF=" + b + "prism.elf", "--file", "/PORTTEST.ELF=" + b + "porttest.elf",
                    "--file", "/HOST.BIN=" + host, "--file", "/NOTE.TXT=" + note],
                   check=True, stdout=subprocess.DEVNULL)
    fat32(fat, LONG, data[1])

    m = Machine(arch, kernel, [sfs, fat])
    try:
        arm("T4 irq", m.wait(r"\[port\] T4 irq ok=1 \.", 60) is not None)
        windows(m, arch)
        m.at = 0
        if not m.wait(r"PRISM_READY", 60):
            arm("T5 shell", False, "it does not start; the arms behind it did not run")
            raise NoShell()
        arm("T5 shell",
            m.says("echo one-two-1260", r"(?m)^(prism> )*one-two-1260$") and
            m.says("cat /NOTE.TXT", r"written-by-the-host-1260") and
            m.says("cat /NOTE.TXT | cat", r"written-by-the-host-1260") and
            m.says("ls /", r"(?m)^(prism> )*HOST\.BIN$"))
        m.at = 0
        for name, h, key in (("T2 sfs", want[0], "T2 sfs"), ("T3 fat", want[1], "T3 fat")):
            r = m.wait(r"\[port\] %s fd=\d+ bytes=(\d+) sha256=(\w+) \." % key, 60)
            arm(name, r is not None and r.groups() == ("200000", h), r and r.groups())
        arm("T6 files", m.says("echo kept-by-port-1260 > /OUT.TXT", r"prism> ") and
            m.says("mv /OUT.TXT /KEPT.TXT", r"prism> ") and m.says("touch /GONE.TXT", r"prism> ") and
            m.says("rm /GONE.TXT", r"prism> ") and m.says("cat /KEPT.TXT", r"kept-by-port-1260"))
        m.line("run /PORTTEST.ELF x7")
        arm("T7 run", m.says("echo port-status=$?", r"port-status=7\b"))
        m.line("touch /GO.RESTART")
        again = m.wait(r"PRADYOS BOOT OK", 60) is not None and m.wait(r"PRISM_READY", 60) is not None
        kept = again and m.says("cat /KEPT.TXT", r"kept-by-port-1260")
        m.line("ls /")
        m.line("echo end-of-list-1260")              # other programs may write behind the prompt
        rest = m.wait(r"(?s)(.*?)end-of-list-1260", 20)
        arm("T8 restart", bool(again and kept and rest and "HOST.BIN" in rest.group(1) and "KEPT.TXT" in rest.group(1) and
                               "GONE.TXT" not in rest.group(1) and "OUT.TXT" not in rest.group(1)),
            (again, kept, rest and rest.group(1)))
        m.line("touch /GO.OFF")
        try:
            rc = m.vm.wait(30)
        except subprocess.TimeoutExpired:
            rc = "still running"
        r = subprocess.run(["build/sfs_readback", sfs, "KEPT.TXT"], capture_output=True)
        arm("T9 off", rc == 0 and r.stdout.strip() == b"kept-by-port-1260", (rc, r.stdout[:60], r.stderr[:60]))
    except NoShell:
        pass
    finally:
        if m.vm.poll() is None:
            m.vm.kill()
        m.out.close()
    with open(m.log, "rb") as f:
        text = f.read().decode("latin-1")
    arm("no stop", "] STOP: " not in text and "program ended" not in text)
    arm("nothing failed", " ok=0 " not in text)         # in the boot after the restart too
    if bad:
        print(text[-6000:])
    print("[portcheck] %s" % ("PASS" if not bad else "FAIL: %d" % bad))
    return 1 if bad else 0


sys.exit(main())
