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

import usb_image

HELLO, CONNECT, RESET, IFINFO, EPINFO, SETCFG, GETCFG, CFGSTAT = 0, 1, 3, 4, 5, 6, 7, 8
STARTINT, STOPINT, INTSTAT = 15, 16, 17
CTRL, BULK, INT = 100, 101, 103
CANCEL = 21
OK, STALL = 0, 4
CAPS = 1 << 1 | 1 << 4 | 1 << 5 | 1 << 6    # connect version, endpoint size, 64-bit ids, 32-bit length
LOW, FULL, HIGH = 0, 1, 2                   # usbredir's numbers for the speeds
KBD, MOUSE, ODD, DISK = (3, 1, 1), (3, 1, 2), (255, 0, 0), (8, 6, 0x50)     # class, subclass, protocol
NONE, SHIFT, A, B = bytes(8), bytes([2] + [0] * 7), bytes([0, 0, 4] + [0] * 5), bytes([0, 0, 5] + [0] * 5)


def packet(interface):
    return 4 if interface == MOUSE else 8


def endpoints(i, f, speed):
    """What interface i has: address, kind (2 bulk, 3 interrupt), packet size. A disk
    gets 81 and 01, any other gets 81; the next interface 82, and so on."""
    if f == DISK:
        size = 64 if speed == FULL else 512
        return [(0x81 + i, 2, size), (0x01 + i, 2, size)]
    return [(0x81 + i, 3, packet(f))]


def m(buttons, right=0, down=0, wheel=0):
    """A mouse's report."""
    return bytes([buttons, right & 255, down & 255, wheel & 255])


def device(*interfaces, speed=HIGH, **how):
    """One device, with these interfaces. How it behaves:
    mute    answers nothing              stall   refuses all but these requests
    delay   seconds before each answer   nocfg   refuses GET_CONFIGURATION
    start   for an endpoint: reports each time it is started, None is a STALL
    clear   the same, once CLEAR_FEATURE(ENDPOINT_HALT) has come
    every   seconds between empty reports, without end"""
    cfg = bytearray(struct.pack("<BBHBBBBB", 9, 2, 0, len(interfaces), 1, 0, 0xA0, 50))
    for i, f in enumerate(interfaces):
        eps = endpoints(i, f, speed)
        cfg += bytes([9, 4, i, 0, len(eps), *f, 0])
        if f[0] == 3:
            cfg += bytes([9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0])
        for addr, kind, size in eps:
            cfg += struct.pack("<BBBBHB", 7, 5, addr, kind, size, 7 if kind == 3 else 0)
    struct.pack_into("<H", cfg, 2, len(cfg))
    size0 = 8 if speed == LOW else 64
    dev = struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x200, 0, 0, 0, size0, 0x1209, 1, 0x100, 0, 0, 0, 1)
    return dict(dev=dev, cfg=cfg, size0=size0, speed=speed, interfaces=interfaces, **how)


def hub(ports, claims={}, speed=HIGH, kind=0x29, cut=None, good=1, late=0):
    """A hub that claims devices. QEMU knows none of them, so each fails when it gets
    its address. `claims` says for a port what happens there:
    ghost   a device, on once its port has power and enabled by a reset
    stuck   its reset never ends         off    its reset ends, but the port stays off
    mute    a ghost, and the request to switch its port off gets no answer
    kind, cut   the type in the hub descriptor, and how much of it is sent
    good, late  when the hub says that its power is good (in 2 ms), and after how
                many seconds a device shows up"""
    d = device((9, 0, 0), speed=speed)
    mask = bytes(2 * (ports // 8 + 1))
    d["hub"] = bytes([7 + len(mask), kind, ports, 0, 0, good, 0]) + mask
    if cut is not None:
        d["hub"] = d["hub"][:cut]
    return dict(d, claims=claims, late=late)


def stick(name="empty", *more, kind=0, block=512, wait=(), **faults):
    """A disk, unit 0 of interface 0, with the contents that usb_image.py gives it.
    kind    what INQUIRY says it is          block   the size of a sector
    wait    the answers to TEST UNIT READY, one after the other, as sense data (key,
            code); the last one for ever, unless it is None: ready
    What it does wrong at a sector, F16 to F128, is in class Stick."""
    size, orders = usb_image.FAKES.get(name, (200, []))
    return dict(device(DISK, *more), stick=dict(name=name, size=size, orders=orders, kind=kind,
                                                block=block, wait=list(wait), faulty=name == "faults"))


def volume(name, fault):
    """A stick with the image that usb_fat_image.py made; `fault` is what it does at the
    sector in <name>.lba. A write shows up in the log."""
    where = "%s/%s" % (os.environ["USB_IMAGES"], name)
    d, disk = stick(name), open(where + ".img", "rb").read()
    d["stick"].update(disk=disk, size=len(disk) // 512, at={int(open(where + ".lba").read()): fault})
    return d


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
    # section 13.3, T1 to T4
    "kbd-low": lambda: device(KBD, speed=LOW),
    "hub-deep": lambda: hub(4, speed=FULL),
    "hub-none": lambda: hub(0),
    "hub-type": lambda: hub(4, kind=0x2A),
    "hub-short": lambda: hub(4, cut=6),
    "hub-stall": lambda: hub(4, cut=0),
    "hub-wide": lambda: hub(255, {15: "ghost", 16: "ghost"}, good=200, late=0.4),
    "hub-odd": lambda: hub(4, {1: "stuck", 2: "off", 3: "ghost"}),
    "hub-flood": lambda: hub(15, dict.fromkeys(range(1, 16), "ghost")),
    "hub-mute": lambda: hub(4, {1: "mute"}, speed=FULL),
    # section 14.3, R2 and R3
    "disk-cd": lambda: stick(kind=5),
    "disk-empty": lambda: stick(wait=[(2, 0x3A)]),
    "disk-4096": lambda: stick(block=4096),
    "disk-never": lambda: stick(wait=[(2, 4)]),
    "disk-late": lambda: stick("late", wait=[(6, 0x28)] + [(2, 4)] * 5 + [None]),
    "disk-kbd": lambda: stick("disk-kbd", KBD),
    "disk-faults": lambda: stick("faults"),
    "disk-silent": lambda: stick("silent"),
    # section 15.3, boot YC
    "disk-slow": lambda: volume("slow", 97),
    "disk-badfat": lambda: volume("badfat", 16),
}


class Stick:
    """The disk side of one device. Bulk-only: a command block, data, a status block.
    `ask` gets one transfer and gives back (status, data), or None for silence.

    The firmware looks at each disk as well. For it there is no medium. All this starts
    when somebody reads the 18 bytes of the device descriptor: the kernel does."""

    def __init__(self, how, say):
        self.how, self.say = how, say
        self.disk = bytearray(how["disk"]) if "disk" in how else usb_image.fresh(how["name"], how["size"], how["orders"])
        self.done, self.awake = set(), False
        self.sense, self.tag, self.wait = (0, 0), 0, how["wait"]
        self.reset()

    def reset(self):
        self.stage, self.broken = "command", False
        self.halted = set()

    def once(self, what):
        """True the first time."""
        new = what not in self.done
        self.done.add(what)
        return new

    def ask(self, out, data, room):
        if self.broken or out in self.halted:       # until it is reset, or this end is
            return STALL, b""
        if self.stage == "command":
            return self.command(data) if out else self.refuse("asked for data, there is no command")
        if self.stage == "data" and out == self.out:
            return self.move(data, room)
        if self.stage == "status" and not out:
            return self.end()
        return self.refuse("wrong direction in the stage " + self.stage)

    def refuse(self, why):
        self.say("disk: " + why)
        self.broken = True
        return STALL, b""

    def command(self, b):
        if len(b) != 31 or b[:4] != b"USBC" or b[13] or not 1 <= b[14] <= 16:
            return self.refuse("not a command block: " + bytes(b).hex())
        self.old, self.tag = self.tag, b[4:8]
        self.len, self.out = struct.unpack_from("<I", b, 8)[0], not b[12] & 0x80
        self.op, self.lba = b[15], struct.unpack_from(">I", b, 17)[0]
        self.count = struct.unpack_from(">H", b, 22)[0]
        self.rest, self.status, self.fault = 0, 0, None
        if not self.awake:
            self.answer = self.no_medium()
        else:
            self.answer = self.carry_out()
        self.taken = b""
        self.stage = "data" if self.len else "status"
        if self.fault == 40 and self.once(40):
            return self.refuse("fault 40")
        return OK, b""

    def fail(self, key, code):
        self.sense, self.status, self.rest = (key, code), 1, self.len
        return b""

    def asked_why(self):
        (key, code), self.sense = self.sense, (0, 0)
        return bytes([0x70, 0, key, 0, 0, 0, 0, 10, 0, 0, 0, 0, code, 0, 0, 0, 0, 0])

    def inquiry(self, kind):
        return bytes([kind, 0x80, 6, 2, 31, 0, 0, 0]) + b"PRADYOS SCRIPTED DISK     1   "[:28]

    def no_medium(self):
        if self.op == 0x12:
            return self.inquiry(0)
        return self.asked_why() if self.op == 0x03 else self.fail(2, 0x3A)

    def carry_out(self):
        if self.op == 0x12:
            return self.inquiry(self.how["kind"])
        if self.op == 0x03:
            return self.asked_why()
        if self.op == 0x00:
            answer = (self.wait.pop(0) if len(self.wait) > 1 else self.wait[0]) if self.wait else None
            return self.fail(*answer) if answer else b""
        if self.op == 0x25:
            return struct.pack(">II", self.how["size"] - 1, self.how["block"])
        if self.op == 0x35:
            self.say("disk: flush")
            return b""
        if self.op not in (0x28, 0x2A) or self.lba + self.count > self.how["size"]:
            return self.fail(5, 0x20)
        if self.how["name"] == "silent" and self.lba == 8:
            self.fault = 96
        elif self.how["faulty"] and self.lba in (16, 32, 36, 40, 44, 48, 52, 64, 72, 96, 128):
            self.fault = self.lba
        for lba, fault in self.how.get("at", {}).items():
            if self.lba <= lba < self.lba + self.count:
                self.fault = fault
        if self.op == 0x2A and "at" in self.how:
            self.say("disk: write at sector %d" % self.lba)
        if self.fault == 16:
            return self.fail(3, 0x11)
        if self.fault == 64 and self.op == 0x2A and self.once(64):
            return self.fail(6, 0x29)
        if self.fault == 128:
            return self.fail(6, 0x28)
        return bytes(self.disk[self.lba * 512:(self.lba + self.count) * 512]) if self.op == 0x28 else b""

    def move(self, data, room):
        if self.fault == 97 or (self.fault == 96 and (self.how["name"] == "silent" or self.once(96))):
            self.say("disk: no answer at sector %d" % self.lba)
            return None
        if self.out:
            self.taken += data
            if len(self.taken) < self.len:
                return OK, b""
            self.stage = "status"
            if not self.status and self.op == 0x2A:
                self.disk[self.lba * 512:self.lba * 512 + len(self.taken)] = self.taken
            return OK, b""
        self.stage = "status"
        if self.status:                             # it has nothing to send
            self.halted.add(0)
            return STALL, b""
        b = self.answer[:min(self.len, room)]
        self.rest = self.len - len(b)
        if self.fault == 44:
            b, self.rest = b[:256], 256
        if self.fault == 52 and self.once(52):
            b = b * 2
        return OK, b

    def end(self):
        if self.fault == 48 and self.once(48):
            self.halted.add(0)
            return STALL, b""
        tag, status, rest = self.tag, self.status, self.rest
        self.stage = "command"
        if self.fault == 32 and self.once(32):
            status, self.broken = 2, True
        if self.fault == 36 and self.once(36):
            tag = self.old
        if self.fault == 72:
            rest = 512
        return OK, b"USBS" + tag + struct.pack("<IB", rest, status)


class Device(threading.Thread):
    def __init__(self, log, name, path):
        super().__init__(daemon=True)
        self.log, self.name, self.d = log, name, PROFILES[name]()
        self.config, self.ids64, self.sending = 0, False, threading.Lock()
        self.when = "start"
        self.power, self.reset = {}, {}                 # a hub: since when, and what came of it
        self.stick = Stick(self.d["stick"], self.say) if "stick" in self.d else None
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
        size[0] = size[16] = self.d["size0"]
        for i, f in enumerate(ifs):
            for addr, what, n in endpoints(i, f, self.d["speed"]):
                at = (addr & 15) + (16 if addr & 0x80 else 0)
                kind[at], size[at], owner[at] = what, n, i
        self.send(EPINFO, bytes(kind) + bytes([7] * 32) + bytes(owner) + struct.pack("<32H", *size))
        self.send(CONNECT, struct.pack("<BBBBHHH", self.d["speed"], 0, 0, 0, 0x1209, 1, 0x100))

    def port(self, rtype, req, val, n):
        """A request to a hub about one of its ports: the answer, or None for silence."""
        claim = self.d["claims"].get(n)
        if rtype == 0x23 and req == 3 and val == 8:
            self.power.setdefault(n, time.monotonic())
        elif rtype == 0x23 and req == 3 and val == 4:
            self.reset[n] = {"stuck": 0x000010, "off": 0x100000}.get(claim, 0x100002)
        elif rtype == 0x23 and req == 1 and val == 20:
            self.reset[n] &= ~0x100000
        elif rtype == 0x23 and req == 1 and val == 1:
            if claim == "mute":
                return None
            self.reset[n] = 0
        if rtype != 0xA3:
            return b""
        here = claim and time.monotonic() - self.power.get(n, 1e99) >= self.d["late"]
        return struct.pack("<I", (n in self.power) << 8 | bool(here) | self.reset.get(n, 0))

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
            elif "hub" in self.d and rtype == 0xA0 and req == 6:
                data = self.d["hub"][:ln]
                status = OK if data else STALL
            elif "hub" in self.d and rtype in (0x23, 0xA3):
                data = self.port(rtype, req, val, idx)
            elif rtype & 0x80:
                status = STALL
            self.say("control %02x %02x value=%04x index=%d asked=%d sent=%d%s"
                     % (rtype, req, val, idx, ln, len(data or b""), " stall" if status else ""))
            if data is None:
                self.say("no answer to that")
                return
            sent = len(data) if rtype & 0x80 else ln
            self.send(CTRL, struct.pack("<BBBBHHH", ep, req, rtype, status, val, idx, sent) + data, ident)
            if rtype == 0x02 and req == 1:              # CLEAR_FEATURE for an endpoint
                self.when = "clear"
            if self.stick and rtype == 0x02 and req == 1:
                self.stick.halted.discard(not idx & 0x80)
            if self.stick and rtype == 0x21 and req == 0xFF:
                self.stick.reset()
            if self.stick and val == 0x0100 and ln == 18:
                self.stick.awake = True
        elif kind == BULK and self.stick:
            ep, _, n, _, high = struct.unpack("<BBHIH", b[:10])
            r = self.stick.ask(not ep & 0x80, b[10:], n | high << 16)
            if r:
                n = len(r[1]) if ep & 0x80 or r[0] else len(b) - 10
                self.send(BULK, struct.pack("<BBHIH", ep, r[0], n & 65535, 0, n >> 16) + r[1], ident)
        elif kind == CANCEL:
            pass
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
        elif kind == RESET:
            self.say("reset")
            self.power, self.reset = {}, {}
            if self.stick:
                self.stick.reset()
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
