#!/usr/bin/env python3
"""DDR-1235 section 15.3: the sticks of smoke-usbfat, and what user/usbfattest.c must say
about them.

usage: usb_fat_image.py <directory> <program>

mkfs.fat and mtools make the volumes and write the files: a mistake that our driver makes
would not be noticed if the same hand wrote both sides. The partition tables come from
here. Each volume has a LIST.TXT:

    f <size> <checksum> <path>       a file
    n 0 0 <path>                     a file that only a listing shows: the path is too long
    d <number of names> 0 <path>     a directory; "." is the volume's own

For each stick this writes <name>.img, and <name>.end, which is what the image must be
after the boot: the same. For usb_fake.py's sticks <name>.lba has the bad sector. For each
boot, <boot>.want has the lines that the log must have.
"""
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import uuid
import zlib

ENV = dict(os.environ, LC_ALL="C.UTF-8", MTOOLS_SKIP_CHECK="1")
LINUX, BASIC, BOOT = (uuid.UUID(u).bytes_le for u in (
    "0FC63DAF-8483-4772-8E79-3D69D8477DE4", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
    "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"))


def content(what, size):
    """Bytes that nothing else has."""
    b = b"".join(hashlib.sha256(b"%s %d" % (what.encode(), n)).digest() for n in range(size // 32 + 1))
    return b[:size]


def fnv(b):
    h = 0xCBF29CE484222325
    for x in b:
        h = (h ^ x) * 0x100000001B3 & 0xFFFFFFFFFFFFFFFF
    return h


def tree(stick, program):
    """What is on each of the good sticks: {path: contents}."""
    f = {p: content(stick + p, n) for p, n in {
        "README.TXT": 700, "notes.txt": 1, "empty": 0, "Mixed.Txt": 511, "sector.bin": 512, "more.bin": 513,
        "page.bin": 4096, "page and one.bin": 4097, ".hidden": 5, "two.dots.tar.gz": 60000,
        "+plus,comma;[x]=.txt": 40, "A longer name with spaces.txt": 9000, "Überraschung für Zoë.txt": 1234,
        "日本語のファイル名.txt": 2345, "x" * 245 + ".txt": 3456, "y" * 251 + ".txt": 77,
        "Fotos/2026/Zoë/Größe.bin": 200000, "Fotos/2026/Zoë/Ω und ж.txt": 333, "Fotos/2026/readme": 20,
        "a/b/c/d/e/f/g/h/deep.txt": 99, "a/b/c/B.TXT": 1500}.items()}
    f.update({"many/file %d of a directory with many files.txt" % i: content(stick + str(i), 10 + i) for i in range(120)})
    f["PROG.ELF"] = program
    return f


def listing(files):
    """The list, and how many files and directories it has."""
    names = {".": {"LIST.TXT"}}                                 # directory: the names in it
    for p in files:
        parts = p.split("/")
        for i, part in enumerate(parts):
            names.setdefault("/".join(parts[:i]) or ".", set()).add(part)
    lines = ["d %d 0 %s" % (len(n), d) for d, n in names.items()] + ["n 0 0 LIST.TXT"]
    for p, b in files.items():
        far = len(p.encode()) > 249                             # "/usb0/" and 255 bytes in all
        lines.append("n 0 0 %s" % p if far else "f %d %016X %s" % (len(b), fnv(b), p))
    return ("\n".join(lines) + "\n").encode(), sum(l[0] == "f" for l in lines), len(names)


def tool(*args):
    r = subprocess.run(args, env=ENV, capture_output=True, text=True, stdin=subprocess.DEVNULL)
    return r.returncode, r.stderr


def volume(where, name, sectors, cluster, files, kind=32):
    """A volume, made with the usual tools."""
    path, src = "%s/%s.vol" % (where, name), "%s/%s.tree" % (where, name)
    with open(path, "wb") as f:
        f.truncate(sectors * 512)
    args = ["-F", str(kind)] + (["-s", str(cluster)] if cluster else [])
    rc, err = tool("mkfs.fat", *args, "-n", "STICK", path)
    assert rc == 0, err
    shutil.rmtree(src, ignore_errors=True)
    made = set()
    for p, b in files.items():
        up = os.path.dirname(p)
        os.makedirs("%s/%s" % (src, up), exist_ok=True)
        with open("%s/%s" % (src, p), "wb") as f:
            f.write(b)
        for i in range(len(up.split("/")) if up else 0):
            d = "/".join(up.split("/")[:i + 1])
            if d not in made:
                made.add(d)
                rc, err = tool("mmd", "-i", path, "::/" + d)
                assert rc == 0, (d, err)
        for _ in range(4):                  # mcopy lets a directory grow by one cluster a time
            rc, err = tool("mcopy", "-i", path, "%s/%s" % (src, p), "::/%s/" % up)
            if rc == 0:
                break
        assert rc == 0, (p, err)
    shutil.rmtree(src)
    return path


def into(disk, vol, lba):
    """Copy a volume to its place, without the parts that are only zeros."""
    with open(vol, "rb") as v:
        while b := v.read(1 << 20):
            if any(b):
                disk.seek(lba * 512 + v.tell() - len(b))
                disk.write(b)
    os.unlink(vol)


def mbr(*entries):
    """The table: (type, first sector, number of sectors)."""
    t = b"".join(struct.pack("<8BII", 0, 254, 255, 255, kind, 254, 255, 255, lba, n) for kind, lba, n in entries)
    return t.ljust(64, b"\0") + b"\x55\xAA"


def gpt(disk, sectors, entries, bad=None):
    """Both copies of a GPT. bad: "header" or "list", a checksum that is wrong."""
    lst = b"".join(kind + uuid.uuid5(uuid.NAMESPACE_OID, "part %d" % i).bytes_le + struct.pack("<QQQ", lba, lba + n - 1, 0)
                   + ("part %d" % i).encode("utf-16-le").ljust(72, b"\0") for i, (kind, lba, n) in enumerate(entries))
    lst = lst.ljust(128 * 128, b"\0")
    for me, other, at in (1, sectors - 1, 2), (sectors - 1, 1, sectors - 33):
        def head(own):
            return struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, own, 0, me, other, 34, sectors - 34,
                               uuid.uuid5(uuid.NAMESPACE_OID, "disk").bytes_le, at, 128, 128,
                               zlib.crc32(lst) ^ (bad == "list"))
        disk.seek(me * 512)
        disk.write(head(zlib.crc32(head(0)) ^ (bad == "header")).ljust(512, b"\0"))
        disk.seek(at * 512)
        disk.write(lst)
    disk.seek(446)
    disk.write(mbr((0xEE, 1, min(sectors - 1, 0xFFFFFFFF))))


def image(where, name, sectors):
    f = open("%s/%s.img" % (where, name), "w+b")
    f.truncate(sectors * 512)
    return f


def with_list(files):
    text, nf, nd = listing(files)
    return dict(files, **{"LIST.TXT": text}), "list=0x%016X files=%d dirs=%d bad=0 ." % (fnv(text), nf, nd)


def main():
    where, program = sys.argv[1], open(sys.argv[2], "rb").read()
    os.makedirs(where, exist_ok=True)
    said = {}

    # Boot YA. The first stick had one volume all over it before it got a table. That
    # volume is still whole.
    n = 200000
    files, said["mbr"] = with_list(tree("mbr", program))
    os.rename(volume(where, "old", n, 1, {"OLD.TXT": b"old\n"}), "%s/mbr.img" % where)
    with open("%s/mbr.img" % where, "r+b") as d:
        into(d, volume(where, "mbr", 90000, 1, files), 100000)
        d.seek(446)
        d.write(mbr((0x83, 2048, 90000), (0x0C, 100000, 90000)))
    files, said["gpt"] = with_list(tree("gpt", program))
    with image(where, "gpt", 800000) as d:
        gpt(d, 800000, [(LINUX, 2048, 20000), (BOOT, 40000, 70000), (BASIC, 140000, 600000)])
        into(d, volume(where, "boot", 70000, 1, {"EFI/BOOT/BOOTX64.EFI": b"MZ" * 500}), 40000)
        into(d, volume(where, "gpt", 600000, 8, files), 140000)
    files, said["whole"] = with_list(tree("whole", program))
    os.rename(volume(where, "whole", 150001, 2, files), "%s/whole.img" % where)
    os.rename(volume(where, "fat16", 70000, 0, {"LIST.TXT": b"x"}, kind=16), "%s/fat16.img" % where)

    # Boot YB: a good volume, and something wrong with the table.
    small = {"LIST.TXT": b"d 1 0 .\nn 0 0 LIST.TXT\n"}
    for name, bad in ("sum1", "header"), ("sum2", "list"):
        with image(where, name, 80000) as d:
            gpt(d, 80000, [(BASIC, 2048, 70000)], bad)
            into(d, volume(where, name, 70000, 1, small), 2048)
    for name in "past", "larger":
        with image(where, name, 72048) as d:
            vol = volume(where, name, 70000, 1, small)
            size = struct.unpack_from("<I", open(vol, "rb").read(36), 32)[0]     # what it says itself
            into(d, vol, 2048)
            d.seek(446)
            d.write(mbr((0x0C, 2048, 80000 if name == "past" else size - 1)))

    # Boot YC. The scripted ones are small: usb_fake.py keeps them in its memory.
    image(where, "zeros", 20000).close()
    first, second = content("first", 32768), content("second", 3000000)   # whole pages: the cache keeps no others
    os.rename(volume(where, "pulled", 70000, 1, {"FIRST.BIN": first, "SECOND.BIN": second}), "%s/pulled.img" % where)
    slow = content("slow", 200000)
    os.rename(volume(where, "slow", 8000, 1, {"SLOW.BIN": slow}), "%s/slow.img" % where)
    disk = open("%s/slow.img" % where, "rb").read()
    at = disk.index(slow[512 * 200:512 * 201])
    assert at % 512 == 0
    open("%s/slow.lba" % where, "w").write("%d" % (at // 512))
    files, said["badfat"] = with_list({k: v for k, v in tree("badfat", program).items() if len(v) < 5000})
    os.rename(volume(where, "badfat", 12000, 1, files), "%s/badfat.img" % where)
    disk = open("%s/badfat.img" % where, "rb").read()
    start, size = struct.unpack_from("<H", disk, 14)[0], struct.unpack_from("<I", disk, 36)[0]
    for lba in start + size - 9, start + 2 * size - 9:
        assert not any(disk[lba * 512:lba * 512 + 512])         # clusters that no file has
    open("%s/badfat.lba" % where, "w").write("%d" % (start + size - 9))

    for name in "mbr", "gpt", "whole", "fat16", "sum1", "sum2", "past", "larger", "zeros", "pulled":
        subprocess.run(["cp", "--sparse=always", "%s/%s.img" % (where, name), "%s/%s.end" % (where, name)], check=True)

    want = {
        "YA": ["PRADYOS_USBFAT_Y1 usb=%d %s" % (i, said[s]) for i, s in enumerate(("mbr", "gpt", "whole"))]
              + ["PRADYOS_USBFAT_Y5 usb=0 " + said["mbr"]],
        "YB": [],
        "YC": ["PRADYOS_USBFAT_Y9 usb=3 " + said["badfat"],
               "PRADYOS_USBFAT_Y8 first=0x%016X again=0x%016X other=-5 ." % (fnv(first), fnv(first))],
    }
    for boot, lines in want.items():
        open("%s/%s.want" % (where, boot), "w").write("".join(l + "\n" for l in lines))


if __name__ == "__main__":
    main()
