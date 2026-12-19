#!/usr/bin/env python3
"""DDR-1218 A5: set an ext4 image's JBD2 journal superblock s_sequence.

Usage: jsb_setseq.py IMAGE SEQUENCE [FIRST]

The journal must be empty (s_start == 0). The journal superblock is found
through inode 8's first extent; with journal checksum v3 (type 4, crc32c)
its checksum is recomputed. Used by smoke-fs-ext4w's J3 setup so the
debugfs journal it then writes crosses the 32-bit sequence wrap.
DDR-1218 A6: FIRST, when given, also sets s_first (E8's bad geometry).
"""
import struct
import sys


def crc32c(crc, data):
    poly = 0x82F63B78
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (poly if crc & 1 else 0)
    return crc & 0xFFFFFFFF


def main():
    path, seq = sys.argv[1], int(sys.argv[2], 0)
    first = int(sys.argv[3], 0) if len(sys.argv) > 3 else None
    with open(path, 'r+b') as f:
        f.seek(1024)
        sb = f.read(1024)
        bs = 1024 << struct.unpack_from('<I', sb, 0x18)[0]
        ipg = struct.unpack_from('<I', sb, 0x28)[0]
        isz = struct.unpack_from('<H', sb, 0x58)[0]
        jino = struct.unpack_from('<I', sb, 0xE0)[0]
        is64 = struct.unpack_from('<I', sb, 0x60)[0] & 0x80
        dsz = struct.unpack_from('<H', sb, 0xFE)[0] if is64 else 32
        grp, idx = (jino - 1) // ipg, (jino - 1) % ipg
        f.seek((1 if bs > 1024 else 2) * bs + grp * dsz)
        gd = f.read(dsz)
        itab = struct.unpack_from('<I', gd, 0x08)[0]
        if is64 and dsz >= 64:
            itab |= struct.unpack_from('<I', gd, 0x28)[0] << 32
        f.seek(itab * bs + idx * isz)
        ino = f.read(isz)
        eh = ino[0x28:0x28 + 60]
        if struct.unpack_from('<HHHH', eh, 0)[0] != 0xF30A or struct.unpack_from('<H', eh, 6)[0] != 0:
            sys.exit('jsb_setseq: journal inode is not a depth-0 extent list')
        start = struct.unpack_from('<I', eh, 12 + 8)[0] | (struct.unpack_from('<H', eh, 12 + 6)[0] << 32)
        f.seek(start * bs)
        jsb = bytearray(f.read(1024))
        if struct.unpack_from('>I', jsb, 0)[0] != 0xC03B3998:
            sys.exit('jsb_setseq: no journal superblock')
        if struct.unpack_from('>I', jsb, 0x1C)[0] != 0:
            sys.exit('jsb_setseq: journal is not empty')
        struct.pack_into('>I', jsb, 0x18, seq & 0xFFFFFFFF)
        if first is not None:
            struct.pack_into('>I', jsb, 0x14, first & 0xFFFFFFFF)
        if struct.unpack_from('>I', jsb, 0x28)[0] & 0x10 and jsb[0x50] == 4:
            struct.pack_into('>I', jsb, 0xFC, 0)
            struct.pack_into('>I', jsb, 0xFC, crc32c(0xFFFFFFFF, bytes(jsb)))
        f.seek(start * bs)
        f.write(jsb)


if __name__ == '__main__':
    main()
