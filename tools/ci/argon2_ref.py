#!/usr/bin/env python3
"""Argon2id (RFC 9106) in plain Python, and the expected results of smoke-argon2.

DDR-1234. This is a second implementation, written from the RFC's text and not
from kernel/crypto/argon2.c; BLAKE2b comes from Python's hashlib. It computes
every result again and compares it with the published one before it touches the
table, so a table that was changed to fit wrong code does not pass.

    argon2_ref.py            check user/argon2_kat.h (the gate runs this)
    argon2_ref.py --write    write user/argon2_kat.h
"""
import hashlib
import os
import struct
import sys

M32 = (1 << 32) - 1
M64 = (1 << 64) - 1
TABLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "user", "argon2_kat.h")

# name, passes, lanes, KiB, password, salt, secret, associated data, result.
# B: RFC 9106, section 5.3. C, D and E: the reference program, Ubuntu's argon2
# 0~20190702+dfsg-4build1:  printf password | argon2 somesalt -id -r -t T -k KIB -p LANES
CASES = [
    ("B", 3, 4, 32, b"\1" * 32, b"\2" * 16, b"\3" * 8, b"\4" * 12,
     "0d640df58d78766c08c037a34a8b53c9d01ef0452d75b65eb52520e96b01e659"),
    ("C", 2, 1, 256, b"password", b"somesalt", b"", b"",
     "9dfeb910e80bad0311fee20f9c0e2b12c17987b4cac90c2ef54d5b3021c68bfe"),
    ("D", 1, 4, 4096, b"password", b"somesalt", b"", b"",
     "f1c6f4956e317c22d2af0cc7ea5540c5974e41d4971c50e4af01f4ffaacbe661"),
    ("E", 1, 4, 70, b"password", b"somesalt", b"", b"",
     "ea20fd4a3b1d7ddd986eb7fdfca41796fec872adf61a6c45f95b59b55c308da0"),
]
# RFC 7693: appendix A (BLAKE2b-512 of "abc") and appendix E (the self-test).
ABC = ("ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
       "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923")
SELF = "c23a7800d98123bd10f506c61e29da5603d763b8bbad2e737f5e765a7bccd475"


def h(data, n):
    return hashlib.blake2b(data, digest_size=n).digest()


def le32(x):
    return struct.pack("<I", x)


def h_var(a, n):
    """H' of section 3.3."""
    if n <= 64:
        return h(le32(n) + a, n)
    r = (n + 31) // 32 - 2
    v = h(le32(n) + a, 64)
    out = v[:32]
    for _ in range(r - 1):
        v = h(v, 64)
        out += v[:32]
    return out + h(v, n - 32 * r)


def permute(v, at):
    """The permutation P of section 3.6 on the sixteen words at `at`."""
    x = [v[k] for k in at]
    for a, b, c, d in ((0, 4, 8, 12), (1, 5, 9, 13), (2, 6, 10, 14), (3, 7, 11, 15),
                       (0, 5, 10, 15), (1, 6, 11, 12), (2, 7, 8, 13), (3, 4, 9, 14)):
        p, q, r, s = x[a], x[b], x[c], x[d]
        for right_d, right_b in ((32, 24), (16, 63)):
            p = (p + q + 2 * (p & M32) * (q & M32)) & M64
            s ^= p
            s = (s >> right_d) | (s << (64 - right_d)) & M64
            r = (r + s + 2 * (r & M32) * (s & M32)) & M64
            q ^= r
            q = (q >> right_b) | (q << (64 - right_b)) & M64
        x[a], x[b], x[c], x[d] = p, q, r, s
    for k, w in zip(at, x):
        v[k] = w


ROWS = [[16 * i + k for k in range(16)] for i in range(8)]
COLS = [[2 * i + 16 * k + e for k in range(8) for e in (0, 1)] for i in range(8)]
ZERO = [0] * 128


def g(x, y):
    """The compression function G of section 3.5."""
    r = [a ^ b for a, b in zip(x, y)]
    z = list(r)
    for at in ROWS + COLS:
        permute(z, at)
    return [a ^ b for a, b in zip(z, r)]


def argon2id(passes, lanes, kib, pwd, salt, secret, ad, n):
    first = b"".join(le32(x) for x in (lanes, n, kib, passes, 0x13, 2))
    for field in (pwd, salt, secret, ad):
        first += le32(len(field)) + field
    h0 = h(first, 64)
    blocks = 4 * lanes * (kib // (4 * lanes))
    cols = blocks // lanes
    seg = cols // 4
    b = [[None] * cols for _ in range(lanes)]
    for i in range(lanes):
        for j in (0, 1):
            b[i][j] = list(struct.unpack("<128Q", h_var(h0 + le32(j) + le32(i), 1024)))
    for r in range(passes):
        for sl in range(4):
            for i in range(lanes):
                fixed = r == 0 and sl < 2           # blocks chosen as in Argon2i
                words = []
                for count in range(1, (seg + 127) // 128 + 1 if fixed else 1):
                    z = [r, i, sl, blocks, passes, 2, count] + [0] * 121
                    words += g(ZERO, g(ZERO, z))
                for k in range(2 if r == 0 and sl == 0 else 0, seg):
                    j = sl * seg + k
                    before = b[i][j - 1]            # for j = 0 the last column
                    word = words[k] if fixed else before[0]
                    j1, j2 = word & M32, word >> 32
                    lane = i if r == 0 and sl == 0 else j2 % lanes
                    # The set W of section 3.4.2, oldest block first.
                    if r == 0:
                        w = list(range(sl * seg))
                    else:
                        w = [((sl + 1) * seg + e) % cols for e in range(3 * seg)]
                    if lane == i:
                        w += range(sl * seg, j)
                    if lane == i or k == 0:
                        w.pop()
                    x = j1 * j1 >> 32
                    z = w[len(w) - 1 - (len(w) * x >> 32)]
                    new = g(before, b[lane][z])
                    b[i][j] = new if r == 0 else [u ^ v for u, v in zip(new, b[i][j])]
    last = ZERO
    for i in range(lanes):
        last = [u ^ v for u, v in zip(last, b[i][cols - 1])]
    return h_var(struct.pack("<128Q", *last), n)


def sequence(n, seed):
    a, b, out = 0xDEAD4BAD * seed & M32, 1, bytearray()
    for _ in range(n):
        a, b = b, (a + b) & M32
        out.append(b >> 24)
    return bytes(out)


def blake2b_self():
    """RFC 7693, appendix E."""
    all_of_them = hashlib.blake2b(digest_size=32)
    for n in (20, 32, 48, 64):
        for size in (0, 3, 128, 129, 255, 1024):
            text, key = sequence(size, size), sequence(n, n)
            all_of_them.update(hashlib.blake2b(text, digest_size=n).digest())
            all_of_them.update(hashlib.blake2b(text, digest_size=n, key=key).digest())
    return all_of_them.hexdigest()


def c_bytes(hexed):
    raw = bytes.fromhex(hexed)
    rows = [", ".join("0x%02x" % x for x in raw[i:i + 8]) for i in range(0, len(raw), 8)]
    return ",\n        ".join(rows)


def table():
    bad = 0
    for name, got, want in (("abc", h(b"abc", 64).hex(), ABC), ("self", blake2b_self(), SELF)):
        if got != want:
            print("[argon2] FAIL: BLAKE2b %s is %s, published is %s" % (name, got, want))
            bad += 1
    out = ["/* user/argon2_kat.h: what smoke-argon2 expects (DDR-1234). Written by",
           " * tools/ci/argon2_ref.py --write; the gate runs that program as a check. */",
           "#pragma once", "#include <stdint.h>", "",
           "static const uint8_t kat_abc[64] = {\n        %s\n};" % c_bytes(ABC),
           "static const uint8_t kat_self[32] = {\n        %s\n};" % c_bytes(SELF), "",
           "struct argon2_kat {",
           "    char arm;",
           "    uint8_t rfc;                    /* the RFC's inputs, or password/somesalt */",
           "    uint32_t passes, lanes, kib;",
           "    uint8_t tag[32];", "};",
           "static const struct argon2_kat kat[%d] = {" % len(CASES)]
    for name, passes, lanes, kib, pwd, salt, secret, ad, want in CASES:
        got = argon2id(passes, lanes, kib, pwd, salt, secret, ad, 32).hex()
        if got != want:
            print("[argon2] FAIL: case %s is %s, published is %s" % (name, got, want))
            bad += 1
        out.append("    { '%s', %d, %d, %d, %d, {\n        %s } }," %
                   (name, 1 if secret else 0, passes, lanes, kib, c_bytes(want)))
    out.append("};\n")
    return bad, "\n".join(out)


def main():
    bad, text = table()
    if bad:
        return 1
    if sys.argv[1:] == ["--write"]:
        with open(TABLE, "w") as f:
            f.write(text)
        print("[argon2] wrote %s" % os.path.normpath(TABLE))
        return 0
    with open(TABLE) as f:
        same = f.read() == text
    print("[argon2] %s: BLAKE2b 2 of 2 and Argon2id %d of %d agree with the published results; table %s" %
          ("PASS" if same else "FAIL", len(CASES), len(CASES), "matches" if same else "DIFFERS"))
    return 0 if same else 1


if __name__ == "__main__":
    sys.exit(main())
