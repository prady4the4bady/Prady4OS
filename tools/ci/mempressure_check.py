#!/usr/bin/env python3
"""DDR-1190 A2.11 arm C, at rest: the swap partition holds no plaintext.

Run after smoke-mempressure's boot, on the raw image QEMU wrote. Every page
memtest writes starts with the marker PRADYOS-MEMPAT!, so:
  - the marker must not occur anywhere in the image (pages are sealed);
  - at least MIN_SLOTS 4 KiB slots of the partition must be nonzero, or the
    first check proves nothing (no page was ever written).
Usage: mempressure_check.py swap.img
"""
import sys

MARK = b"PRADYOS-MEMPAT!"
START = 2048 * 512            # the partition's first byte (tools/ci/mkswapimg.py)
SLOT = 4096
MIN_SLOTS = 1000


def main() -> int:
    data = open(sys.argv[1], "rb").read()
    hits = data.count(MARK)
    part = data[START:]
    zero = bytes(SLOT)
    written = sum(1 for i in range(0, len(part) - SLOT + 1, SLOT)
                  if part[i:i + SLOT] != zero)
    print(f"[mempressure] arm C at rest: marker hits={hits} written slots={written}")
    if hits:
        print(f"[mempressure] FAIL -- plaintext marker found {hits} time(s) in the swap image")
        return 1
    if written < MIN_SLOTS:
        print(f"[mempressure] FAIL -- only {written} slots written (< {MIN_SLOTS}): arm C is vacuous")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
