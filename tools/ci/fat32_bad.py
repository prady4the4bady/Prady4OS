#!/usr/bin/env python3
"""DDR-1236: damage a copy of the FAT32 test image for smoke-fat32.

    fat32_bad.py <image, changed in place> <rules for QEMU's blkdebug>

The image already has (from mtools) /BAD/LOOP, a directory, /BAD/FAR.BIN, a file
of less than a cluster, and /BAD/SECTOR.BIN, a copy of /BIGPAT.BIN. Afterwards:

  LOOP        its cluster follows itself in the FAT, and no entry is free
  FAR.BIN     its first cluster is behind the volume, but still on the disk,
              which is 1 MiB larger than the volume now
  SECTOR.BIN  the first sector of its page 5 (byte 20480) never reads: the rules
  the rest    every free cluster is full of 0xEE, as if a file had been deleted
"""
import struct
import sys

img, rules = sys.argv[1], sys.argv[2]
v = bytearray(open(img, "rb").read())
spc, reserved, fats = v[13], struct.unpack_from("<H", v, 14)[0], v[16]
total = struct.unpack_from("<H", v, 19)[0] or struct.unpack_from("<I", v, 32)[0]
fatsz, root = struct.unpack_from("<I", v, 36)[0], struct.unpack_from("<I", v, 44)[0]
data = reserved + fats * fatsz
clusters = (total - data) // spc + 2
size = spc * 512
assert v[510:512] == b"\x55\xaa" and len(v) == total * 512, "not the image this was written for"


def at(cluster):
    return (data + (cluster - 2) * spc) * 512


def fat(cluster):
    return struct.unpack_from("<I", v, reserved * 512 + cluster * 4)[0] & 0x0FFFFFFF


def set_fat(cluster, value):
    for k in range(fats):
        struct.pack_into("<I", v, (reserved + k * fatsz) * 512 + cluster * 4, value)


def entry(directory, name):
    """Where the entry of the 8.3 name `name` (11 bytes) is."""
    while directory < 0x0FFFFFF8:
        for o in range(at(directory), at(directory) + size, 32):
            if v[o:o + 11] == name and v[o + 11] & 0x08 == 0:
                return o
        directory = fat(directory)
    sys.exit("fat32_bad.py: no %r in the image" % name)


def first(o):
    return struct.unpack_from("<H", v, o + 20)[0] << 16 | struct.unpack_from("<H", v, o + 26)[0]


bad = first(entry(root, b"BAD        "))
loop = first(entry(bad, b"LOOP       "))
for i in range(size // 32):
    if v[at(loop) + i * 32] in (0x00, 0xE5):
        v[at(loop) + i * 32:at(loop) + i * 32 + 32] = struct.pack("<11sB20x", b"ENTRY%03dTXT" % i, 0x20)
set_fat(loop, loop)

far = entry(bad, b"FAR     BIN")
struct.pack_into("<H", v, far + 20, (clusters + 100) >> 16)
struct.pack_into("<H", v, far + 26, (clusters + 100) & 0xFFFF)

c = first(entry(bad, b"SECTOR  BIN"))
for _ in range(20480 // size):
    c = fat(c)
sector = at(c) // 512
with open(rules, "w") as f:
    f.write('[inject-error]\nevent = "none"\niotype = "read"\nsector = "%d"\n'
            'errno = "5"\nonce = "off"\nimmediately = "off"\n' % sector)

for c in range(2, clusters):
    if fat(c) == 0:
        v[at(c):at(c) + size] = b"\xEE" * size
open(img, "wb").write(v + b"\xEE" * (1 << 20))
print("fat32_bad.py: circle at cluster %d, FAR.BIN at cluster %d of %d, sector %d never reads"
      % (loop, clusters + 100, clusters, sector))
