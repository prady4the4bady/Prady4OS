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
CTRL = 100
OK, STALL = 0, 4
CAPS = 1 << 1 | 1 << 4 | 1 << 5 | 1 << 6    # connect version, endpoint size, 64-bit ids, 32-bit length
HIGH = 2                                    # usbredir's number for high speed


def kbd():
    """A boot keyboard, like QEMU's own usb-kbd."""
    cfg = bytearray(struct.pack("<BBHBBBBB", 9, 2, 34, 1, 1, 0, 0xA0, 50))
    cfg += bytes([9, 4, 0, 0, 1, 3, 1, 1, 0])
    cfg += bytes([9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0])
    cfg += bytes([7, 5, 0x81, 3, 8, 0, 7])
    dev = struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x200, 0, 0, 0, 64, 0x1209, 1, 0x100, 0, 0, 0, 1)
    return {"dev": dev, "cfg": cfg, "speed": HIGH}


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


PROFILES = {"kbd": kbd, "kbd-shortif": kbd_shortif, "kbd-short": kbd_short}


class Device(threading.Thread):
    def __init__(self, log, name, path):
        super().__init__(daemon=True)
        self.log, self.name, self.d = log, name, PROFILES[name]()
        self.config, self.ids64 = 0, False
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
        self.c.sendall(struct.pack("<IIQ" if self.ids64 else "<III", kind, len(body), ident) + body)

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
        one = lambda v: bytes([v]) + bytes(31)
        self.send(IFINFO, struct.pack("<I", 1) + one(0) + one(3) + one(1) + one(1))
        kind, size = bytearray([255] * 32), [0] * 32    # OUT endpoints 0 to 15, then IN
        kind[0] = kind[16] = 0
        size[0] = size[16] = 64
        kind[17], size[17] = 3, 8                       # interrupt IN 1
        self.send(EPINFO, bytes(kind) + bytes([7] * 32) + bytes(32) + struct.pack("<32H", *size))
        self.send(CONNECT, struct.pack("<BBBBHHH", self.d["speed"], 0, 0, 0, 0x1209, 1, 0x100))

    def answer(self):
        head = "<IIQ" if self.ids64 else "<III"
        kind, n, ident = struct.unpack(head, self.read(struct.calcsize(head)))
        b = self.read(n)
        if kind == CTRL:
            ep, req, rtype, _, val, idx, ln = struct.unpack("<BBBBHHH", b[:10])
            data, status = b"", OK
            if rtype == 0x80 and req == 6 and val >> 8 in (1, 2):
                data = bytes(self.d["dev" if val >> 8 == 1 else "cfg"][:ln])
            elif rtype & 0x80:
                status = STALL
            self.say("control %02x %02x value=%04x asked=%d sent=%d%s"
                     % (rtype, req, val, ln, len(data), " stall" if status else ""))
            sent = len(data) if rtype & 0x80 else ln
            self.send(CTRL, struct.pack("<BBBBHHH", ep, req, rtype, status, val, idx, sent) + data, ident)
        elif kind == SETCFG:
            self.config = b[0]
            self.say("configuration %d" % b[0])
            self.send(CFGSTAT, bytes([OK, self.config]), ident)
        elif kind == GETCFG:
            self.send(CFGSTAT, bytes([OK, self.config]), ident)
        elif kind in (STARTINT, STOPINT):
            self.say("interrupt endpoint %02x %s" % (b[0], "started" if kind == STARTINT else "stopped"))
            self.send(INTSTAT, bytes([OK, b[0]]), ident)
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
