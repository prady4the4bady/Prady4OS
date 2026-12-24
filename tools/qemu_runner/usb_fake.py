#!/usr/bin/env python3
"""DDR-1235: plays USB devices for QEMU's usb-redir, one for each socket.

usage: usb_fake.py <log> <profile>=<unix socket path> ...

QEMU's own devices behave. These answer with the bytes that a test wants. The
script listens and QEMU connects, so it must run first: "listening" in the log
says that every socket is there. The protocol is usbredir 0.7; QEMU takes no
device from a peer without the capabilities 4, 5 and 6.
"""
import os
import socket
import struct
import sys
import threading
import time

HELLO, CONNECT, IFINFO, EPINFO, SETCFG, GETCFG, CFGSTAT = 0, 1, 4, 5, 6, 7, 8
STARTINT, STOPINT, INTSTAT = 15, 16, 17
CTRL, INT = 100, 103
OK, STALL = 0, 4
CAPS = 1 << 1 | 1 << 4 | 1 << 5 | 1 << 6    # connect version, endpoint size, 64-bit ids, 32-bit length
FULL, HIGH = 1, 2                           # usbredir's numbers for the speeds
KBD, MOUSE, ODD = (3, 1, 1), (3, 1, 2), (255, 0, 0)     # class, subclass, protocol
NONE, SHIFT, A, B = bytes(8), bytes([2] + [0] * 7), bytes([0, 0, 4] + [0] * 5), bytes([0, 0, 5] + [0] * 5)


def packet(interface):
    return 4 if interface == MOUSE else 8


def m(buttons, right=0, down=0, wheel=0):
    """A mouse's report."""
    return bytes([buttons, right & 255, down & 255, wheel & 255])


def device(*interfaces, speed=HIGH, **how):
    """One interrupt endpoint for each interface: 81, 82, ... How it behaves:
    mute    answers nothing              stall   refuses all but these requests
    delay   seconds before each answer   nocfg   refuses GET_CONFIGURATION
    start   for an endpoint: reports each time it is started, None is a STALL
    clear   the same, once CLEAR_FEATURE(ENDPOINT_HALT) has come
    every   seconds between empty reports, without end"""
    cfg = bytearray(struct.pack("<BBHBBBBB", 9, 2, 0, len(interfaces), 1, 0, 0xA0, 50))
    for i, f in enumerate(interfaces):
        cfg += bytes([9, 4, i, 0, 1, *f, 0])
        if f[0] == 3:
            cfg += bytes([9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0])
        cfg += bytes([7, 5, 0x81 + i, 3, packet(f), 0, 7])
    struct.pack_into("<H", cfg, 2, len(cfg))
    dev = struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x200, 0, 0, 0, 64, 0x1209, 1, 0x100, 0, 0, 0, 1)
    return dict(dev=dev, cfg=cfg, speed=speed, interfaces=interfaces, **how)


def kbd():
    """A boot keyboard, like QEMU's own usb-kbd."""
    return device(KBD)


def kbd_shortif():
    """The interface descriptor says 5 bytes. What follows it starts 3, 1, 1,
    where a driver that does not look at the length finds a boot keyboard."""
    d = kbd()
    d["cfg"][9:18] = bytes([5, 4, 0, 0, 1, 3, 1, 1, 0])
    d["cfg"][17:18] = b""
    struct.pack_into("<H", d["cfg"], 2, len(d["cfg"]))
    return d


def kbd_short():
    """One byte of the 34 never comes."""
    d = kbd()
    del d["cfg"][33:]
    return d


PROFILES = {
    "kbd": kbd, "kbd-shortif": kbd_shortif, "kbd-short": kbd_short,
    # DDR-1235 section 11.3, D1 in port order, then D2 and D3
    "mute": lambda: device(KBD, mute=1),
    "stall": lambda: device(KBD, stall=1),
    "kbd-chatty": lambda: device(KBD, nocfg=1, every=0.01),
    "kbd-slow": lambda: device(KBD, delay=0.02),
    "kbd2-late": lambda: device(KBD, KBD, speed=FULL, delay=0.65),
    "odd-kbd": lambda: device(ODD, KBD),
    "kbd-full": lambda: device(KBD, speed=FULL),
    "odd": lambda: device(ODD),
    "kbd-keys": lambda: device(KBD, start={0x81: (A, NONE, B, NONE)}),
    "kbd-halt": lambda: device(KBD, start={0x81: (SHIFT, None)}, clear={0x81: (A, NONE, B, NONE)}),
    "kbd-dead": lambda: device(KBD, start={0x81: (None,)}, clear={0x81: (None,)}),
    # section 12.3, O1 to O3
    "mouse-all": lambda: device(MOUSE, start={0x81: [m(0, -128, -128)] * 10 + [m(0, 100, 50)]
                                + [m(0, 0, 1)] * 50 + [m(0, -30, -20), m(1), m(0)]
                                + [m(0, wheel=1)] * 3 + [m(0, wheel=-1)]}),
    "mouse-hold": lambda: device(MOUSE, start={0x81: [m(1)]}),
    "mouse-click": lambda: device(MOUSE, start={0x81: [m(1), m(0)]}),
    "kbd-mouse": lambda: device(KBD, MOUSE, start={0x82: [m(2), None]}, clear={0x82: [m(0, 7, 9)]}),
}


class Device(threading.Thread):
    def __init__(self, log, name, path):
        super().__init__(daemon=True)
        self.log, self.name, self.d = log, name, PROFILES[name]()
        self.config, self.ids64, self.sending = 0, False, threading.Lock()
        self.when = "start"
        if os.path.exists(path):
            os.unlink(path)
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(path)
        self.listener.listen(1)

    def say(self, text):
        self.log.write("%s: %s\n" % (self.name, text))
        self.log.flush()

    def read(self, n):
        b = b""
        while len(b) < n:
            x = self.c.recv(n - len(b))
            if not x:
                raise EOFError
            b += x
        return b

    def send(self, kind, body=b"", ident=0):
        with self.sending:
            self.c.sendall(struct.pack("<IIQ" if self.ids64 else "<III", kind, len(body), ident) + body)

    def report(self, ep, r):
        self.send(INT, struct.pack("<BBH", ep, OK if r else STALL, len(r or b"")) + (r or b""))

    def endless(self, ep):
        try:
            while True:
                self.report(ep, NONE)
                time.sleep(self.d["every"])
        except OSError:
            pass

    def run(self):
        self.c, _ = self.listener.accept()
        try:
            self.greet()
            while True:
                self.answer()
        except (EOFError, OSError):
            self.say("closed")

    def greet(self):
        self.send(HELLO, b"pradyos usb_fake".ljust(64, b"\0") + struct.pack("<I", CAPS))
        _, n, _ = struct.unpack("<III", self.read(12))
        peer = self.read(n)[64:]
        self.ids64 = len(peer) >= 4 and bool(struct.unpack_from("<I", peer)[0] & 1 << 5)
        ifs = self.d["interfaces"]
        row = lambda v: bytes(v).ljust(32, b"\0")
        self.send(IFINFO, struct.pack("<I", len(ifs)) + row(range(len(ifs)))
                  + b"".join(row(f[k] for f in ifs) for k in range(3)))
        kind, size, owner = bytearray([255] * 32), [0] * 32, bytearray(32)    # OUT 0 to 15, then IN
        kind[0] = kind[16] = 0
        size[0] = size[16] = 64
        for i in range(len(ifs)):                       # interrupt IN 1, 2, ...
            kind[17 + i], size[17 + i], owner[17 + i] = 3, packet(ifs[i]), i
        self.send(EPINFO, bytes(kind) + bytes([7] * 32) + bytes(owner) + struct.pack("<32H", *size))
        self.send(CONNECT, struct.pack("<BBBBHHH", self.d["speed"], 0, 0, 0, 0x1209, 1, 0x100))

    def answer(self):
        head = "<IIQ" if self.ids64 else "<III"
        kind, n, ident = struct.unpack(head, self.read(struct.calcsize(head)))
        b = self.read(n)
        if kind in (CTRL, SETCFG, GETCFG):
            if "mute" in self.d:
                self.say("no answer to packet type %d" % kind)
                return
            time.sleep(self.d.get("delay", 0))
        if kind == CTRL:
            ep, req, rtype, _, val, idx, ln = struct.unpack("<BBBBHHH", b[:10])
            data, status = b"", OK
            if "stall" in self.d:
                status = STALL
            elif rtype == 0x80 and req == 6 and val >> 8 in (1, 2):
                data = bytes(self.d["dev" if val >> 8 == 1 else "cfg"][:ln])
            elif rtype & 0x80:
                status = STALL
            self.say("control %02x %02x value=%04x asked=%d sent=%d%s"
                     % (rtype, req, val, ln, len(data), " stall" if status else ""))
            sent = len(data) if rtype & 0x80 else ln
            self.send(CTRL, struct.pack("<BBBBHHH", ep, req, rtype, status, val, idx, sent) + data, ident)
            if rtype == 0x02 and req == 1:              # CLEAR_FEATURE for an endpoint
                self.when = "clear"
        elif kind == SETCFG:
            self.config = b[0]
            self.say("configuration %d" % b[0])
            self.send(CFGSTAT, bytes([OK, self.config]), ident)
        elif kind == GETCFG:
            self.send(CFGSTAT, bytes([STALL if "nocfg" in self.d else OK, self.config]), ident)
        elif kind in (STARTINT, STOPINT):
            self.say("interrupt endpoint %02x %s" % (b[0], "started" if kind == STARTINT else "stopped"))
            self.send(INTSTAT, bytes([OK, b[0]]), ident)
            if kind == STARTINT:
                for r in self.d.get(self.when, {}).get(b[0], ()):
                    self.report(b[0], r)
                if "every" in self.d:
                    threading.Thread(target=self.endless, args=(b[0],), daemon=True).start()
        else:
            self.say("not answered: packet type %d" % kind)


def main():
    log = open(sys.argv[1], "w")
    for a in sys.argv[2:]:
        name, path = a.split("=", 1)
        Device(log, name, path).start()
    log.write("listening\n")
    log.flush()
    while True:
        time.sleep(60)


main()
