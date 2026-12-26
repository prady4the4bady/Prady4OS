#!/usr/bin/env python3
"""DDR-1218 A12: invert one byte of an image file in place.

Usage: flip_byte.py IMAGE OFFSET

smoke-fs-ext4w's boot 9 setup uses it to break the tail checksum of one
directory block and of one extent leaf (DDR-1218 §19.2). The byte is
XORed with 0xFF, so the result always differs from the original.
"""
import sys


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: flip_byte.py IMAGE OFFSET")
    path, off = sys.argv[1], int(sys.argv[2], 0)
    with open(path, "r+b") as f:
        f.seek(off)
        b = f.read(1)
        if len(b) != 1:
            sys.exit("flip_byte: offset %d is past the end of %s" % (off, path))
        f.seek(off)
        f.write(bytes([b[0] ^ 0xFF]))


if __name__ == "__main__":
    main()
