#!/usr/bin/env python3
"""DDR-1241 5.7: compare what the sound card played with what user/audiotest.c
wrote. Usage: wavcheck.py <file.wav> [suspend]

With "suspend" (DDR-1243 9.3): the one sound of user/suspendtest.c.

Silent frames are left out: a slow host can make the sound stop for a moment.
Everything else must be there, in order, unchanged, once, and nothing more."""
import struct
import sys

RATE = 48000
MOST = 24000            # silent frames allowed inside one arm


def die(text):
    print("[wavcheck] FAIL - " + text)
    sys.exit(1)


def rnd(seed):
    """The same numbers as small() in user/audiotest.c."""
    x = seed
    while True:
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        v = x % 200 - 100
        yield v + 1 if v >= 0 else v


def pattern(seed, left, n, right=None, pos=False):
    g = rnd(seed)
    right = left if right is None else right
    for _ in range(n):
        a, b = next(g), next(g)
        if pos:
            a, b = abs(a), abs(b)
        yield a * left, b * right


def load(path):
    """[(frame number, left, right)] of all frames that are not silent."""
    with open(path, "rb") as f:
        raw = f.read()
    if raw[:4] != b"RIFF" or raw[8:16] != b"WAVEfmt ":
        die("not a WAV file")
    channels, rate = struct.unpack_from("<HI", raw, 22)
    bits = struct.unpack_from("<H", raw, 34)[0]
    if (channels, rate, bits) != (2, RATE, 16):
        die("format is %d channels, %d Hz, %d bit" % (channels, rate, bits))
    at = raw.index(b"data") + 8         # the length is 0 when QEMU was killed
    end = at + (len(raw) - at) // 4 * 4
    return [(i, a, b) for i, (a, b) in enumerate(struct.iter_unpack("<hh", raw[at:end]))
            if a or b]


class Tape:
    def __init__(self, frames):
        self.f = frames
        self.at = 0

    def take(self, name, n):
        got = self.f[self.at:self.at + n]
        if len(got) < n:
            die("%s: the sound ends after %d of %d frames" % (name, len(got), n))
        self.at += n
        quiet = got[-1][0] - got[0][0] + 1 - n
        if quiet > MOST:
            die("%s: %d silent frames in between" % (name, quiet))
        return got, quiet

    def match(self, name, want):
        want = list(want)
        got, quiet = self.take(name, len(want))
        for k, ((i, a, b), w) in enumerate(zip(got, want)):
            if (a, b) != w:
                die("%s: frame %d (%d in the file) is %d,%d and not %d,%d"
                    % ((name, k, i, a, b) + w))
        print("WAV_%s ok=1 frames=%d silent=%d" % (name, len(want), quiet))
        return quiet


def main():
    tape = Tape(load(sys.argv[1]))
    if sys.argv[2:] == ["suspend"]:
        tape.match("D5", pattern(1, 317, 96000))
        if tape.at != len(tape.f):
            die("%d more frames after the sound" % (len(tape.f) - tape.at))
        print("[wavcheck] PASS")
        return
    tape.match("W1", pattern(1, 317, 48000))

    # W2: 256 times one pattern plus 1 to 100 of the other. Either can be absent.
    want = {"coarse": pattern(3, 256, 48000), "fine": pattern(2, 1, 48000, pos=True)}
    left = {"coarse": 48000, "fine": 48000}
    both, first = 0, None
    while left["coarse"] or left["fine"]:
        if tape.at == len(tape.f):
            die("W2: the sound ends early")
        i, a, b = tape.f[tape.at]
        tape.at += 1
        first = i if first is None else first
        fine = (a % 256, b % 256)
        parts = {"coarse": (a - fine[0], b - fine[1]), "fine": fine}
        both += parts["coarse"] != (0, 0) and fine != (0, 0)
        for who, part in parts.items():
            if part == (0, 0):
                continue
            w = next(want[who], None)
            if part != w:
                die("W2: frame %d in the file is %d,%d: the %s part is not %s" % (i, a, b, who, w))
            left[who] -= 1
    if both < 4800:
        die("W2: only %d frames where both play" % both)
    print("WAV_W2 ok=1 both=%d" % both)

    tape.match("W3", pattern(4, 2, 9600, right=1))
    tape.match("W4a", pattern(5, 1, 9600))
    tape.match("W4b", pattern(6, 2, 9600))

    one = two = 0
    while one + 2 * two < 16384:
        if tape.at == len(tape.f):
            die("W5: the sound ends early")
        i, a, b = tape.f[tape.at]
        tape.at += 1
        if (a, b) == (30000, -30000):
            one += 1
        elif (a, b) == (32767, -32768):
            two += 1
        else:
            die("W5: frame %d in the file is %d,%d" % (i, a, b))
    if one + 2 * two != 16384 or two < 2400:
        die("W5: %d frames of one stream, %d of both" % (one, two))
    print("WAV_W5 ok=1 one=%d both=%d" % (one, two))

    both = list(pattern(7, 317, 24000)) + list(pattern(8, 317, 24000))
    if tape.match("W6", both) < 1920:
        die("W6: no silence, so the tick was not held")
    if tape.at != len(tape.f):
        die("%d more frames after the last sound" % (len(tape.f) - tape.at))
    print("[wavcheck] PASS")


main()
