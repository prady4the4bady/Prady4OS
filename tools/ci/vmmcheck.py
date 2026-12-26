#!/usr/bin/env python3
"""DDR-1249 section 8.3: smoke-vmm. Usage: vmmcheck.py <image>

Types on the serial console and reads the log. In the first boot a guest runs and
is saved. Then this checks the file, makes damaged copies of it and fills the
disk. In the second boot, on a machine with four processors and more features, the
copies must be refused and the guest must go on where it stopped."""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

LOG, FAT = "build/smoke-vmm-serial.log", "build/vmm-fat.img"
WORK = "build/gatelogs/vmm"
HEAD = "<8sIIQQ8I"                      # magic, version, size, bytes, pages, processor
RECORD = 8 + 4096
MIB = 32
TICK = re.compile(r"\[guest\] tick=(\d+) memory=(\d+) registers=(\d+) \.")


class Ended(Exception):
    pass


class Machine:
    def __init__(self, image, wanted, **env):
        self.tmp = tempfile.mkdtemp()
        keys = os.path.join(self.tmp, "keys")
        os.mkfifo(keys)
        open(LOG, "w").close()
        self.fifo = os.open(keys, os.O_RDWR)
        self.at = 0                             # how much of the log is judged
        self.seen = ""
        self.vm = subprocess.Popen(
            ["bash", "tools/qemu_runner/boot_test.sh", image],
            env=dict(os.environ, QEMU_SERIAL_IN=keys, QEMU_FAT_IMG=FAT, QEMU_NO_EXT4="1", SERIAL_LOG=LOG,
                     KEEP_SERIAL="1", EXTRA_SENTINEL=wanted, **env))

    def text(self):
        try:
            with open(LOG, "rb") as f:
                self.seen = f.read().decode("latin-1").replace("\r", "")
        except FileNotFoundError:               # a red boot: its log has another name now
            raise Ended()
        return self.seen

    def wait(self, pattern, seconds=60):
        """The match after everything that was waited for before, or None."""
        end = time.time() + seconds
        while time.time() < end:
            m = re.compile(pattern).search(self.text(), self.at)
            if m:
                self.at = m.end()
                return m
            if self.vm.poll() is not None:
                raise Ended()
            time.sleep(0.05)
        return None

    def keys(self, data):
        for c in data:                          # as a person does: the line has a small buffer
            os.write(self.fifo, bytes([c]))
            time.sleep(0.01)

    def line(self, text):
        self.keys(text.encode() + b"\n")

    def status(self, name):
        """What $? is. The shell's echo of the command has no digit there."""
        self.line("echo %s-status=$?" % name)
        m = self.wait(r"%s-status=(-?\d+)" % name, 20)
        return int(m.group(1)) if m else None

    def close(self):
        rc = self.vm.wait()
        os.close(self.fifo)
        shutil.rmtree(self.tmp)
        return rc


def put(path, name):
    subprocess.run(["mcopy", "-o", "-i", FAT, path, "::/" + name], check=True)


def made(name, data):
    path = os.path.join(WORK, name)
    with open(path, "wb") as f:
        f.write(data)
    put(path, name)


def fetch(name):
    path = os.path.join(WORK, name)
    if os.path.exists(path):
        os.unlink(path)
    r = subprocess.run(["mcopy", "-n", "-i", FAT, "::/" + name, path], stderr=subprocess.DEVNULL)
    if r.returncode or not os.path.exists(path):
        return None
    with open(path, "rb") as f:
        return f.read()


def free_bytes():
    out = subprocess.run(["mdir", "-i", FAT, "::/"], check=True, capture_output=True, text=True).stdout
    return int(re.search(r"([\d ]+) bytes free", out).group(1).replace(" ", ""))


def with_crc(body):
    return body + struct.pack("<I", zlib.crc32(body))


def bad_programs():
    with open("build/vmguest.elf", "rb") as f:
        elf = f.read()
    high = bytearray(elf)                       # where the segment goes: 1 MiB past the memory
    struct.pack_into("<Q", high, struct.unpack_from("<Q", elf, 32)[0] + 24, (MIB + 1) << 20)
    made("HIGH.ELF", bytes(high))
    made("SHORT.ELF", elf[:struct.unpack_from("<Q", elf, 32)[0] + 56 + 512])


def bad_files(data):
    """Everything but the first two has a CRC that is right."""
    size = struct.unpack_from("<I", data, 12)[0]
    body = data[:-4]
    made("FLIP.SAV", data[:size + 100 * RECORD + 777] + bytes([data[size + 100 * RECORD + 777] ^ 4])
         + data[size + 100 * RECORD + 778:])
    made("CUT.SAV", data[:size + 200 * RECORD])
    out = bytearray(body)
    struct.pack_into("<Q", out, len(body) - RECORD, MIB << 20)
    made("OUT.SAV", with_crc(bytes(out)))
    a, b = size + 10 * RECORD, size + 11 * RECORD
    made("ORDER.SAV", with_crc(body[:a] + body[b:b + RECORD] + body[a:b] + body[b + RECORD:]))
    cpu = bytearray(body)                       # CPUID 1, EDX bit 30: no processor has it now
    word = struct.calcsize("<8sIIQQ") + 4 * 4
    struct.pack_into("<I", cpu, word, struct.unpack_from("<I", body, word)[0] | 1 << 30)
    made("CPU.SAV", with_crc(bytes(cpu)))


class Checks(list):
    def add(self, name, ok, why=""):
        self.append((name, bool(ok), why))
        print("[vmm] %s: %s" % (name, "ok" if ok else "FAIL - %s" % (why,)), flush=True)
        return ok


def ticks(text):
    return [tuple(int(x) for x in m) for m in TICK.findall(text)]


def in_order(t):
    return bool(t) and all(a[1:] == (0, 0) for a in t) and [a[0] for a in t] == list(range(t[0][0], t[0][0] + len(t)))


def first(image, checks):
    put("build/vmguest.elf", "GUEST.ELF")
    bad_programs()
    m = Machine(image, "vmm-first-is-over", QEMU_CPU="qemu64,+npt")
    last = None
    try:
        m.wait(r"PRISM_READY", 120)
        time.sleep(1)
        m.line("run /VMM.ELF /GUEST.ELF")
        up = m.wait(r"\[guest\] up mib=%d \." % MIB)
        three = up and m.wait(r"tick=3 ")
        m.line("hello, guest")
        back = m.wait(r"\[guest\] line=1 HELLO, GUEST \.")
        m.keys(b"abc")
        m.wait(r"tick=\d+ ")
        m.keys(b"\x1ds")
        saved = m.wait(r"vmm: saved /GUEST\.SAV, (\d+) pages of (\d+)", 90)
        code = m.status("W2")
        t = ticks(m.text())
        last = t[-1][0] if t else None
        checks.add("W1 the guest runs and answers", up and three and back and in_order(t) and t[0][0] == 1,
                   (bool(up), bool(three), bool(back), t[-3:]))
        checks.add("W2 saved", saved and code == 0, (saved and saved.group(0), code))
        told = []
        for name, text in (("HIGH", "a segment is outside the memory or the file"),
                           ("SHORT", "a segment is outside the memory or the file")):
            m.line("run /VMM.ELF /%s.ELF" % name)
            ok = m.wait(r"vmm: %s: /%s\.ELF" % (text, name), 20)
            told.append((name, bool(ok), m.status("W5")))
        checks.add("W5 programs that do not fit", all(ok and c == 125 for _, ok, c in told), told)
        m.line("echo vmm-first-is-over")
    except Ended:
        checks.add("the first boot", False, "it ended early")
    return m.close() == 0 and last


def the_file(checks):
    data = fetch("GUEST.SAV")
    if not checks.add("W2 the file is there", data and len(data) > 1000, data and len(data)):
        return None
    magic, version, size, memory, pages = struct.unpack_from(HEAD, data)[:5]
    at = [struct.unpack_from("<Q", data, size + k * RECORD)[0] for k in range(min(pages, 40000))
          if size + k * RECORD + 8 <= len(data)]
    good = (magic == b"PRADYVM1" and version == 1 and memory == MIB << 20
            and len(data) == size + pages * RECORD + 4 and struct.unpack("<I", data[-4:])[0] == zlib.crc32(data[:-4])
            and at == sorted(set(at)))
    checks.add("W2 what is in the file", good, (magic, version, size, memory, pages, len(data)))
    need = set(range(0x400000, 0x800000, 4096))
    checks.add("W2 the pages in use, not the whole memory", need <= set(at) and pages < 1200, pages)
    return data if good else None


def second(image, checks, last):
    m = Machine(image, "vmm-second-is-over", QEMU_CPU="max", QEMU_SMP="4", QEMU_ONE_THREAD="1")
    try:
        m.wait(r"PRISM_READY", 120)
        time.sleep(1)
        told = []
        for name, text in (("FLIP", "the file is damaged"), ("CUT", "the file is damaged"),
                           ("OUT", "the file is damaged"), ("ORDER", "the file is damaged"),
                           ("CPU", "saved on another kind of processor")):
            m.line("run /VMM.ELF -r /%s.SAV" % name)
            ok = m.wait(r"vmm: ([^\n]*): /%s\.SAV|\[guest\]" % name, 60)
            told.append((name, ok and ok.group(1) == text, ok and ok.group(0), m.status("W4")))
        checks.add("W4 files that are wrong", all(ok and c == 125 for _, ok, _, c in told) and "[guest]" not in m.seen, told)

        def go_on():
            start = m.at
            m.line("run /VMM.ELF -r /GUEST.SAV")
            ok = m.wait(r"vmm: goes on with /GUEST\.SAV", 60) and m.wait(r"tick=%d " % (last + 4), 30)
            return start, ok
        start, ok = go_on()
        m.line("def")
        line = m.wait(r"\[guest\] line=2 ABCDEF \.", 20)
        t = ticks(m.text()[start:])
        checks.add("W3 it goes on after the reboot", ok and line and in_order(t) and t[0][0] == last + 1,
                   (last, bool(ok), bool(line), t[:4]))
        m.keys(b"\x1ds")
        refused = m.wait(r"vmm: cannot save to /GUEST\.SAV", 90)
        code = m.status("W7a")
        start, ok = go_on()
        t = ticks(m.text()[start:])
        checks.add("W7 a full disk leaves the older file", refused and code == 125 and ok and in_order(t)
                   and t[0][0] == last + 1, (bool(refused), code, bool(ok), t[:4]))
        m.line("")                              # the half line that was saved
        m.wait(r"\[guest\] line=2 ABC \.", 20)
        m.line("exit")
        m.wait(r"prism> ", 20)                  # until then the guest gets what is typed
        code = m.status("W5b")
        checks.add("W5 the guest's exit code", code == 42, code)
        m.line("run /VMM.ELF -r /GUEST.SAV")
        m.wait(r"tick=%d " % (last + 2), 60)
        m.keys(b"\x1dq")
        m.wait(r"vmm: stopped", 20)
        said = ["every byte arrives %d 0123456789 abcdefghijklmnopqrstuvwxyz" % k for k in range(3)]
        for s in said:
            m.line("echo " + s)
        heard = [bool(m.wait(r"(?:\n|> )%s\n" % s, 20)) for s in said]
        checks.add("W6 the shell afterwards", all(heard), heard)
        m.line("echo vmm-second-is-over")
    except Ended:
        checks.add("the second boot", False, "it ended early")
    return m.close() == 0


def main():
    checks = Checks()
    os.makedirs(WORK, exist_ok=True)
    shutil.copyfile("build/fat.img", FAT)
    last = first(sys.argv[1], checks)
    ok = bool(last)
    data = the_file(checks) if ok else None
    if data:
        bad_files(data)
        spare = free_bytes() - (2 << 20)        # too little for one more
        if spare > 0:
            made("FILL.BIN", bytes(spare))
        ok = second(sys.argv[1], checks, last)
    ok = ok and data and all(c[1] for c in checks)
    print("[vmm] %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
