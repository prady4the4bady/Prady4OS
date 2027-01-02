#!/usr/bin/env python3
"""The base image of the target `net` (DDR-1264 5.2): what a router, a name server and a web server send.
Lengths, checksums, TCP numbers and the numbers of questions are 0 here: t_net.c adds the right ones."""
import struct
import sys

ROOM = 1536
ME, GW = bytes.fromhex("525400123456"), bytes.fromhex("52550a000202")
IP, RT, DNS = bytes([10, 0, 2, 15]), bytes([10, 0, 2, 2]), bytes([10, 0, 2, 3])
IID = bytes(range(0x50, 0x58))
LL, GLOBAL = bytes.fromhex("fe80000000000000") + IID, bytes.fromhex("fec0000000000000") + IID
RLL, R6 = bytes.fromhex("fe80" + "00" * 13 + "02"), bytes.fromhex("fec0" + "00" * 13 + "02")
ALL = bytes.fromhex("ff02" + "00" * 13 + "01")
be = lambda f, *a: struct.pack(">" + f, *a)

def v4(proto, body, src=RT, dst=IP, mac=ME):
    return mac + GW + be("H", 0x800) + be("BBHHHBBH", 0x45, 0, 0, 7, 0, 64, proto, 0) + src + dst + body
def v6(nxt, body, src=RLL, dst=LL, mac=ME, hops=255):
    return mac + GW + be("H", 0x86dd) + be("IHBB", 6 << 28, 0, nxt, hops) + src + dst + body
def udp(sport, dport, body): return be("HHHH", sport, dport, 0, 0) + body
def tcp(sport, dport, flags, body=b"", opt=b"", seq=0):
    return be("HHIIBBHHH", sport, dport, seq, 0, (5 + len(opt) // 4) << 4, flags, 8192, 0, 0) + opt + body
def dhcp(kind):
    opt = bytes([53, 1, kind, 54, 4]) + RT + bytes([1, 4, 255, 255, 255, 0, 3, 4]) + RT + bytes([6, 4]) + DNS
    opt += bytes([51, 4]) + be("I", 86400) + bytes([58, 4]) + be("I", 43200) + bytes([59, 4]) + be("I", 75600) + b"\xff"
    b = bytes([2, 1, 6, 0]) + bytes(4) + bytes(4) + bytes(4) + IP + RT + bytes(4) + ME + bytes(10) + bytes(192)
    return v4(17, udp(67, 68, b + bytes([99, 130, 83, 99]) + opt + bytes(20)), mac=b"\xff" * 6)
def name(s): return b"".join(bytes([len(p)]) + p.encode() for p in s.split(".")) + b"\0"
def dns(q, kind, answers):
    return v4(17, udp(53, 0, be("HHHHHH", 0, 0x8180, 1, len(answers), 0, 0) + name(q) + be("HH", kind, 1) + b"".join(answers)), src=DNS)
def rr(kind, data, ttl=300): return be("HHHIH", 0xc00c, kind, 1, ttl, len(data)) + data

syn = bytes([2, 4, 5, 0xb4, 4, 2, 1, 3, 3, 0, 1, 1])
ra = bytes([134, 0, 0, 0, 64, 0]) + be("HII", 1800, 0, 0) + bytes([1, 1]) + GW + bytes([5, 1, 0, 0]) + be("I", 1500)
ra += bytes([3, 4, 64, 0xc0]) + be("III", 86400, 14400, 0) + R6[:8] + bytes(8)
ra += bytes([24, 2, 56, 0]) + be("I", 600) + R6[:8]                                  # a route
rule = lambda d, a, p, lo, hi, rate: bytes([d, a, p, 0]) + bytes(16) + struct.pack("<HHIIQ", lo, hi, rate, 0, 0)
arp = lambda op, mac: mac + GW + be("HHHBBH", 0x806, 1, 0x800, 6, 4, op) + GW + RT + (ME if op == 2 else bytes(6)) + IP

packets = [
    dhcp(2), dhcp(5), arp(2, ME),                                                    # 0..2: the start of every input
    v6(58, ra, dst=ALL, mac=bytes.fromhex("333300000001")),                          # 3
    dns("a.example", 1, [rr(1, bytes([10, 0, 2, 9]))]),                              # 4
    dns("a.example", 28, [rr(5, name("b.example")), rr(28, R6)]),                    # 5
    v4(6, tcp(80, 0, 0x12, opt=syn)),                                                # 6
    v4(6, tcp(80, 0, 0x18, b"HTTP/1.1 200 OK\r\n\r\nhello")),                        # 7
    v4(6, tcp(80, 0, 0x11)),                                                         # 8
    v4(6, tcp(40000, 8007, 2, opt=syn, seq=1000)),                                   # 9
    v4(6, tcp(40000, 8007, 0x18, b"ping")),                                          # 10
    v4(1, bytes([8, 0, 0, 0, 0, 1, 0, 1]) + b"abcdefgh" * 4),                        # 11
    v6(0, bytes([58, 0, 5, 2, 0, 0, 1, 0]) + bytes([128, 0, 0, 0, 0, 1, 0, 1]) + b"abcdefgh"),   # 12
    v6(58, bytes([135, 0, 0, 0]) + bytes(4) + LL + bytes([1, 1]) + GW),              # 13: who has the address
    v4(1, bytes([3, 4, 0, 0, 0, 0, 2, 0]) + bytes(28)),                              # 14: too big
    v6(0, bytes([58, 0, 5, 2, 0, 0, 1, 0]) + bytes([130, 0, 0, 0]) + be("HH", 1000, 0) + bytes(16), dst=ALL),   # 15
    v6(58, bytes([137, 0, 0, 0]) + bytes(4) + RLL + R6 + bytes([2, 1]) + GW),        # 16: another way
    v6(6, tcp(80, 0, 0x12, opt=syn), src=R6, dst=GLOBAL),                            # 17
    v6(6, tcp(80, 0, 0x18, b"x" * 64), src=R6, dst=GLOBAL),                          # 18
    v6(58, bytes([2, 0, 0, 0]) + be("I", 1280) + bytes(64)),                         # 19: too big
    arp(1, b"\xff" * 6),                                                             # 20
    v4(6, tcp(80, 0, 0x10, b"y" * 1446)),                                            # 21
    v6(58, bytes([136, 0, 0, 0, 0x60, 0, 0, 0]) + R6 + bytes([2, 1]) + GW),          # 22: the router's answer
    v4(6, tcp(80, 0, 4)),                                                            # 23
]
out = b"".join((struct.pack("<HH", len(p), 0) + p).ljust(ROOM, b"\0") for p in packets)
rules = rule(1, 1, 1, 0, 65535, 0) + rule(1, 1, 6, 8007, 8007, 0) + rule(2, 1, 6, 0, 65535, 8000) + rule(2, 2, 17, 1, 9, 0)
out += (struct.pack("<HH", 0, 0) + rules).ljust(ROOM, b"\0")                         # the last: the firewall
open(sys.argv[1], "wb").write(out)
