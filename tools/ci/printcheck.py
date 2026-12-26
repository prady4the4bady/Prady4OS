#!/usr/bin/env python3
"""DDR-1247: the printer of smoke-print. Usage: printcheck.py <image>

Boots twice. In the first boot this types `print` commands on the serial console
and is the printer: an IPP server on the host, which reads the requests by its own
code, decodes the PWG raster and compares every dot with a page that it draws
itself. What it does wrong on purpose depends on how many jobs are over, which it
reads from the serial log. In the second boot the printer is not on the allowlist."""
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

LOG = "build/smoke-print-serial.log"
FAT, ROOT = "build/print-fat.img", "build/print-root.img"
A4 = dict(media="iso_a4_210x297mm", w=21000, h=29700, pt=(595, 842), dpi=300, colors=1)
LETTER = dict(media="na_letter_8.5x11in", w=21590, h=27940, pt=(612, 792), dpi=600, colors=3)

TEXT = ("PRADYOS prints this page.\n"
        "a\tb\tc\n"
        "1234567\t8\n12345678\t9\n"
        + "".join(chr(c) for c in range(32, 127)) + " and what is right of column 80\n"
        + "x" * 78 + "\ty\n"
        "Grüße, ¡señor! 日本 🖨 .\r\n"
        + "".join("line %d of many\n" % n for n in range(1, 90))
        + "a short page\n\f\tthe last page, without an end of line").encode()
SHORT = b"one line\n"
JPEG = b"\xff\xd8\xff\xe0\x00\x10JFIF\x00" + bytes((n * 7 + (n >> 8)) & 255 for n in range(70001)) + b"\xff\xd9"
FILES = {"LETTER.TXT": TEXT, "SHORT.TXT": SHORT, "PHOTO.JPG": JPEG,
         "PAPER.PDF": b"%PDF-1.7\nnot for this printer\n", "ZERO.BIN": b"text\0text\n"}
JOBS = ["LETTER.TXT", "PHOTO.JPG", "PAPER.PDF", "ZERO.BIN", "LETTER.TXT", "LETTER.TXT",
        "SHORT.TXT", "SHORT.TXT", "SHORT.TXT"]
KIND = {"TXT": "image/pwg-raster", "JPG": "image/jpeg"}


# ---- the page as it must look ----
def font():
    with open("user/print_font.h") as f:
        text = f.read()
    rows = [int(x, 16) for x in re.findall(r"0x[0-9a-f]+", text[text.index("print_rows["):])]
    glyphs = []
    for fresh, first in re.findall(r"\{ (0x[0-9a-f]+), (\d+) \}", text):
        glyph, row, at = [], 0, int(first)
        for y in range(50):
            if int(fresh, 16) >> y & 1:
                row, at = rows[at], at + 1
            glyph.append(bytes(row >> x & 1 for x in range(27)))
        glyphs.append(glyph)
    return glyphs


def layout(data, cols, rows):
    """Pages of lines of glyph numbers (0 is a space)."""
    pages, page, line = [], None, None

    def room():
        nonlocal page, line
        if page is not None and len(page) > rows:
            pages.append(page[:rows])
            page = None
        if page is None:
            line = []
            page = [line]
    for c in data.decode("utf-8"):
        if c == "\f":
            if page is None:
                room()
            pages.append(page[:rows])
            page = None
            continue
        if c != "\n" and ord(c) < 32 and c != "\t":
            continue
        room()
        if c == "\n":
            line = []
            page.append(line)
        elif c == "\t":
            line += [0] * (min(cols, (len(line) // 8 + 1) * 8) - len(line))
        else:
            if len(line) == cols:
                line = []
                page.append(line)
                room()
            line.append(ord(c) - 32 if ord(c) < 127 else 95)
    if page is None and not pages:
        room()
    if page is not None:                        # a last line end starts no new page
        pages.append(page[:rows])
    return pages


def raster(doc, paper, data, glyphs):
    """'' if `doc` shows exactly `data`, else what is wrong."""
    dpi, scale, colors = paper["dpi"], paper["dpi"] // 300, paper["colors"]
    w, h = paper["w"] * dpi // 2540, paper["h"] * dpi // 2540
    wide = w // scale
    cols, rows = min(80, (wide - 300) // 27), (h // scale - 300) // 50
    want = layout(data, cols, rows)
    if doc[:4] != b"RaS2":
        return "no PWG raster"
    at = 4
    for n, page in enumerate(want):
        head = doc[at:at + 1796]
        at += 1796
        if len(head) < 1796:
            return "%d pages, not %d" % (n, len(want))
        num = {o: struct.unpack_from(">I", head, o)[0] for o in range(256, 484, 4)}
        # PWG 5102.4 table 3: resolution, copies, page in points, size in dots, bits
        # per color and dot, bytes per line, color space (18 sGray, 19 sRGB), colors
        must = {276: dpi, 280: dpi, 340: 1, 352: paper["pt"][0], 356: paper["pt"][1], 372: w, 376: h,
                384: 8, 388: 8 * colors, 392: w * colors, 396: 0, 400: 18 if colors == 1 else 19,
                420: colors, 452: len(want)}
        for o, v in must.items():
            if num[o] != v:
                return "page %d: header field %d is %d, not %d" % (n + 1, o, num[o], v)
        if head[:10] != b"PwgRaster\0":
            return "page %d has no PwgRaster header" % (n + 1)
        y, white, shown = 0, bytes(wide), {}

        def dots(base):
            """The line `base` at 300 dpi, 1 is black."""
            row, sub = divmod(base - 150, 50)
            if base < 150 or row >= min(rows, len(page)) or not page[row]:
                return white
            if (row, sub) not in shown:
                left = bytes(150) + b"".join(glyphs[g][sub] for g in page[row])
                shown[row, sub] = left + bytes(wide - len(left))
            return shown[row, sub]
        while y < h:
            same, at = doc[at] + 1 if at < len(doc) else 0, at + 1
            line = bytearray()
            while len(line) < w * colors:
                if at >= len(doc):
                    return "page %d ends in line %d" % (n + 1, y)
                k = doc[at]
                if k < 128:
                    line += doc[at + 1:at + 1 + colors] * (k + 1)
                    at += 1 + colors
                else:
                    line += doc[at + 1:at + 1 + (257 - k) * colors]
                    at += 1 + (257 - k) * colors
            if len(line) != w * colors:
                return "page %d line %d is too long" % (n + 1, y)
            for k in range(1, colors):
                if line[k::colors] != line[::colors]:
                    return "page %d line %d has colors" % (n + 1, y)
            one = bytes(line[::colors])
            if set(one) - {0, 255}:
                return "page %d line %d has gray dots" % (n + 1, y)
            ink = one.translate(bytes([1]) + bytes(255))
            for base in range(y // scale, (y + same - 1) // scale + 1):
                expect = dots(min(base, h // scale - 1) if base * scale < h else base)
                big = expect if scale == 1 else b"".join(bytes([d]) * scale for d in expect)
                if ink != big + bytes(w - len(big)):
                    return "page %d line %d has wrong dots" % (n + 1, y)
            y += same
        if y != h:
            return "page %d has %d lines, not %d" % (n + 1, y, h)
    return "" if at == len(doc) else "%d bytes after page %d" % (len(doc) - at, len(want))


# ---- the printer ----
OPS = {2: "Print", 5: "Create", 6: "Send", 8: "Cancel", 9: "Get-Job", 11: "Get-Printer"}


def attrs(b):
    """[(group, tag, name, value)] and what follows; ValueError if it is damaged."""
    out, at, group, name = [], 0, None, None
    while True:
        if at >= len(b):
            raise ValueError("no end")
        tag, at = b[at], at + 1
        if tag == 3:
            return out, b[at:]
        if tag < 16:
            group = tag
            continue
        part = []
        for _ in range(2):
            n = struct.unpack(">H", b[at:at + 2])[0]
            if at + 2 + n > len(b):
                raise ValueError("a length")
            part.append(b[at + 2:at + 2 + n])
            at += 2 + n
        name = part[0].decode() or name
        out.append((group, tag, name, part[1]))


def attr(tag, name, *values):
    b = b""
    for k, v in enumerate(values):
        nm = b"" if k else name.encode()
        v = v if isinstance(v, bytes) else v.encode() if isinstance(v, str) else struct.pack(">I", v)
        b += struct.pack(">BH", tag, len(nm)) + nm + struct.pack(">H", len(v)) + v
    return b


class Printer(threading.Thread):
    def __init__(self, port, over):
        super().__init__(daemon=True)
        self.over = over                        # how many jobs are done or bad
        self.s = socket.socket()
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.s.bind(("127.0.0.1", port))
        self.port = self.s.getsockname()[1]
        self.uri = "ipp://10.0.2.2:%d/ipp/print" % self.port
        self.jobs, self.faults, self.calls, self.met = [], [], 0, 0
        self.broke = self.insane = False

    def run(self):
        self.s.listen(8)
        while True:
            c, _ = self.s.accept()
            self.met += 1
            c.settimeout(60)
            try:
                self.serve(c)
            except (OSError, ValueError, struct.error, IndexError, UnicodeDecodeError) as e:
                self.faults.append("request %d: %r" % (self.met, e))
            c.close()

    def fault(self, ok, what):
        if not ok:
            self.faults.append("request %d: %s" % (self.met, what))

    def serve(self, c):
        nth = self.over()                       # 0 for the first job
        b = b""
        while b"\r\n\r\n" not in b:
            more = c.recv(65536)
            if not more:
                raise ValueError("it ends in the header")
            b += more
        head, b = b.split(b"\r\n\r\n", 1)
        lines = head.decode().split("\r\n")
        field = {k.lower(): v for k, v in (s.split(": ", 1) for s in lines[1:])}
        self.fault(lines[0] == "POST /ipp/print HTTP/1.1", lines[0])
        self.fault(field.get("host") == "10.0.2.2:%d" % self.port, "host")
        self.fault(field.get("content-type") == "application/ipp", "content type")
        size = int(field["content-length"])
        while len(b) < size:
            if nth == 5 and not self.broke and len(b) > 30000:
                self.broke = True               # P6: in the middle of the document
                c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                return
            more = c.recv(65536)
            if not more:
                raise ValueError("%d bytes of %d" % (len(b), size))
            b += more
        self.fault(len(b) == size, "more bytes than announced")
        version, op, ident = struct.unpack(">HHI", b[:8])
        found, doc = attrs(b[8:])
        first = [(t, n, v) for g, t, n, v in found if g == 1]
        val = {n: v for _, n, v in first}
        self.fault(version == 0x200 and ident and OPS.get(op), "version %x op %x id %d" % (version, op, ident))
        self.fault(first[0] == (0x47, "attributes-charset", b"utf-8"), "charset")
        self.fault(first[1] == (0x48, "attributes-natural-language", b"en"), "language")
        self.fault(first[2] == (0x45, "printer-uri", self.uri.encode()), "uri")
        self.answer(c, nth, *self.act(OPS.get(op), nth, val, doc), ident)

    def act(self, op, nth, val, doc):
        paper = A4 if nth < 4 else LETTER
        if op == "Get-Printer":
            res = struct.pack(">IIB", paper["dpi"], paper["dpi"], 3)
            empty = self.jobs and self.jobs[-1]["empty"] > 0
            return 0, 4, attr(0x49, "document-format-supported", "application/octet-stream", "image/jpeg",
                              "image/pwg-raster") \
                + attr(0x44, "media-default", paper["media"]) \
                + attr(0x44, "pwg-raster-document-type-supported",
                       *(["black_1", "sgray_8"] if paper["colors"] == 1 else ["srgb_8", "srgb_16"])) \
                + attr(0x32, "pwg-raster-document-resolution-supported", res) \
                + attr(0x22, "printer-is-accepting-jobs", b"\1") \
                + attr(0x44, "printer-state-reasons", "media-empty-error" if empty else "none")
        if op == "Create":
            self.jobs.append(dict(id=100 + len(self.jobs), name=val["job-name"].decode(), nth=nth, doc=None,
                                  polls=0, empty=3 if nth == 8 else 0, state=3, paper=paper, seen=None))
            return self.told(self.jobs[-1])
        job = [j for j in self.jobs if j["id"] == struct.unpack(">I", val["job-id"])[0]][0]
        if op == "Send":
            self.fault(job["doc"] is None and job["state"] == 3, "a second document for %s" % job["name"])
            self.fault(val.get("last-document") == b"\1", "last-document")
            job.update(doc=doc, format=val["document-format"].decode(), state=5)
        elif op == "Cancel":
            if job["state"] >= 7:
                return 0x404, 0, b""
            job["state"] = 7
        elif op == "Get-Job" and job["state"] in (5, 6):
            job["polls"] += 1
            if job["empty"]:                    # P9
                job["state"] = 6
                job["empty"] -= 1
                if job["empty"] == 1:
                    job["seen"] = spool()
            else:
                job["state"] = 5 if job["polls"] == 1 else 9
                job["over"] = self.over()
        return self.told(job)

    @staticmethod
    def told(job):
        return 0, 2, attr(0x21, "job-id", job["id"]) + attr(0x23, "job-state", job["state"])

    def answer(self, c, nth, status, group, more, ident):
        b = struct.pack(">HHIB", 0x200, status, ident, 1) + attr(0x47, "attributes-charset", "utf-8") \
            + attr(0x48, "attributes-natural-language", "en")
        if nth == 7 and not self.insane:        # P8: a value that is longer than the answer
            self.insane = True
            b += b"\4" + struct.pack(">BH", 0x44, 13) + b"media-default" + struct.pack(">H", 0xfff0) + b"iso_a4"
        else:
            b += (bytes([group]) + more if group else b"") + b"\3"
        ok = b"HTTP/1.1 200 OK\r\nContent-Type: application/ipp\r\n"
        if nth != 6:
            c.sendall(ok + b"Content-Length: %d\r\n\r\n" % len(b) + b)
            return
        parts = [b[k:k + 23] for k in range(0, len(b), 23)]     # P7
        b = b"HTTP/1.1 100 Continue\r\n\r\n" + ok + b"Transfer-Encoding: chunked\r\n\r\n" \
            + b"".join(b"%X\r\n%s\r\n" % (len(p), p) for p in parts) + b"0\r\n\r\n"
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        for k in range(len(b)):
            c.sendall(b[k:k + 1])
            time.sleep(0.0005)


# ---- the machine ----
def run(*cmd):
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)


def spool():
    """The names in the folder, from the disk image."""
    out = subprocess.run(["mdir", "-b", "-i", FAT, "::/SPOOL"], capture_output=True, text=True).stdout
    return sorted(line.rsplit("/", 1)[1].strip() for line in out.split("\n") if "/SPOOL/" in line)


def disks(port, allowed):
    run("cp", "--sparse=always", "build/fat.img", FAT)
    with tempfile.TemporaryDirectory() as d:
        for name, data in dict(FILES, **{"PRINTER.CFG": b"# the printer\nprinter=ipp://10.0.2.2:%d/ipp/print\n"
                                         % port}).items():
            with open(os.path.join(d, name), "wb") as f:
                f.write(data)
            run("mcopy", "-i", FAT, os.path.join(d, name), "::/" + name)
        cfg = os.path.join(d, "config")
        with open(cfg, "w") as f:
            f.write("mode=sovereign\ntask=verify-boot-chain\nslot=0\nnet=10.0.2.2:%d\n" % allowed)
        run("build/mkfs.sfs", ROOT, "--blocks", "4096", "--file", "/etc/aether/config=" + cfg)


def lines():
    with open(LOG, "rb") as f:
        return [m.decode("latin-1") for m in re.findall(rb"PRADYOS_PRINT ([^\r\n]*)", f.read())]


def boot(image, wanted, drive):
    """drive(type) runs beside the machine until it returns True or the boot ends."""
    tmp = tempfile.mkdtemp()                    # a socket path has at most 107 bytes
    keys, sock = os.path.join(tmp, "keys"), os.path.join(tmp, "qmp")
    os.mkfifo(keys)
    open(LOG, "w").close()
    env = dict(os.environ, QEMU_SERIAL_IN=keys, QEMU_QMP_DIAG="1", QEMU_FAT_IMG=FAT, QEMU_SFSROOT="1", QEMU_SFSROOT_IMG=ROOT,
               QEMU_NO_EXT4="1", SERIAL_LOG=LOG, KEEP_SERIAL="1", EXTRA_SENTINEL=wanted, QEMU_GATE_QMP=sock)
    typed = os.open(keys, os.O_RDWR)
    vm = subprocess.Popen(["bash", "tools/qemu_runner/boot_test.sh", image], env=env)

    def type_line(text):
        for c in text.encode() + b"\n":         # as a person does: the line has a small buffer
            os.write(typed, bytes([c]))
            time.sleep(0.01)
        time.sleep(0.3)
    try:
        while vm.poll() is None:
            with open(LOG, "rb") as f:
                up = b"PRISM_READY" in f.read()
            if up and "- ready ." in lines():
                break
            time.sleep(0.1)
        while vm.poll() is None and not drive(type_line):
            time.sleep(0.1)
    except FileNotFoundError:
        pass                                    # a red boot: its log has another name now
    rc = vm.wait()
    os.close(typed)
    for path in (keys, sock):
        if os.path.exists(path):
            os.unlink(path)
    os.rmdir(tmp)
    return rc


def over():
    try:
        return sum(1 for s in lines() if re.match(r"P\d{5}\.JOB (done|bad)", s))
    except FileNotFoundError:
        return 0


def first(image, glyphs):
    printer = Printer(0, over)
    disks(printer.port, printer.port)
    state = dict(typed=False, on=False, end=None, seen=[])

    def drive(type_line):
        if not state["typed"]:
            state["typed"] = True
            for name in JOBS:
                type_line("print /" + name)
        state["seen"] = lines()
        if not state["on"] and "P00001.JOB wait: it is not reachable" in state["seen"]:
            state["on"] = True                  # P5: now somebody listens
            printer.start()
        if over() < len(JOBS):
            return False
        type_line("ls /SPOOL")
        type_line("echo print-gate-is-over")
        return True
    rc = boot(image, "print-gate-is-over", drive)
    seen, jobs = state["seen"], printer.jobs
    real = [j for j in jobs if j["doc"] is not None]
    by = {j["nth"]: j for j in real}
    checks = []

    def check(name, ok, why=""):
        checks.append((name, bool(ok), why))

    def shown(nth):
        j = by.get(nth)
        if not j or j["format"] != "image/pwg-raster":
            return "no raster came"
        return raster(j["doc"], j["paper"], FILES[JOBS[nth]], glyphs)
    check("the printer understood every request", not printer.faults, "; ".join(printer.faults[:4]))
    check("P1 text, A4, 300 dpi, gray", not shown(0), shown(0))
    check("P2 text, Letter, 600 dpi, color", not shown(4), shown(4))
    j = by.get(1)
    check("P3 the JPEG", j and j["doc"] == JPEG and j["format"] == "image/jpeg",
          "%s, %d bytes" % (j["format"], len(j["doc"])) if j else "nothing came")
    check("P4 what this printer cannot print", not {2, 3} & {j["nth"] for j in jobs}
          and [s for s in seen if " bad: " in s] == [
              "P00003.JOB bad: the printer does not take this kind of file",
              "P00004.JOB bad: it is no text, JPEG, PDF or PWG raster file"], [s for s in seen if " bad: " in s])
    check("P5 it waits for a printer that is off", state["on"] and "P00001.JOB done ." in seen, seen[:4])
    six = [j for j in jobs if j["nth"] == 5]
    check("P6 a break in the document", len(six) == 2 and six[0]["doc"] is None and six[0]["state"] == 7
          and not shown(5), "%s; %s" % ([(j["id"], j["state"], j["doc"] is not None) for j in six], shown(5)))
    check("P7 an answer in pieces", not shown(6), shown(6))
    check("P8 an answer with a wrong length", printer.insane and not shown(7)
          and "P00008.JOB wait: its answer makes no sense" in seen, shown(7))
    j = by.get(8)
    check("P9 out of paper", j and "P00009.JOB state=6 media-empty-error" in seen and not shown(8)
          and "P00009.JOB" in (j["seen"] or []) and all(j["over"] == j["nth"] for j in real if "over" in j)
          and all(j["state"] == 9 for j in real), (j and j["seen"], [(j["nth"], j["state"]) for j in real]))
    names = [j["name"] for j in jobs]
    check("P10 in order, and the folder is empty after", names == sorted(names) and len(set(names)) == 7
          and spool() == ["P00003.BAD", "P00004.BAD"], (names, spool()))
    return rc, checks


def second(image):
    printer = Printer(0, over)
    disks(printer.port, printer.port ^ 1)
    printer.start()
    text = "P00001.JOB wait: the network rules do not allow this printer"
    state = dict(typed=False, at=None, seen=[])

    def drive(type_line):
        if not state["typed"]:
            state["typed"] = True
            type_line("print /SHORT.TXT")
        state["seen"] = lines()
        if text not in state["seen"] and "P00001.JOB done ." not in state["seen"]:
            return False
        state["at"] = state["at"] or time.time()
        if time.time() - state["at"] < 7:       # it tries again after 5 s
            return False
        type_line("echo print-gate-is-over")
        return True
    rc = boot(image, "print-gate-is-over", drive)
    return rc, [("P11 a printer that is not allowed", text in state["seen"] and not printer.met,
                 "%d connections, %s" % (printer.met, state["seen"]))]


def main():
    glyphs = font()
    if sys.argv[1] == "raster":                 # raster <file> <text> a4|letter: by hand
        with open(sys.argv[2], "rb") as f, open(sys.argv[3], "rb") as g:
            why = raster(f.read(), A4 if sys.argv[4] == "a4" else LETTER, g.read(), glyphs)
        print(why or "every dot is right")
        return bool(why)
    fail = 0
    for part in (lambda: first(sys.argv[1], glyphs), lambda: second(sys.argv[1])):
        rc, checks = part()
        fail |= rc != 0
        for name, ok, why in checks:
            print("[print] %s: %s" % (name, "ok" if ok else "FAIL - %s" % (why,)))
            fail |= not ok
        if fail:
            break
    print("[print] %s" % ("FAIL" if fail else "PASS"))
    return fail


if __name__ == "__main__":
    sys.exit(main())
