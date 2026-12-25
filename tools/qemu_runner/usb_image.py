#!/usr/bin/env python3
"""DDR-1235 section 14.3: the disks of smoke-usbstorage, and what the kernel must say
about them.

usage: usb_image.py <directory>

Each disk brings its own test: sector 0 holds the orders that the kernel's self-test
(usb_disk_test.c) carries out. For each of QEMU's own sticks this writes <name>.img,
and <name>.end, which is what the image must be after the boot. usb_fake.py plays the
others and takes its contents from here. For each boot, <boot>.want holds the lines that
the log must have.
"""
import hashlib
import struct
import sys

MAGIC = b"PRADYOS USB TEST"
EIO, EINVAL = -5, -22


def sector(name, n):
    """What a disk holds at first. No two sectors are alike."""
    return hashlib.sha256(b"%s %d" % (name.encode(), n)).digest() * 16


def orders(ops):
    """Sector 0. An order is (letter, first sector, number of sectors, result)."""
    b = MAGIC + b"".join(struct.pack("<cxxxIQ", op.encode(), count, lba) for op, lba, count, _ in ops)
    assert len(b) <= 512
    return b.ljust(512, b"\0")


def written(lba, count):
    """What the kernel's self-test writes."""
    first = 0x5553422D00000000 + lba * 64
    return struct.pack("<%dQ" % (count * 64), *range(first, first + count * 64))


def fresh(name, size, ops):
    return bytearray(orders(ops) + b"".join(sector(name, n) for n in range(1, size)))


def lines(number, disk, ops):
    """The lines for the disk with this number. Carries the orders out on `disk`."""
    out = []
    for n, (op, lba, count, rc) in enumerate(ops, 1):
        s = "[usbdisk] %d n=%d %s lba=%d count=%d rc=%d" % (number, n, op, lba, count, rc)
        at = slice(lba * 512, (lba + count) * 512)
        if rc == 0 and op == "r":
            s += " sum=0x" + hashlib.sha256(disk[at]).hexdigest()[:16].upper()
        if rc == 0 and op == "w":
            disk[at] = written(lba, count)
        out.append(s)
    return out


def all_kinds(size):
    """Every size of a write that is one command, just more than one, and several."""
    return [("r", 0, size, 0), ("w", 1, 1, 0), ("w", 2, 64, 0), ("w", 66, 65, 0), ("w", 131, 129, 0),
            ("w", size - 1, 1, 0), ("f", 0, 0, 0), ("r", 131, 129, 0), ("r", 0, size, 0),
            ("r", size, 1, EINVAL), ("r", size - 1, 2, EINVAL), ("w", size - 1, 2, EINVAL)]


# QEMU's own sticks, by the name of the image: the size in sectors, and the orders.
STICKS = {
    "super": (2049, all_kinds(2049)), "high": (1025, all_kinds(1025)), "high2": (300, all_kinds(300)),
    "full": (300, all_kinds(300)), "fifth": (300, all_kinds(300)),
    # Pulled out while it waits (R3).
    "pulled": (300, [("r", 0, 300, 0), ("s", 0, 3, 0), ("r", 1, 1, EIO), ("w", 1, 1, EIO), ("f", 0, 0, EIO)]),
}
# usb_fake.py's. What it does at which sector is there.
FAULTS = [
    ("r", 1, 1, 0),
    ("r", 16, 1, EIO), ("r", 17, 1, 0),
    ("r", 32, 1, 0), ("r", 36, 1, 0), ("r", 40, 1, 0),
    ("r", 44, 1, EIO), ("r", 45, 1, 0), ("r", 48, 1, 0), ("r", 52, 1, 0),
    ("w", 64, 8, 0), ("r", 64, 8, 0), ("w", 72, 1, EIO), ("f", 0, 0, 0),
    ("r", 96, 1, 0), ("r", 97, 64, 0),
    ("r", 128, 1, EIO), ("r", 1, 1, EIO),
]
SILENT = [("r", 1, 7, 0), ("r", 8, 1, EIO), ("r", 1, 1, EIO)]
PLAIN = [("r", 0, 200, 0)]
FAKES = {"faults": (200, FAULTS), "silent": (200, SILENT), "late": (200, PLAIN), "disk-kbd": (200, PLAIN)}

# The disks of each boot in the order of their numbers, from 8. Ports 1 to 4 of the
# controller are the SuperSpeed ones, and the scan begins there.
BOOTS = {"R1": ["super", "high", "high2", "full"], "R2": ["late"], "R3": ["pulled", "faults", "silent"]}


def main():
    where = sys.argv[1]
    for name, (size, ops) in STICKS.items():
        disk = fresh(name, size, ops)
        open("%s/%s.img" % (where, name), "wb").write(disk)
        if name != "fifth":                     # nobody gets to it
            lines(0, disk, ops)
        open("%s/%s.end" % (where, name), "wb").write(disk)
    for boot, names in BOOTS.items():
        out = []
        for i, name in enumerate(names):
            size, ops = STICKS.get(name) or FAKES[name]
            out += lines(8 + i, fresh(name, size, ops), ops)
        open("%s/%s.want" % (where, boot), "w").write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
