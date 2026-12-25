#!/usr/bin/env python3
"""The other end of the wire (DDR-1239): a small host for smoke-wire and, with
the third argument `6`, a small IPv6 router for smoke-ipv6.

QEMU's `-netdev dgram` hands every Ethernet frame of the guest to a unix socket
and takes frames from another. No root and no TAP device are needed. Unlike
QEMU's user-mode network this peer can send frames the guest did not ask for,
wrong ones included, and it checks every checksum the guest sends.

usage: wirepeer.py <directory> <log> [6]

The directory holds guest.sock (QEMU's end) and peer.sock (ours). A file `done`
appears there when the last arm has run. Only our own code is on this end: this
shows the kernel against the protocol as written here, not against another
operating system.
"""
import os
import select
import socket
import struct
import sys
import time

MAC = bytes.fromhex("02505241444f")          # locally administered
BCAST = b"\xff" * 6
IP = bytes([10, 88, 0, 1])
LEASE = bytes([10, 88, 0, 15])               # no other gate uses this network
MASK = bytes([255, 255, 255, 0])
# IPv6: the network kept for documentation (RFC 3849), so nothing real is named.
LL6 = bytes.fromhex("fe80") + b"\0" * 13 + b"\x01"
NET6 = bytes.fromhex("20010db800880000")     # the network we advertise
FAR6 = bytes.fromhex("20010db800890000")     # advertised with a wrong hop limit first
OWN6 = NET6 + b"\0" * 7 + b"\x01"
ALL6 = bytes.fromhex("ff02") + b"\0" * 13 + b"\x01"
NINE = bytes([10, 88, 0, 9])                 # a second address of ours, for the firewall
SERVE = (7777, 7999)                         # our echo servers, for both kinds of address
SEG = 512                                    # bytes in one TCP segment we send
WINDOW = 4096                                # bytes sent and not yet echoed


def csum(data):
    if len(data) & 1:
        data += b"\0"
    s = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


def l4sum(src, dst, proto, seg):
    return csum(src + dst + struct.pack("!BBH", 0, proto, len(seg)) + seg)


def ipv4(src, dst, proto, body, ident=0, badsum=False, extra=0, frag=0):
    """`extra` is added to the length field: a header that claims too much.
    `frag` is the field with the fragment's place and the "more follows" bit."""
    h = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(body) + extra, ident, frag,
                    64, proto, 0, src, dst)
    c = csum(h) ^ (0x5555 if badsum else 0)
    return h[:10] + struct.pack("!H", c) + h[12:] + body


def l4sum6(src, dst, proto, seg):
    return csum(src + dst + struct.pack("!IHBB", len(seg), 0, 0, proto) + seg)


def ipv6(src, dst, proto, body, hop=255):
    return struct.pack("!IHBB", 6 << 28, len(body), proto, hop) + src + dst + body


def icmp6(src, dst, kind, body, hop=255):
    """`body` starts behind the checksum field."""
    m = struct.pack("!BBH", kind, 0, 0) + body
    return ipv6(src, dst, 58, m[:2] + struct.pack("!H", l4sum6(src, dst, 58, m)) + m[4:], hop)


def router_adv(net, hop=255):
    """One /64, for addresses the host makes by itself; valid for an hour."""
    return icmp6(LL6, ALL6, 134, struct.pack("!BBHII", 64, 0, 1800, 0, 0)
                 + bytes([1, 1]) + MAC
                 + struct.pack("!BBBBIII", 3, 4, 64, 0xc0, 3600, 3600, 0) + net + b"\0" * 8, hop)


def eui64(mac):
    return bytes([mac[0] ^ 2]) + mac[1:3] + b"\xff\xfe" + mac[3:6]


def icmp_echo(ident, seq, data):
    h = struct.pack("!BBHHH", 8, 0, 0, ident, seq) + data
    return h[:2] + struct.pack("!H", csum(h)) + h[4:]


def tcp_seg(src, dst, sport, dport, seq, ack, flags, data=b"", opt=b"", badsum=False):
    h = struct.pack("!HHIIBBHHH", sport, dport, seq & 0xffffffff, ack & 0xffffffff,
                    (5 + len(opt) // 4) << 4, flags, 8192, 0, 0) + opt + data
    c = l4sum(src, dst, 6, h) ^ (0x5555 if badsum else 0)
    return h[:16] + struct.pack("!H", c) + h[18:]


def udp(sport, dport, data, dst):
    u = struct.pack("!HHHH", sport, dport, 8 + len(data), 0) + data
    return ipv4(IP, dst, 17, u[:6] + struct.pack("!H", l4sum(IP, dst, 17, u) or 0xffff) + u[8:])


FIN, SYN, RST, PSH, ACK = 1, 2, 4, 8, 16


class Wire:
    def __init__(self, directory, log):
        self.dir = directory
        self.guest = os.path.join(directory, "guest.sock")
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(os.path.join(directory, "peer.sock"))
        self.sock.settimeout(2)
        self.log = open(log, "w", buffering=1)
        self.gmac = None                     # the guest's address, once it spoke
        self.leased = False
        self.badsum = 0
        self.route = False                   # answer router solicitations
        self.asked = []                      # addresses the guest asked about before use
        self.used = []                       # addresses it sent from
        self.rx = []                         # parsed packets nobody has taken yet
        self.conns = {}                      # connections to our servers: [next, sent]
        self.served = set()                  # (4 or 6, port) that got its data back
        self.other = []                      # ports asked for in our networks and not served
        self.mapped = 0                      # IPv6 packets to ::ffff:a.b.c.d
        self.ports = SERVE
        self.held = None                     # with [], data to port 7999 waits for held[0]()
        self.syns = []                       # (4 or 6, port) of what reached our servers
        self.segs = 0                        # segments of IPv6 connections to port 7777
        self.errs = 0                        # ICMP errors
        self.lie = False                     # a wrong answer before each right one
        self.meter = None                    # with []: (when, bytes) of frames from port 8007

    def say(self, line):
        self.log.write(line + "\n")

    # ---- frames ----------------------------------------------------------
    def send(self, dst, etype, body):
        frame = (dst + MAC + struct.pack("!H", etype) + body).ljust(60, b"\0")
        try:
            self.sock.sendto(frame, self.guest)
            return True
        except OSError:                      # QEMU is not up yet, or it is gone
            return False

    def send_ip(self, body):
        return self.send(self.gmac or BCAST, 0x0800, body)

    def send_ip6(self, body):
        d = body[24:40]
        mac = b"\x33\x33" + d[12:] if d[0] == 0xff else self.gmac or BCAST
        return self.send(mac, 0x86dd, body)

    def poll(self, timeout):
        """Take in what arrives within `timeout` seconds, or one batch of it."""
        r, _, _ = select.select([self.sock], [], [], max(0, timeout))
        while r:
            self.frame(self.sock.recv(65536))
            r, _, _ = select.select([self.sock], [], [], 0)

    def wait(self, want, timeout):
        """The first queued packet `want` accepts, waiting up to `timeout`."""
        end = time.monotonic() + timeout
        while True:
            for i, p in enumerate(self.rx):
                if want(p):
                    return self.rx.pop(i)
            left = end - time.monotonic()
            if left <= 0:
                return None
            self.poll(left)

    def frame(self, f):
        if len(f) < 14:
            return
        self.gmac = f[6:12]
        etype, body = struct.unpack("!H", f[12:14])[0], f[14:]
        if etype == 0x0806:
            self.arp(body)
        elif etype == 0x0800:
            self.ip4(body)
        elif etype == 0x86dd:
            self.ip6(body)

    def ip6(self, b):
        if len(b) < 40 or b[0] >> 4 != 6:
            return
        size, proto, hop = struct.unpack("!HBB", b[4:8])
        src, dst, p = b[8:24], b[24:40], b[40:40 + size]
        if len(p) != size:
            self.badsum += 1
            return
        if proto == 0 and len(p) >= 8:       # options for routers, on multicast reports
            proto, p = p[0], p[8 + p[1] * 8:]
        if src != b"\0" * 16 and src not in self.used:
            self.used.append(src)
        if proto not in (6, 58):
            return
        if l4sum6(src, dst, proto, p):
            self.badsum += 1
            return
        self.mapped += dst[:12] == b"\0" * 10 + b"\xff\xff"
        if proto == 6:
            sp, dp, seq, ack, off, fl = struct.unpack("!HHIIBB", p[:14])
            if dp < 40000:                   # not one of the connections we opened
                self.serve(6, src, dst, p)
                return
            self.rx.append(("tcp6", dp, sp, seq, ack, fl, p[(off >> 4) * 4:]))
        elif p[0] in (1, 4):
            self.errs += 1
        elif p[0] == 129:
            ident, seq = struct.unpack("!HH", p[4:8])
            self.rx.append(("pong6", ident, seq, p[8:], src))
        elif p[0] == 133 and self.route:
            self.send_ip6(router_adv(NET6))
        elif p[0] == 135 and hop == 255:
            want = p[8:24]
            if src == b"\0" * 16:            # is anybody using it? Nobody is.
                self.asked.append(want)
            elif want in (LL6, OWN6):
                self.send_ip6(icmp6(want, src, 136, struct.pack("!I", 0x60000000)
                                    + want + bytes([2, 1]) + MAC))

    # ---- servers: echo on SERVE, names on port 53 -------------------------
    def serve(self, kind, src, dst, p):
        """One TCP segment to us. The wire loses nothing here, so nothing is ever
        sent again from this end; what the guest repeats is acknowledged. Two test
        programs of every boot call 192.0.2.1 and we are their gateway: that is
        not for us and gets no answer."""
        if dst[:3] != IP[:3] and dst[:4] != NET6[:4]:
            return
        sp, dp, seq, ack, off, fl = struct.unpack("!HHIIBB", p[:14])
        data = p[(off >> 4) * 4:]

        def out(at, nxt, flags, body=b""):
            if kind == 4:
                self.send_ip(ipv4(dst, src, 6, tcp_seg(dst, src, dp, sp, at, nxt, flags, body)))
            else:
                h = struct.pack("!HHIIBBHHH", dp, sp, at & 0xffffffff, nxt & 0xffffffff,
                                5 << 4, flags, 8192, 0, 0) + body
                h = h[:16] + struct.pack("!H", l4sum6(dst, src, 6, h)) + h[18:]
                self.send_ip6(ipv6(dst, src, 6, h, 64))
        key = (src, sp, dp)
        self.segs += kind == 6 and dp == 7777
        if fl & SYN:
            self.syns.append((kind, dp))
        if fl & RST:
            self.conns.pop(key, None)
        elif dp not in self.ports or dst not in (IP, OWN6):
            if fl & SYN:
                self.other.append(dp)
                out(0, seq + 1, RST | ACK)
        elif fl & SYN:
            self.conns[key] = [seq + 1, 5001]
            out(5000, seq + 1, SYN | ACK)
        elif key in self.conns:
            c = self.conns[key]
            if (data or fl & FIN) and seq == c[0]:
                c[0] = (seq + len(data) + (fl & FIN)) & 0xffffffff
                at = c[1]
                if data and dp == 7999 and self.held is not None:
                    def answer():
                        c[1] += len(data)
                        out(at, c[0], ACK | PSH, data)
                    self.held.append((data, answer))
                    out(at, c[0], ACK)
                    return
                c[1] += len(data) + (fl & FIN)
                out(at, c[0], ACK | (fl & FIN) | (PSH if data else 0), data)
                if data:
                    self.served.add((kind, dp))
            elif data or fl & FIN:
                out(c[1], c[0], ACK)

    def name(self, src, sport, q):
        """six.test is this machine; no other name exists."""
        end = q.index(b"\0", 12) + 5
        kind = struct.unpack("!H", q[end - 4:end - 2])[0]
        data = {1: IP, 28: OWN6}.get(kind) if q[12:end - 4] == b"\x03six\x04test\0" else None
        r = q[:2] + struct.pack("!HHHHH", 0x8180 if data else 0x8183, 1, bool(data), 0, 0) + q[12:end]
        if data:
            r += struct.pack("!HHHIH", 0xc00c, kind, 1, 60, len(data)) + data
        if self.lie:                         # right in all but the port it comes from
            self.send_ip(udp(54, sport, r, src))
        u = struct.pack("!HHHH", 53, sport, 8 + len(r), 0) + r
        self.send_ip(ipv4(IP, src, 17, u[:6] + struct.pack("!H", l4sum(IP, src, 17, u) or 0xffff) + u[8:]))

    def arp(self, b):
        if len(b) < 28:
            return
        op, sha, spa, tpa = struct.unpack("!H", b[6:8])[0], b[8:14], b[14:18], b[24:28]
        if op == 1 and tpa in (IP, NINE):
            self.send(sha, 0x0806, struct.pack("!HHBBH", 1, 0x0800, 6, 4, 2)
                      + MAC + tpa + sha + spa)
        elif op == 2:
            self.rx.append(("arp", sha, spa))

    def ip4(self, b):
        if len(b) < 20 or b[0] != 0x45:
            return
        total = struct.unpack("!H", b[2:4])[0]
        if total > len(b) or csum(b[:20]):
            self.badsum += 1
            return
        proto, src, dst, p = b[9], b[12:16], b[16:20], b[20:total]
        if proto == 1:
            if csum(p):
                self.badsum += 1
            elif p[0] == 3:
                self.errs += 1
            elif p[0] == 0:
                ident, seq = struct.unpack("!HH", p[4:8])
                self.rx.append(("pong", ident, seq, p[8:]))
        elif proto == 6:
            if l4sum(src, dst, 6, p):
                self.badsum += 1
                return
            sp, dp, seq, ack, off, fl = struct.unpack("!HHIIBB", p[:14])
            if self.meter is not None and sp == 8007:
                self.meter.append((time.monotonic(), 14 + total))
            if dp < 40000:
                self.serve(4, src, dst, p)
                return
            self.rx.append(("tcp", dp, sp, seq, ack, fl, p[(off >> 4) * 4:]))
        elif proto == 17:
            if p[6:8] != b"\0\0" and l4sum(src, dst, 17, p):
                self.badsum += 1
            elif struct.unpack("!H", p[2:4])[0] == 67:
                self.dhcp(p[8:])
            elif struct.unpack("!H", p[2:4])[0] == 53 and dst == IP and len(p) > 24:
                self.name(src, struct.unpack("!H", p[:2])[0], p[8:])

    # ---- DHCP server: one lease, for whoever asks ------------------------
    def dhcp(self, m):
        if len(m) < 241 or m[0] != 1:
            return
        kind, i = 0, 240
        while i + 1 < len(m) and m[i] != 255:
            if m[i] == 0:
                i += 1
                continue
            if m[i] == 53:
                kind = m[i + 2]
            i += 2 + m[i + 1]
        if kind not in (1, 3):               # DISCOVER, REQUEST
            return
        opt = (b"\x63\x82\x53\x63" + bytes([53, 1, 2 if kind == 1 else 5])
               + bytes([54, 4]) + IP + bytes([51, 4]) + struct.pack("!I", 86400)
               + bytes([1, 4]) + MASK + bytes([3, 4]) + IP + bytes([6, 4]) + IP + b"\xff")
        r = (bytes([2, 1, 6, 0]) + m[4:8] + b"\0" * 4 + b"\0" * 4 + LEASE + IP
             + b"\0" * 4 + m[28:44] + b"\0" * 192 + opt).ljust(300, b"\0")
        u = struct.pack("!HHHH", 67, 68, 8 + len(r), 0) + r
        c = l4sum(IP, b"\xff" * 4, 17, u) or 0xffff
        u = u[:6] + struct.pack("!H", c) + u[8:]
        self.send(BCAST, 0x0800, ipv4(IP, b"\xff" * 4, 17, u))
        if kind == 3:
            self.leased = True

    # ---- things to ask the guest -----------------------------------------
    def ping(self, ident, seq, size, tries=5):
        data = bytes((seq * 7 + i) & 0xff for i in range(size))
        for _ in range(tries):
            self.send_ip(ipv4(IP, LEASE, 1, icmp_echo(ident, seq, data)))
            p = self.wait(lambda p: p[0] == "pong" and p[1:3] == (ident, seq), 2)
            if p:
                return int(p[3] == data)
        return 0


def ping6(w, dst, ident, seq, size, tries=5):
    data = bytes((seq * 7 + i) & 0xff for i in range(size))
    for _ in range(tries):
        w.send_ip6(icmp6(OWN6, dst, 128, struct.pack("!HH", ident, seq) + data, 64))
        p = w.wait(lambda p: p[0] == "pong6" and p[1:3] == (ident, seq), 2)
        if p:
            return int(p[3] == data and p[4] == dst)
    return 0


def address_in(w, net, timeout):
    """The address the guest made for `net`, once it has asked whether it is free."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        for a in w.asked:
            if a[:8] == net:
                return a
        w.poll(0.25)
    return None


def closed6(w, dst, sport):
    """1 when a connection request to port 8007 is refused with a reset."""
    for _ in range(5):
        h = struct.pack("!HHIIBBHHH", sport, 8007, 77, 0, 5 << 4, SYN, 8192, 0, 0)
        h = h[:16] + struct.pack("!H", l4sum6(OWN6, dst, 6, h)) + h[18:]
        w.send_ip6(ipv6(OWN6, dst, 6, h, 64))
        p = w.wait(lambda p: p[0] == "tcp6" and p[1] == sport, 2)
        if p:
            return int(bool(p[5] & RST))
    return 0


class Tcp:
    """One connection opened by us. With `lossy` every fourth new data segment
    is lost once, in each direction. A gap in what the guest sent is met with
    silence: repeated acknowledgements would make it send again without its
    timer, and the timer is what the test is about."""

    def __init__(self, wire, sport, dport, lossy=False, me=IP):
        self.me, self.gaps = me, 0
        self.w, self.sport, self.dport, self.lossy = wire, sport, dport, lossy
        self.iss = 0x10000000 + sport
        self.nxt = 0                         # next sequence number we expect
        self.una = 0                         # bytes of ours acknowledged
        self.got = b""
        self.in_new = 0
        self.lost_in = set()
        self.resent = 0
        self.peer_fin = False

    def out(self, off, flags, data=b"", opt=b""):
        self.w.send_ip(ipv4(self.me, LEASE, 6, tcp_seg(self.me, LEASE, self.sport, self.dport,
                       self.iss + off, self.nxt, flags, data, opt)))

    def mine(self, p):
        return p[0] == "tcp" and p[1] == self.sport and p[2] == self.dport

    def open(self):
        for _ in range(10):
            self.w.send_ip(ipv4(self.me, LEASE, 6, tcp_seg(self.me, LEASE, self.sport, self.dport,
                           self.iss, 0, SYN, b"", b"\x02\x04\x05\xb4")))
            p = self.w.wait(self.mine, 2)
            if p and p[5] & (SYN | ACK) == SYN | ACK and p[4] == self.iss + 1:
                self.nxt = p[3] + 1
                self.out(1, ACK)
                return True
        return False

    def take(self, p):
        """One segment from the guest. True when it must be acknowledged."""
        _, _, _, seq, ack, fl, data = p
        rel = (seq - self.nxt) & 0xffffffff
        if rel >= 1 << 31:
            rel -= 1 << 32
        if data and self.lossy and rel == 0:
            if seq in self.lost_in:
                self.resent += 1
                self.lost_in.discard(seq)
            else:
                self.in_new += 1
                if self.in_new % 4 == 0:
                    self.lost_in.add(seq)
                    return False             # it never arrived
        acked = (ack - self.iss - 1) & 0xffffffff
        if fl & ACK and self.una < acked < 1 << 31:
            self.una = acked
        if rel > 0:
            self.gaps += 1
            return False                     # a gap: silence
        new = data[-rel:] if rel else data
        self.got += new
        self.nxt += len(new)
        if fl & FIN and -rel <= len(data):
            self.peer_fin = True
            self.nxt += 1
        return bool(data) or bool(fl & FIN)

    def echo(self, data, timeout):
        """Send `data`, take the same back. Everything is sent again from the
        first unacknowledged byte after a second without progress."""
        sent, lost, n = 0, set(), 0
        end = time.monotonic() + timeout
        mark = time.monotonic()
        while len(self.got) < len(data) and time.monotonic() < end:
            while sent < len(data) and sent - len(self.got) + SEG <= WINDOW:
                n += 1
                if not (self.lossy and n % 4 == 0):
                    self.out(1 + sent, ACK | PSH, data[sent:sent + SEG])
                sent += SEG
            before = (self.una, len(self.got))
            p = self.w.wait(self.mine, 0.25)
            if p and p[5] & RST:
                break
            if p and self.take(p):
                self.out(1 + sent, ACK)
            if (self.una, len(self.got)) != before:
                mark = time.monotonic()
            elif time.monotonic() - mark > 1 and self.una < sent:
                for o in range(self.una, sent, SEG):
                    self.out(1 + o, ACK | PSH, data[o:o + SEG])
                mark = time.monotonic()
        return self.got == data

    def close(self, sent):
        for _ in range(5):
            self.out(1 + sent, ACK | FIN)
            p = self.w.wait(self.mine, 2)
            while p:
                self.take(p)
                if self.peer_fin:
                    self.out(2 + sent, ACK)
                    return 1
                p = self.w.wait(self.mine, 2)
        return 0


def echo_arm(w, sport, lossy, timeout):
    data = bytes((i * 31 + (i >> 8)) & 0xff for i in range(8192))
    c = Tcp(w, sport, 8007, lossy)
    if not c.open():
        return 0, 0, 0
    ok = c.echo(data, timeout)
    fin = c.close(len(data)) if ok else 0
    return (8192 if ok else len(c.got)), fin, int(c.resent > 0)


def wrong_frames(w, bad):
    """An echo request with a bad IP checksum, a connection request with a bad
    TCP checksum, an echo request whose header claims 40 bytes more than came.
    With bad=False the same three, correct. How many were answered."""
    base = 0x600 if bad else 0x700
    sport = 41000 if bad else 41001
    data = b"wrong or right" * 4
    w.send_ip(ipv4(IP, LEASE, 1, icmp_echo(base, 1, data), badsum=bad))
    w.send_ip(ipv4(IP, LEASE, 6, tcp_seg(IP, LEASE, sport, 8007, 77, 0, SYN, badsum=bad)))
    w.send_ip(ipv4(IP, LEASE, 1, icmp_echo(base, 2, data), extra=40 if bad else 0))
    n = 0
    end = time.monotonic() + 3
    while n < 3 and time.monotonic() < end:
        p = w.wait(lambda p: (p[0] == "pong" and p[1] == base)
                   or (p[0] == "tcp" and p[1] == sport), end - time.monotonic())
        if p:
            n += 1
        if p and p[0] == "tcp":
            w.send_ip(ipv4(IP, LEASE, 6, tcp_seg(IP, LEASE, sport, 8007, 78, 0, RST)))
    return n


def arms4(w):
    # The guest's own network tests run right after the lease; the ARP question
    # is repeated until it can answer.
    arp = None
    for _ in range(30):
        w.send(BCAST, 0x0806, struct.pack("!HHBBH", 1, 0x0800, 6, 4, 1)
               + MAC + IP + b"\0" * 6 + LEASE)
        arp = w.wait(lambda p: p[0] == "arp" and p[2] == LEASE, 1)
        if arp:
            break
    small = w.ping(0x100, 1, 56)
    # An answer to a ping comes from the address we leased, or not at all.
    w.say("WIRE_W1 lease=%s" % (".".join(map(str, LEASE)) if w.leased and small else "none"))
    w.say("WIRE_W2 arp=%d mac=%d" % (bool(arp), bool(arp) and arp[1] == w.gmac))
    w.say("WIRE_W3 small=%d full=%d" % (small, w.ping(0x100, 2, 1472)))
    n, fin, _ = echo_arm(w, 40001, False, 20)
    w.say("WIRE_W4 echo=%d fin=%d" % (n, fin))
    n, _, resent = echo_arm(w, 40002, True, 60)
    w.say("WIRE_W5 echo=%d resent=%d" % (n, resent))
    bad = wrong_frames(w, True)
    w.say("WIRE_W6 answered=%d good=%d" % (bad, wrong_frames(w, False)))
    for i in range(64):
        w.send_ip(ipv4(IP, LEASE, 1, icmp_echo(0x200, i, b"burst" * 40)))
    alive = w.ping(0x300, 1, 56)
    burst = sum(1 for p in w.rx if p[0] == "pong" and p[1] == 0x200)
    w.say("WIRE_W7 alive=%d burst=%d" % (alive, burst))
    times = []
    for i in range(20):                      # one at a time, on a quiet wire
        t = time.monotonic()
        ok = w.ping(0x400, i, 56, 1)
        times.append(time.monotonic() - t if ok else 9)
        time.sleep(0.037)                    # not in step with the guest's clock
    quick = sum(1 for t in times if t < 0.030)
    w.say("WIRE_W8 prompt=%d" % (quick >= 15))
    w.say("wire peer: %d of 20 pings within 30 ms, slowest %d ms" % (quick, max(times) * 1000))


def arms6(w):
    me = address_in(w, NET6, 60)
    if not me:                               # it did not ask, or it has no address
        me = next((a for a in w.used if a[:8] == NET6), None)
        w.say("WIRE_V1 prefix=%d dad=0" % bool(me))
        me = me or NET6 + eui64(w.gmac or MAC)
    else:
        # It answers from the address only when the wait after the question is over.
        w.say("WIRE_V1 prefix=%d dad=1" % ping6(w, me, 0x100, 1, 8, 10))
    made = [a for a in w.asked + w.used + [me] if w.gmac and a[8:] == eui64(w.gmac)]
    w.say("WIRE_V2 eui64=%d" % bool(made))
    w.say("WIRE_V3 small=%d full=%d" % (ping6(w, me, 0x100, 2, 56), ping6(w, me, 0x100, 3, 1452)))
    w.say("WIRE_V5 rst=%d" % closed6(w, me, 42000))
    w.send_ip6(router_adv(FAR6, 64))
    far = address_in(w, FAR6, 5)
    w.send_ip6(router_adv(FAR6, 255))
    near = address_in(w, FAR6, 10)
    w.say("WIRE_V6 far=%d near=%d" % (bool(far), bool(near)))
    # user/net6test.c calls port 7999 when it is done.
    end = time.monotonic() + 90
    while (6, 7999) not in w.served and time.monotonic() < end:
        w.poll(0.5)
    w.say("WIRE_P1 six=%d" % ((6, 7777) in w.served))
    w.say("WIRE_P3 four=%d mapped=%d" % ((4, 7777) in w.served, w.mapped))
    w.say("WIRE_P6 other=%s done=%d" % (",".join(map(str, sorted(set(w.other)))) or "none",
                                       (6, 7999) in w.served))


def knock(w, sport, dport, src=IP, flags=SYN, cut=0):
    """One segment of a connection that does not exist, up to three times. The
    flags of the answer, or 0. With `cut` it comes in two pieces, the first with
    that many bytes."""
    seg = tcp_seg(src, LEASE, sport, dport, 77, 5 if flags & ACK else 0, flags)
    for n in range(3):
        if cut:
            w.send_ip(ipv4(src, LEASE, 6, seg[:cut], 0x900 + n, frag=0x2000))
            w.send_ip(ipv4(src, LEASE, 6, seg[cut:], 0x900 + n, frag=cut // 8))
        else:
            w.send_ip(ipv4(src, LEASE, 6, seg))
        p = w.wait(lambda p: p[0] == "tcp" and p[1] == sport, 1)
        if p:
            if p[5] & SYN:
                w.send_ip(ipv4(src, LEASE, 6, tcp_seg(src, LEASE, sport, dport, 78, 0, RST)))
            return p[5]
    return 0


def quiet(w, packet):
    """1 when `packet`, sent three times, brings an ICMP error back."""
    was = w.errs
    for _ in range(3):
        w.send_ip(packet)
        w.poll(0.3)
    w.poll(0.5)
    return int(w.errs > was)


def pieces(w, ident, first):
    """An echo request in two pieces. 1 when the whole comes back."""
    data = bytes(i & 0xff for i in range(120))
    m = icmp_echo(ident, 1, data)
    w.send_ip(ipv4(IP, LEASE, 1, m[:first], ident, frag=0x2000))
    w.send_ip(ipv4(IP, LEASE, 1, m[first:], ident, frag=first // 8))
    p = w.wait(lambda p: p[0] == "pong" and p[1] == ident, 2)
    return int(bool(p) and p[3] == data)


def ping6_behind(w, me, ident, kind):
    """An IPv6 echo request behind one more header: 44, a fragment header that says
    "whole", or 60, options for the destination."""
    m = icmp6(OWN6, me, 128, struct.pack("!HH", ident, 1) + b"behind", 64)[40:]
    h = bytes([58, 0, 0, 0]) + (struct.pack("!I", ident) if kind == 44 else b"\x01\x02\0\0")
    for _ in range(3):
        w.send_ip6(ipv6(OWN6, me, kind, h + m, 64))
        if w.wait(lambda p: p[0] == "pong6" and p[1] == ident, 1):
            return 1
    return 0


def echo_many(w, jobs, timeout, window, first=None):
    """Several echoes at once, [(Tcp, data)]. Which ones came back whole, in the
    order in which they were ready. `first` runs when the first data is sent."""
    sent, mark, ready = [0] * len(jobs), [time.monotonic()] * len(jobs), []
    end = time.monotonic() + timeout
    while len(ready) < len(jobs) and time.monotonic() < end:
        for i, (c, data) in enumerate(jobs):
            while sent[i] < len(data) and sent[i] - len(c.got) + SEG <= window:
                c.out(1 + sent[i], ACK | PSH, data[sent[i]:sent[i] + SEG])
                sent[i] += SEG
        if first:
            first()
            first = None
        p = w.wait(lambda p: any(c.mine(p) for c, _ in jobs), 0.1)
        for i, (c, data) in enumerate(jobs):
            if p and c.mine(p):
                if c.take(p):
                    c.out(1 + sent[i], ACK)
                mark[i] = time.monotonic()
                if c.got == data and i not in ready:
                    ready.append(i)
            elif time.monotonic() - mark[i] > 1 and c.una < sent[i]:
                for o in range(c.una, sent[i], SEG):
                    c.out(1 + o, ACK | PSH, data[o:o + SEG])
                mark[i] = time.monotonic()
    for i, (c, _) in enumerate(jobs):
        c.out(1 + sent[i], RST | ACK)
    return ready


def opened(w, sport, me=IP):
    c = Tcp(w, sport, 8007, me=me)
    c.open()
    return c


RATE = 16000                                 # user/fwtest.c, R2
STREAM = bytes((i * 7 + (i >> 8)) & 0xff for i in range(40960))


def stream(w, sport):
    """40 KB through the echo server: the frames that came, with their times from
    the start; what came back; frames that overtook others."""
    c = opened(w, sport)
    w.meter = []
    t = time.monotonic()
    echo_many(w, [(c, STREAM)], 40, WINDOW)
    m, w.meter = [(at - t, n) for at, n in w.meter], None
    return m, len(c.got) if c.got == STREAM else 0, c.gaps


def shape_arm(w, what, keep):
    """The arms of DDR-1240 section 4."""
    if what == b"a":
        m, n, _ = stream(w, 43100)
        size = sum(n for _, n in m)
        least = (size - RATE / 10 - 2 * 1514) / (1.25 * RATE)
        w.say("wire peer: without a rate %d bytes in %d ms" % (size, m[-1][0] * 1000 if m else 0))
        w.say("WIRE_R1 echo=%d free=%d" % (n, bool(m) and m[-1][0] < least / 2))
    elif what == b"b":
        m, n, gaps = stream(w, 43101)
        size, over = 0, 0
        for at, k in m:
            size += k
            over |= size > 1.25 * RATE * at + RATE / 10 + 2 * 1514
        took = m[-1][0] if m else 0
        w.say("wire peer: with a rate %d bytes in %d ms" % (size, took * 1000))
        w.say("WIRE_R2 echo=%d over=%d slow=%d" % (n, over, took > 3 * size / RATE))
        w.say("WIRE_R3 gaps=%d" % gaps)
    elif what == b"c":
        jobs = [(opened(w, 43102), STREAM[:6144]), (opened(w, 43103, NINE), STREAM[:12288])]
        pong = []
        ready = echo_many(w, jobs, 20, 6144, lambda: pong.append(w.ping(0x810, 1, 56, 1)))
        w.say("WIRE_R4 other=%d both=%d ping=%d" % (ready[:1] == [1], len(ready) == 2, pong[0]))
    elif what == b"d":
        jobs = [(opened(w, 43110 + i), STREAM[:8192]) for i in range(6)]
        w.say("WIRE_R5 all=%d" % len(echo_many(w, jobs, 60, 8192)))
    elif what == b"g":
        c = opened(w, 43120)
        w.meter = keep
        for o in range(0, 8192, SEG):
            c.out(1 + o, ACK | PSH, STREAM[o:o + SEG])
    elif what == b"h":
        t = time.monotonic() + 3
        while time.monotonic() < t:
            w.poll(0.5)
        w.meter = None
        w.say("wire peer: %d bytes came before the rules changed" % sum(n for _, n in keep))
        w.say("WIRE_R6 some=%d late=%d" % (bool(keep), sum(n - 54 for _, n in keep) >= 8192))
    else:
        return False
    return True


def arms_fw(w):
    """user/fwtest.c changes the rules and sends one letter for each phase."""
    w.ports, w.held = (7777, 7778, 7781, 7999), []
    me = address_in(w, NET6, 60)
    keep = []
    old = Tcp(w, 43000, 8007)
    end = time.monotonic() + 200
    while time.monotonic() < end:
        if not w.held:
            w.poll(0.25)
            continue
        what, answer = w.held.pop(0)
        w.rx.clear()
        if what == b"1":
            both = SYN | ACK
            w.say("WIRE_F1 open=%d rst=%d stray=%d udp=%d proto=%d ping=%d" % (
                knock(w, 43001, 8007) & both == both, knock(w, 43002, 4444) & RST != 0,
                bool(knock(w, 43003, 8007, flags=ACK) | knock(w, 43004, 4444, flags=ACK)),
                quiet(w, udp(5000, 4444, b"anybody", LEASE)),
                quiet(w, ipv4(IP, LEASE, 99, b"anybody")), w.ping(0x800, 1, 56, 2)))
            w.say("WIRE_F1 old=%d" % (old.open() and old.echo(b"before", 5)))
        elif what == b"3":
            old.got = b""
            old.iss += 6                     # what was sent and echoed is behind us
            old.una = 0
            w.say("WIRE_F3 cut=%d open=%d ping=%d" % (not old.echo(b"after!", 4) and not old.got,
                  knock(w, 43005, 8007) != 0, w.ping(0x801, 1, 56, 2)))
        elif what == b"2":
            w.say("WIRE_F2 nine=%d other=%d ping=%d six=%d" % (
                knock(w, 43006, 8007, NINE) != 0, knock(w, 43007, 8007) != 0,
                w.ping(0x802, 1, 56, 2), bool(me) and ping6(w, me, 0x802, 1, 56, 2)))
        elif what == b"6":
            w.say("WIRE_F6 whole=%d six=%d tiny=%d ext=%d" % (
                pieces(w, 0x803, 64), bool(me) and ping6_behind(w, me, 0x804, 44),
                bool(knock(w, 43008, 8007, cut=8) | knock(w, 43009, 8007, cut=16)),
                bool(me) and ping6_behind(w, me, 0x805, 60)))
        elif what == b"s":
            for i in range(5):
                w.send_ip(ipv4(LEASE, LEASE, 1, icmp_echo(0x806, i, b"myself")))
        elif what == b"u":
            w.lie = True
        elif what == b"4":
            w.say("WIRE_F4 six=%s four=%s" % tuple(
                ",".join(str(p) for p in sorted({p for k, p in w.syns if k == kind and p != 7999})) or "none"
                for kind in (6, 4)))
            w.segs = 0
        elif what == b"5":
            w.poll(3)
            t = time.monotonic() + 4
            while time.monotonic() < t:
                w.poll(0.5)
            w.say("WIRE_F5 cutout=%d other=%s" % (w.segs == 0,
                  ",".join(map(str, sorted(set(w.other)))) or "none"))
        elif what != b"e" and not shape_arm(w, what, keep):
            w.say("wire peer: unknown phase %r" % what)
        answer()
        if what == b"e":
            w.poll(1)
            return
    w.say("wire peer: the test program did not finish")


def main():
    w = Wire(sys.argv[1], sys.argv[2])
    six = sys.argv[3:] == ["6"]
    fw = sys.argv[3:] == ["fw"]
    w.route = six or fw
    w.say("wire peer up")
    end = time.monotonic() + 60
    while not w.leased and time.monotonic() < end:
        w.poll(0.5)
    if six:
        arms6(w)
    elif fw:
        arms_fw(w)
    else:
        arms4(w)
    w.say("WIRE_SUM bad=%d" % w.badsum)
    open(os.path.join(w.dir, "done"), "w").close()
    while True:                              # keep answering until we are stopped
        w.poll(1)
        w.rx.clear()


if __name__ == "__main__":
    main()
