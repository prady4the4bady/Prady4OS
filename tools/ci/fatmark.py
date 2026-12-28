#!/usr/bin/env python3
"""DDR-1258 P2, arm W6: the boot volume after smoke-agent-files.

fatmark.py <image before the boot> <image after it>: /HELLO.TXT and the operator's
programs are byte for byte what they were, the file an agent made carries the
mark (bit 6 of byte 12 of its entry), the one somebody else took over does not.
"""
import struct
import sys


def files(path):
    """The root directory's 8.3 files: name -> (byte 12, content)."""
    d = open(path, 'rb').read()
    spc, rsv, nfat = d[13], struct.unpack_from('<H', d, 14)[0], d[16]
    fatsz, root = struct.unpack_from('<I', d, 36)[0], struct.unpack_from('<I', d, 44)[0]
    data = (rsv + nfat * fatsz) * 512

    def chain(c):
        out = b''
        while 2 <= c < 0x0FFFFFF8:
            at = data + (c - 2) * spc * 512
            out += d[at:at + spc * 512]
            c = struct.unpack_from('<I', d, rsv * 512 + c * 4)[0] & 0x0FFFFFFF
        return out

    got, names = {}, chain(root)
    for at in range(0, len(names), 32):
        e = names[at:at + 32]
        if e[0] == 0:
            break
        if e[0] == 0xE5 or e[11] & 0x18:
            continue
        first = struct.unpack_from('<H', e, 20)[0] << 16 | struct.unpack_from('<H', e, 26)[0]
        got[e[:11].decode('latin-1')] = (e[12], chain(first)[:struct.unpack_from('<I', e, 28)[0]])
    return got


def main():
    was, now = files(sys.argv[1]), files(sys.argv[2])
    keep = [n for n in was if n.endswith('ELF') or n.startswith('HELLO ')]
    bad = [n for n in keep if now.get(n, (0, None))[1] != was[n][1]]
    left = sorted(n for n in now if n.startswith('AF'))
    marks = [now[n][0] & 0x40 for n in left]
    ok = not bad and len(keep) > 3 and left == ['AF4     TXT', 'AF5     TXT'] and marks == [0x40, 0]
    print('PRADYOS_FILE_W6 same=%d changed=%s left=%s marks=%s %s'
          % (len(keep) - len(bad), bad, left, marks, 'ok' if ok else 'FAIL'))
    return 0 if ok else 1


sys.exit(main())
