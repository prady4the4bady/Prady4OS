#!/usr/bin/env python3
"""DDR-1190 A2.7: the swap disk for smoke-mempressure.

A sparse raw image (128 MiB by default) whose MBR has one entry of type 0x82,
from LBA 2048 to the end. The layout is the one blk_mbr_set writes
(kernel/drivers/blk/blk_part.c): CHS fields set to the LBA-only marker, the
0x55AA signature at bytes 510-511. Usage: mkswapimg.py OUT [MiB]
"""
import struct
import sys

SECT = 512
START = 2048


def main() -> int:
    out = sys.argv[1]
    mib = int(sys.argv[2]) if len(sys.argv) > 2 else 128
    total = mib * 1024 * 1024 // SECT
    count = total - START
    sec0 = bytearray(SECT)
    e = 446
    sec0[e:e + 16] = bytes([0x00, 0xFE, 0xFF, 0xFF, 0x82, 0xFE, 0xFF, 0xFF]) + \
        struct.pack("<II", START, count)
    sec0[510] = 0x55
    sec0[511] = 0xAA
    with open(out, "wb") as f:
        f.write(sec0)
        f.truncate(total * SECT)                 # sparse: the rest reads as zero
    print(f"[mkswapimg] {out}: {mib} MiB, type 0x82 at LBA {START}, {count} sectors")
    return 0


if __name__ == "__main__":
    sys.exit(main())
