#!/usr/bin/env python3
"""DDR-1244, gate smoke-battery.
  battcheck.py <image>       boot; be the embedded controller on a serial port
  battcheck.py <image> desktop   the same for a sleep and for the desktop's symbol
  battcheck.py host <prog>   run tools/ci/amltest.c: Intel's results, random changes
  battcheck.py aml <out>     the table as a file
  battcheck.py hex <aml> <out>   tools/ci/battery.hex, hostile.hex from the compiled .asl
  battcheck.py ref           tools/ci/battery.ref from Intel's acpiexec

user/batterytest.c prints "PRADYOS_BAT_STEP n=<n> ." and waits until it sees the
values of that step. boot_test.sh judges its lines from EXTRA_SENTINEL. The kernel
sends a read as an address and a write as address and value; the command bytes go to
a port that nobody listens at, so they come from QEMU's trace."""
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

HEX, REF, HOSTILE = "tools/ci/battery.hex", "tools/ci/battery.ref", "tools/ci/hostile.hex"
LOG, TRACE = "build/gatelogs/smoke-battery-serial.log", "build/gatelogs/battery-trace.log"
ECHO, NOTE, DSGN, VOLT = 0x0C, 0x0D, 8, 10
IN, MAINS, DISCHARGING, CHARGING = 1, 2, 16, 32
CHANGES = 5000                      # for each of the two widths


def table(name=HEX):
    with open(name) as f:
        return bytes.fromhex(f.read())


def as_dsdt(aml, revision):
    """The same table as a DSDT; its revision says how wide an integer is."""
    b = bytearray(b"DSDT" + aml[4:8] + bytes([revision, 0]) + aml[10:])
    b[9] = -sum(b) & 255
    return bytes(b)


def write(path, data):
    with open(path, "wb") as f:
        f.write(data)
    return path


# ---- on the build machine ---------------------------------------------------

def intel(raw):
    """acpiexec's output as {name: value}, values written as amltest.c does."""
    out, name, stack, buf = {}, None, [], None
    for line in raw.split("\n"):
        m = re.match(r"- execute (\S+)", line)
        if m:
            name, stack = m[1], []
            continue
        m = re.match(r"( *)\[(\w+)\]\s*(.*)", line)
        if m and name:
            depth, kind, rest = len(m[1]), m[2], m[3]
            data = re.search(r"0000: ((?:[0-9A-F]{2} )+)", rest)
            value = {"Package": [], "Buffer": ("<", data[1].split() if data else [])}.get(kind)
            if value is None:
                value = rest.split("= ", 1)[1]
                if kind == "Integer":
                    value = "%X" % int(value, 16)
            buf = value[1] if kind == "Buffer" else None
            while stack and stack[-1][0] >= depth:
                stack.pop()
            if stack:
                stack[-1][1].append(value)
            elif name not in out:
                out[name] = value
            if kind == "Package":
                stack.append((depth, value))
            continue
        m = re.match(r" +[0-9A-F]{4}: ((?:[0-9A-F]{2} )+)", line)
        if m and buf is not None:
            buf += m[1].split()

    def text(v):
        if isinstance(v, list):
            return "{%s}" % ", ".join(text(x) for x in v)
        return "<%s>" % " ".join(v[1]) if isinstance(v, tuple) else v
    return {k: text(v) for k, v in out.items()}


def names():
    with open("tools/ci/battery.asl") as f:
        return ["\\" + n for n in re.findall(r"Method \((T\d+),", f.read())]


def make_ref():
    lines = []
    for bits, revision in ((32, 1), (64, 2)):
        path = write("build/battery-%d.aml" % bits, as_dsdt(table(), revision))
        raw = subprocess.run(["acpiexec", "-da", path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             input="".join("execute %s\n" % n for n in names()) + "quit\n", text=True).stdout
        got = intel(raw)
        for n in names():
            v = got.get(n, "error")
            if bits == 32:                      # it leaves unused upper bits in results
                v = re.sub(r"\bFFFFFFFF([0-9A-F]{8})\b", r"\1", v)
            lines.append("%d %s = %s\n" % (bits, n, v))
    with open(REF, "w") as f:
        f.writelines(lines)


# The specification allows a store to DerefOf (Local0). Intel's program does not: it
# reports an error and goes on without the store.
ALLOWED = {"\\T035": "{6}"}


def host(prog):
    bad, count, tables = 0, 0, {}
    with open(REF) as f:
        ref = [re.match(r"(\d+) (\S+) = (.*)", line).groups() for line in f]
    for bits, revision in ((32, 1), (64, 2)):
        path = tables[bits] = write("build/battery-%d.aml" % bits, as_dsdt(table(), revision))
        out = subprocess.run([prog, "run", path, "--"] + names(), stdout=subprocess.PIPE, text=True)
        got = dict(re.findall(r"^(\S+) = (.*)$", out.stdout, re.M))
        for _, n, want in [r for r in ref if int(r[0]) == bits]:
            count += 1
            want = ALLOWED.get(n, want)
            if got.get(n) != want:
                bad += 1
                print("[battery] %d bit %s\n  is   %s\n  want %s" % (bits, n, got.get(n), want))
        if out.returncode or "blocks: 0 more" not in out.stdout or " errors=0" not in out.stdout:
            bad += 1
            print("[battery] FAIL - exit %d:\n%s" % (out.returncode, out.stdout[-400:]))
    print("[battery] %d results compared with Intel's, %d bad" % (count, bad), flush=True)
    # Name (XBUF, Buffer (Ones) {1 ... 9}): a size that wraps round when one is added (section 10)
    path = write("build/battery-ones.aml",
                 as_dsdt(bytes(36) + b"\x08XBUF\x11\x0b\xff" + bytes(range(1, 10)), 2))
    out = subprocess.run([prog, "run", path], stdout=subprocess.PIPE, text=True)
    if out.returncode or " load=-12 " not in out.stdout:
        bad += 1
        print("[battery] FAIL - a buffer of 2^64 - 1 bytes: exit %d:\n%s" % (out.returncode, out.stdout[-400:]))
    # hostile.asl (section 11): each alone, so that one failure does not hide another
    path = write("build/battery-hostile.aml", as_dsdt(table(HOSTILE), 2))
    for what, name, want in (("a store whose conversion replaces the object", "\\UAF_", "error -22"),
                             ("index fields in index fields", "\\NEST", "error -110"),
                             ("a region at the end of the address space", "\\WRAP", "error -34")):
        try:
            out = subprocess.run([prog, "one", path, "--", name], stdout=subprocess.PIPE, text=True, timeout=60)
            good, said = out.returncode == 0 and out.stdout.endswith("\n%s = %s\n" % (name, want)), out.stdout
        except subprocess.TimeoutExpired:
            good, said = False, "no end after 60 s"
        print("[battery] %s: %s" % (what, "ok" if good else "FAIL - want %s, got:\n%s" % (want, said[-300:])), flush=True)
        bad += not good
    runs = [subprocess.Popen([prog, "fuzz", str(CHANGES), str(1000000 * bits), path])
            for bits, path in tables.items()]
    bad += sum(1 for r in runs if r.wait())
    print("[battery] host test: %s" % ("FAIL" if bad or count != 2 * len(names()) else "PASS"))
    sys.exit(1 if bad or count != 2 * len(names()) else 0)


# ---- the boot ---------------------------------------------------------------

class Controller(threading.Thread):
    """The other end of the serial line."""

    def __init__(self, path):
        super().__init__(daemon=True)
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path)
        self.regs, self.silent = bytearray(256), False
        self.reads = self.writes = self.wrong = 0
        self.notes = []                         # (time, value) from _PTS and _WAK
        self.step(1)

    def step(self, n):
        #      flags              mode rate  left  full
        flags, mode, rate, left, full = {
            1: (IN | DISCHARGING, 0, 1500, 3000, 4000),
            2: (IN | MAINS | CHARGING, 0, 1000, 3500, 4000),
            3: (MAINS, 0, 0, 0, 0),
            5: (IN | MAINS, 0, 0, 4000, 4000),
            6: (IN | MAINS, 0, 0, 4000, 4000),
            21: (IN | MAINS | CHARGING, 0, 1000, 3500, 4000),
            22: (IN | DISCHARGING, 0, 1000, 340, 4000),
            23: (IN | DISCHARGING, 0, 1000, 2000, 4000),
        }.get(n, (IN | DISCHARGING, 0, 1500, 3000, 4000))
        if n in (7, 9, 11, 13, 15):
            mode = (n - 5) // 2
        new = bytearray(self.regs)
        new[0], new[1] = flags, mode
        for at, v in ((2, rate), (4, left), (6, full), (DSGN, 5000 + n), (VOLT, 11400)):
            new[at:at + 2] = v.to_bytes(2, "little")
        self.regs = new
        if self.silent:
            self.s.send(b"\xee")            # a late answer: nobody must take it for the next
        self.silent = n == 5

    def run(self):
        written = None
        while True:
            try:
                got = self.s.recv(64)
            except OSError:
                return
            if not got:
                return
            for b in got:
                if written is not None:
                    self.writes += 1
                    if written == NOTE:
                        self.notes.append((time.time(), b))
                    else:
                        self.wrong += b != ~self.regs[VOLT] & 255
                    written = None
                elif b in (ECHO, NOTE):
                    written = b
                else:
                    self.reads += 1
                    if not self.silent:
                        self.s.send(self.regs[b:b + 1])


def symbol(percent, mains, red):
    """What render_battery() in user/compositor.c draws: per row the mains bar, the rest."""
    grey, dark, green, bar = b"\xe0\xe0\xe0", b"\x20\x20\x20", b"\x40\xe0\x40", b"\xe0\xe0\x40"
    full, rows = percent * 40 // 100, []
    for y in range(12):
        inside = dark * 42
        if 2 <= y < 10:
            inside = dark + (b"\xe0\x40\x40" if red else green) * full + dark * (41 - full)
        rows.append((bar if mains else None, grey * 44 if y in (0, 11) else grey + inside + grey))
    return rows


class Desktop:
    """B10 to B13: what the controller says next, when the desktop shows the last."""
    STEPS = [(21, 87, 1), (22, 8, 0), (5, 255, 2), (23, 50, 0)]

    def __init__(self):
        self.at, self.checks = -1, []

    def look(self, text, ec, qmp):
        qmp.cmd("query-status")                         # events come with an answer
        if self.at < 0:
            if b"PRADYOS_BAT_B10 " not in text:
                return
            self.slept(ec, qmp)
        elif self.at < len(self.STEPS):
            _, percent, mains = self.STEPS[self.at]
            m = re.findall(rb"PRADYOS_DESK_BATTERY percent=(\d+) mains=(\d) quick=\d x=(\d+) y=(\d+)", text)
            if not m or [int(v) for v in m[-1][:2]] != [percent, mains]:
                return
            if self.at < 2:
                self.picture(qmp, percent, mains, int(m[-1][2]), int(m[-1][3]))
        self.at += 1
        if self.at < len(self.STEPS):
            ec.step(self.STEPS[self.at][0])

    def slept(self, ec, qmp):
        at = {n: [e["timestamp"]["seconds"] + e["timestamp"]["microseconds"] / 1e6
                  for e in qmp.events if e["event"] == n] for n in ("SUSPEND", "WAKEUP")}
        notes = [v for _, v in ec.notes]
        ok = notes == [0x13, 0x23] and len(at["SUSPEND"]) == len(at["WAKEUP"]) == 1 \
            and ec.notes[0][0] < at["SUSPEND"][0] and ec.notes[1][0] > at["WAKEUP"][0]
        self.checks.append(("B10 _PTS and _WAK", ok, "%s, events %s" % (ec.notes, at)))

    def picture(self, qmp, percent, mains, x, y):
        from dispcheck import ppm
        name = "B1%d" % (self.at + 1)
        path = os.path.abspath("build/gatelogs/battery-%s.ppm" % name)
        time.sleep(1)
        qmp.cmd("screendump", filename=path, device="gpu0", head=0)
        (w, _), pic = ppm(path)
        bad = 0
        for row, (bar, frame) in enumerate(symbol(percent, mains, percent <= 10 and not mains)):
            left = ((y + row) * w + x) * 3
            is_bar = pic[left - 18:left - 9] == b"\xe0\xe0\x40" * 3
            bad += pic[left:left + len(frame)] != frame or is_bar != bool(bar)
        self.checks.append(("%s the symbol at %d %%" % (name, percent), not bad,
                            "%d rows wrong, see %s" % (bad, path)))


def boot(image, desktop=None):
    from dispcheck import Qmp
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    line, sock = os.path.join(tmp, "ec"), os.path.join(tmp, "qmp")
    open(LOG, "w").close()
    write("build/battery.aml", table())
    env = dict(os.environ, QEMU_BATTERY=line, QEMU_GATE_TRACE=TRACE, QEMU_GATE_QMP=sock,
               SERIAL_LOG=LOG, KEEP_SERIAL="1")
    run = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", image], env=env)
    ec, seen, fail, memory = None, 1, 0, None
    try:
        while run.poll() is None and not (os.path.exists(line) and os.path.exists(sock)):
            time.sleep(0.05)
        if run.poll() is None:
            ec = Controller(line)
            ec.start()
            qmp = Qmp(sock)
        while run.poll() is None:
            with open(LOG, "rb") as f:
                text = f.read()
            for n in [int(n) for n in re.findall(rb"PRADYOS_BAT_STEP n=(\d+) \.", text) if int(n) > seen]:
                seen = n
                ec.step(n)
                if n == 10:                     # the method has tried to write there
                    memory = qmp.cmd("human-monitor-command", **{"command-line": "xp /1wx 0xf00000"}).split()[1]
            if desktop:
                desktop.look(text, ec, qmp)
            time.sleep(0.05)
    except FileNotFoundError:
        pass                                    # a red boot: its log has another name now
    except (OSError, RuntimeError, ValueError) as e:
        if desktop and desktop.at < 3 or not desktop and seen != 16:
            print("[battery] FAIL - %s" % e)
            fail = 1
    rc = run.wait()
    for path in (line, sock):
        if os.path.exists(path):
            os.unlink(path)
    os.rmdir(tmp)
    with open(TRACE) as f:
        sent = re.findall(r"serial_write.* addr 0x05 val 0x(\w+)", f.read())
    checks = [("B1 every step came", seen == 16, "the last was %d" % seen)]
    if desktop:
        checks = desktop.checks + [("B11 both pictures", len(desktop.checks) == 3, "no")]
    if ec:
        checks += [("B4 the controller's commands", ec.reads and ec.writes and set(sent) == {"80", "81"}
                    and sent.count("80") == ec.reads and sent.count("81") == ec.writes,
                    "%d reads and %d writes came, the commands were %s" % (ec.reads, ec.writes,
                     {v: sent.count(v) for v in set(sent)})),
                   ("B4 what was written", not ec.wrong, "%d of %d wrong" % (ec.wrong, ec.writes))]
    if not desktop:
        checks.append(("B6 the kernel's memory", memory not in (None, "0x5a5a5a5a"), str(memory)))
    for what, ok, err in checks:
        print("[battery] %s: %s" % (what, "ok" if ok else "FAIL - " + err), flush=True)
        fail |= not ok
    if rc or fail:
        sys.exit(rc or 1)
    print("[battery] PASS")


def main():
    if sys.argv[1] == "host":
        host(sys.argv[2])
    elif sys.argv[1] == "aml":
        write(sys.argv[2], table())
    elif sys.argv[1] == "ref":
        make_ref()
    elif sys.argv[1] == "hex":
        with open(sys.argv[2], "rb") as f, open(sys.argv[3], "w") as out:
            data = f.read()
            out.writelines(data[i:i + 32].hex() + "\n" for i in range(0, len(data), 32))
    else:
        boot(sys.argv[1], Desktop() if sys.argv[2:] == ["desktop"] else None)


main()
