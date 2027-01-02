# DDR-1239 — Network stack: IPv6, a real peer on the wire, TLS (C4.2)

Status: design (before code). P1, P2 and P3 may be built; P4 (TLS) waits for the operator (§6).
QEMU (TCG) only, not verified on real hardware.

## 0. Scope

C4.2's checklist line is "IPv6, TLS, TAP, completion of deferred net work", with "ipv6, tls, tap gates (names TBD)" as its exit gate. DDR-1104 looked at the three missing gates and built none of them.

| Phase | What | Gate | May be built now |
|---|---|---|---|
| P1 | a real Ethernet peer for the tests (the "TAP" item) | `smoke-wire` | yes |
| P2 | IPv6 in the kernel: addresses, neighbours, ping, loopback TCP | `smoke-ipv6` | yes |
| P3 | IPv6 for programs: connect, allowlist, name lookup, audit | more arms in `smoke-ipv6` | yes |
| P4 | TLS 1.3 client | `smoke-tls` | no: §6, then stop |

P1 comes first because P2 cannot be tested without it (§2.1).

## 1. What exists (on `07b331e4`)

[Certain] from the code:

- lwIP 2.2.1, `NO_SYS`, IPv4 only: `LWIP_IPV6 0` with the note "deferred (ADR-025 §D5)". Its IPv6 sources are in the tree and are not compiled.
- One lock (`g_net_lock`). Interrupt handlers never wait for it: they queue the frame, and whoever releases the lock handles the queue (DDR-988). A full queue drops the frame and counts it.
- Every gate uses QEMU's user-mode network. It answers on behalf of a network that is not there. Nothing in the tree sends the guest a frame it did not cause, except the forwarded connection in `smoke-net`.
- Programs reach the network through `SYS_SOCK_CONNECT(host, port)`, `SYS_NET_ALLOW(host, port)` and `SYS_DNS_RESOLVE(name, out, resolver)`. The host is 32 bits wide in each, in the allowlist (`struct netlist`), in the slot (`host_be`) and in the audit record (`AETHER_DEST_ID`).
- A connect passes four decisions in order: privacy mode, the caller's network namespace and access profile, `CAP_NET`, the allowlist. Every decision is recorded.
- For TLS the tree has SHA-256, HKDF, X25519, ChaCha20-Poly1305 and Ed25519. It has no AES, no RSA and no P-256.

**Size.** lwIP compiled alone with today's flags, `.text` of all objects: 54,352 B with IPv6 off, 86,756 B with it on, so 32,404 B more. The `LOCKDEP=1` kernel has 81,160 B left on this base.

## 2. P1: a real peer on the wire

### 2.1 Why QEMU's user-mode network is not enough

- It takes its IPv6 answers from the host. The build container has no IPv6 at all (`/proc/sys/net/ipv6` does not exist), so a gate built on it would test the host.
- It never sends a wrong or unasked frame, so it cannot show what the kernel refuses.

### 2.2 What is built instead of a TAP device

DDR-1104 §3 recorded that a TAP device needs root on the host. QEMU has another way to hand raw Ethernet frames to a program: `-netdev dgram` over two unix sockets, since QEMU 7.2 (the runner has 8.2.2). It needs no root, no new package and no workflow change.

`tools/ci/wirepeer.py` is the other end. It is a small host with its own MAC address that speaks ARP, DHCP (server), ICMP and TCP (one connection at a time, enough to echo). It checks every checksum it receives, writes down what it saw, and ends when the gate ends.

`boot_test.sh` gets `QEMU_NET_WIRE=<directory>`: set, the first network card uses the two sockets in it instead of `user`. Unset, nothing changes for any other gate.

**What this is not.** The peer is our own code, not another operating system's network stack. A bug that both sides share would not show. Talking to Linux over a real TAP device stays open and is recorded as a limit.

### 2.3 Gate `smoke-wire`, one boot

| Arm | Shows | Required line in the peer's log |
|---|---|---|
| W1 | the lease comes from the peer: an address no other gate uses | `WIRE_W1 lease=10.88.0.15` |
| W2 | the guest answers an ARP request it did not cause | `WIRE_W2 arp=1 mac=1` |
| W3 | ping with 56 and with 1,472 bytes comes back unchanged | `WIRE_W3 small=1 full=1` |
| W4 | TCP opened by the peer to port 8007: 8,192 bytes come back unchanged, and it closes cleanly | `WIRE_W4 echo=8192 fin=1` |
| W5 | the same with every fourth data segment lost once in each direction | `WIRE_W5 echo=8192 resent=1` |
| W6 | wrong frames get no answer: a bad IP checksum, a bad TCP checksum, a length longer than the frame | `WIRE_W6 answered=0` |
| W7 | after a burst of 64 frames sent at once, a ping is answered | `WIRE_W7 alive=1` |

W5 is the point of the "deferred net work" item: the sender in the kernel only sends again if lwIP's timers run (DDR-988). No gate loses a segment today, so nothing shows that they do.

W6 can pass for a wrong reason, a guest that answers nothing at all. The peer therefore sends the same three frames with correct values right after them, and prints `answered=0 good=3`.

| Mutant | Change | Red on |
|---|---|---|
| WM1 | the timer flag is never served (`net_drain_locked` skips `sys_check_timeouts`) | W5 |
| WM2 | incoming IP and TCP checksums are not checked | W6 |
| WM3 | the timer tick does not empty the queue of received frames | W1: the lease is taken during the boot, the ping after it gets no answer |
| WM4 | the frame sent is cut to 1,024 bytes | W3 (`full=0`) |

## 3. P2: IPv6 in the kernel

1. **`LWIP_IPV6 1`**, and the nine IPv6 sources are compiled. The port layer's IPv4 code uses `ip4_addr_t` or `ip_addr_t` where lwIP then needs the exact type.
2. **Addresses.** The link-local address and the one made from a router's prefix share their last 64 bits. lwIP builds those from the MAC address, which would show the same number to every server from every network. The kernel sets 64 random bits at each boot instead, with the "universal" bit cleared, and lwIP checks that nobody else has the address before using it.
3. **Who may configure the machine.** lwIP already refuses router and neighbour messages whose hop limit is not 255, which nobody outside the local network can fake. On the local network they are not authenticated, as with DHCP and ARP. That is a limit, not a new one.
4. **Off:** forwarding and DHCPv6. Name servers from router messages are not used; the DHCP one stays.
   - **Redirects.** lwIP takes a redirect from any link-local sender for a destination that is in use. RFC 4861 §8.1 says only the current router may send one, and lwIP's source marks that check as not done. So a machine on the local network can move a connection's traffic to itself, as it can with a false neighbour message. lwIP has no switch for it and its source stays unpatched, so this is a limit (§7).
5. **Listening.** The echo server used by the tests listens on `::1` in addition to today's IPv4. It does not listen on the network over IPv6, so no new port is reachable from outside.
6. **Traffic nobody asked for.** The kernel now sends router solicitations and address checks at boot. Privacy mode does not stop them, as it does not stop DHCP and ARP: it governs programs (DDR-802).

### 3.1 Gate `smoke-ipv6`, one boot with the peer

The peer also speaks neighbour discovery, router advertisement, ICMPv6 and TCP over IPv6.

| Arm | Shows | Required line |
|---|---|---|
| V1 | the address comes from the advertised prefix, and the address check went out first | peer: `WIRE_V1 prefix=1 dad=1` |
| V2 | the last 64 bits are not made from the MAC address | peer: `WIRE_V2 eui64=0` |
| V3 | ping over IPv6, 56 and 1,452 bytes | peer: `WIRE_V3 small=1 full=1` |
| V4 | TCP to `::1` port 8007 inside the kernel | kernel: `PRADYOS_NET_TCP6_LO_OK` |
| V5 | port 8007 is closed from outside over IPv6 | peer: `WIRE_V5 rst=1` |
| V6 | a router message with hop limit 64 changes nothing; the same one with 255 does | peer: `WIRE_V6 far=0 near=1` |

| Mutant | Change | Red on |
|---|---|---|
| VM1 | no address from the prefix | V1 |
| VM2 | the interface part comes from the MAC address | V2 |
| VM3 | the echo server listens on every IPv6 address | V5 |
| VM4 | the hop limit is not checked | V6 (`far=1`) |

## 4. P3: IPv6 for programs

### 4.1 One address type

`struct netaddr { uint8_t b[16]; }`, in network order. An IPv4 address is kept as `::ffff:a.b.c.d`. The allowlists, the namespace lists and the slots hold this type, so there is one comparison and not two.

**The rule that matters:** `::ffff:a.b.c.d` given to an IPv6 call *is* the IPv4 address. It is connected over IPv4 and checked against the IPv4 rule. Otherwise it would be a second name for a host that the list refuses.

Refused with `-EINVAL` before any decision:

| Address | Why |
|---|---|
| `::` | on some systems it means "this machine"; here it means nothing |
| `ff00::/8` | multicast has no connection |
| `fe80::/10` | needs an interface name, which the call has no room for |
| `::a.b.c.d` (other than `::1`) | withdrawn form of an IPv4 address: another second name |

`64:ff9b::/96` and `2002::/16` also carry an IPv4 address, but they go to a gateway and not to that host. They are ordinary IPv6 destinations and need their own rule.

### 4.2 Calls (numbers taken at code time)

| Call | Arguments | Same rules as |
|---|---|---|
| `SYS_SOCK_CONNECT6` | `(const uint8_t addr[16], port)` | `SYS_SOCK_CONNECT`: the same function after the address is read |
| `SYS_NET_ALLOW6` | `(const uint8_t addr[16], port)` | `SYS_NET_ALLOW`: sovereign, or uid 0 in its own namespace |
| `SYS_DNS_RESOLVE6` | `(name, uint8_t out[16], resolver)` | `SYS_DNS_RESOLVE`; asks for the IPv6 address |

The address is copied in once, before the first decision, so a program cannot change it between the check and the connect. The daemon's `net=` line accepts `[address]:port`.

### 4.3 The audit record

A record has one 64-bit field for the destination, and an IPv6 address with a port needs 144 bits. The record also has 32 unused bits, but the hash chain does not cover them, so an address there could be changed without notice. The layout is copied in three test programs and on disk (DDR-1221), so it does not change.

One IPv6 decision writes three records, under one hold of the audit lock so nothing gets in between:

| Record | `action_id` |
|---|---|
| `ACTION_NET_ADDR6_HI` (new, appended) | the first 8 bytes |
| `ACTION_NET_ADDR6_LO` (new, appended) | the last 8 bytes |
| the decision, as today (`NET_CONNECT`, `NET_EGRESS`, `NET_DNS`) | `AETHER_DEST_ID(0, port)` |

An address of 0 with a port therefore means "see the two records before". No IPv4 decision writes host 0 with a port other than for `0.0.0.0`, which P3 refuses with `-EINVAL` as well.

An IPv4 destination writes one record exactly as before.

### 4.4 More arms in `smoke-ipv6`

| Arm | Shows | Required |
|---|---|---|
| P1 | an agent whose list has the peer's address and port connects and reads its echo | `ok=1` |
| P2 | another port, and another address with the same last 32 bits, are refused | `port=-1 addr=-1` |
| P3 | `::ffff:` + an IPv4 address that is not on the list is refused, and one that is on it connects over IPv4 | `off=-1 on=1`, peer: no IPv6 frame for it |
| P4 | the four refused forms | `-22` for each |
| P5 | the audit has the three records in order with the address of the attempt | `hi=1 lo=1 port=1` |
| P6 | privacy mode refuses connect, write and lookup | `-1` for each, peer saw nothing |
| P7 | in a network namespace with an empty list a sovereign caller is refused | `r=-1` |
| P8 | the lookup returns the peer's IPv6 answer | the address |

| Mutant | Change | Red on |
|---|---|---|
| PM1 | the list compares only the last 32 bits | P2 |
| PM2 | `::ffff:` is not turned into IPv4 | P3 |
| PM3 | the refused forms are not refused | P4 |
| PM4 | only the decision record is written | P5 |
| PM5 | the IPv6 connect skips the privacy check | P6 |
| PM6 | it skips the namespace check | P7 |
| PM7 | it skips `CAP_NET` | an extra arm: a program without it gets `-1` |

Each check is one function for both address kinds, so PM5 to PM7 change what the new call passes to it.

## 5. Completion of deferred net work

`docs/build_status.md` and ADR-025 list what was put off:

| Item | State |
|---|---|
| DHCP, DNS, ring-3 sockets | done (DDR-1141, ADR-027) |
| timer work never lost | done (DDR-988), shown by W5 for the first time |
| a real peer | P1 |
| IPv6 | P2, P3 |
| TLS | P4 |
| UDP sockets and `poll` for programs | not in C4.2's line. Not built, listed as open |
| taking an allowlist rule back | not in the line. A rule still lasts until the next boot |

## 6. P4: TLS — waits for the operator

A TLS client has three parts: the handshake and record protection, which the crypto in the tree is enough for; reading certificates; and deciding whom to trust. The third one is a trust root, and 6993979920 and 7600369636 say to stop there.

### 6.1 The uncomfortable part

With today's crypto the client could talk only to servers whose certificates are signed with Ed25519. Public web servers use RSA or P-256, and their authorities too. Without at least one of them this is TLS to one's own servers and not to the internet. Both need new, careful code that does not leak keys through timing.

### 6.2 Questions

1. **Whom does the system trust?**
   - (a) nobody by default; the operator puts certificates in a file on the system disk;
   - (b) a list of public authorities in the image, which somebody must keep current;
   - (c) single servers by the fingerprint of their key.

   Recommendation: (c) and (a), both empty in the image. An empty list is an honest state; a list that nobody updates is not.
2. **P-256 and RSA checking for V1?** Recommendation: P-256 and RSA signature *checking* only, as a phase of its own. Without it, say "own servers only" in the documentation.
3. **Keys for one connection.** Each TLS connection makes a random X25519 key and forgets it at the end. Does the rule on creating keys cover those too? Recommendation: no, as they are never stored.
4. **Test certificate.** The gate needs a server with a certificate, so somebody must make a test key. Recommendation: the peer makes one at the start of each run and never stores it, as the test's own trust list needs it only then.

Until this is answered no TLS code is written, and nothing in the system claims to speak TLS.

## 7. Limits

- The peer is our own code (§2.2).
- One network card. `e1000e` stays unconnected to lwIP.
- No firewall and no traffic shaping: that is C3.4, which starts after this.
- Eight connections for all programs together, as before.
- IPv6 privacy addresses that change over time are not built: the random part changes at each boot.
- A machine on the local network can still fake router, neighbour, redirect (§3 item 4), ARP and DHCP messages. What protects a connection from that is TLS (§6).

## 8. Stop-list check

- **Keys, secrets, trust roots:** none in P1 to P3. P4 stops at §6.
- **Capability model:** a program can do with an IPv6 address what it could already do with an IPv4 one, under the same four decisions, and only for a destination somebody put on the list. C4.2's line asks for IPv6.
- **Gates:** two are added, none is loosened. `boot_test.sh` changes only when the new variable is set.
- **Workflow, branch protection, merge settings, boot loaders, KASLR:** no change. No package is added to the runner.
- **Scope and order:** the checklist's line. "TAP" is met by a real peer without a TAP device (§2.2); that reading is recorded here and on #45.

QEMU (TCG) only, not verified on real hardware.

## 9. Results of P1

First boot on `1954e78d` plus the P1 files (local): all eight lines as required, 31 s.

- **W5 works:** the kernel sent the lost data again. No earlier gate showed that.
- **The first draft of WM3 would not have gone red.** It took the queue handling out of `net_unlock`. But the timer tick empties the queue on its own path, and after the boot that path does nearly all of it. WM3 now removes that one. What `net_unlock` does is therefore *not* shown by this gate.
- **A finding.** Of the 64 pings of the burst, 14 were answered. The network interrupt only queues a frame, and the queue holds 15. On an idle system nobody takes the network lock, so the queue waits for the tick, every 100 ms. So a packet can wait up to 100 ms, and more than 15 in that time are lost. DDR-988 accepted lost frames when two CPUs compete, not on an idle machine. The repair is a change of its own (Amendment 1), with a stricter arm.

## 10. Amendment 1: the network driver's lists need a lock (before the code)

**What is wrong.** Found while reading the driver for Amendment 2; it is older than this DDR.

`virtio_net_tx` takes a buffer from the pool (`netbuf_alloc`) and a descriptor from the send queue's free list (`virtq_add`). It runs on whichever CPU sends, under `g_net_lock`. The interrupt handler `net_complete` puts sent buffers and descriptors back (`netbuf_free`, `virtq_free_chain`). It runs on the boot CPU and takes no lock. So two CPUs change the same two lists at once. Possible results:

- two packets share one buffer, so one of them goes out with the other's content;
- one descriptor is handed out twice, or lost for ever; when all are lost, nothing can be sent.

The receive side is safe: only the interrupt handler touches that queue after start-up. `e1000e` is polled and its buffers never go back to the pool.

**Rules.**

- **L1.** A spinlock in `virtio_net.c` covers every change to the send queue: taking a descriptor and publishing it, and taking finished ones back. Interrupts are off while it is held.
- **L2.** The pool has its own lock in `netbuf.c`, because two drivers use it. The two locks are never held together, so they have no order.
- **L3.** Nothing is called while one of them is held: no lwIP, no console. The device is notified after the lock is released.
- **L4.** The handler takes the lock for one finished packet at a time.

**Gate arm `smoke-wire` R1.** A kernel thread, started only when the boot asks for the probe `netring`, sends 20,000 small frames of ethertype 0x88B5 (kept for experiments) from a CPU that is not the boot CPU. Then it waits until nothing is under way and checks both lists: every descriptor is free exactly once, every buffer is in the pool exactly once. It prints `PRADYOS_NETRING desc=ok bufs=ok sent=20000 other_cpu=1`. The peer ignores the frames.

**Mutants.** WM5: L1 left out. WM6: L2 left out. Both must be red on R1. First the kernel without the repair is run: if R1 is green there, the arm proves nothing and is made stronger before anything is claimed.

**The gate boots four CPUs.** With one CPU the interrupt handler can not run beside a sender, because the sender has interrupts off. The check then prints that it had no second CPU, which is red.

**Run without the repair** (local, the driver as it is on `dev/phase1`): red on both lists.

```
PRADYOS_NETRING desc=bad bufs=bad sent=20000 other_cpu=1
[netring] idle=1 before=56 after=9999 full=15952
```

Of the 56 buffers that were in the pool at the start, at least one was there twice at the end (`9999` stands for that), and the free list of the send queue was no longer whole. `full` counts sends that were refused because no buffer or descriptor was free. So the defect is real and not only possible. How often it happens in normal use is not measured: the arm sends as fast as it can.

## 11. Amendment 2: received packets are handled at once (before the code)

**What is wrong.** Section 9: on an idle system the queue of received frames waits for the timer tick, every 100 ms.

**Rules.**

- **D1.** After it has queued a frame, the interrupt handler *tries* to take `g_net_lock`. If it gets it, it empties the queue, as the tick does. It never waits for the lock, so the freeze that DDR-988 repaired cannot come back.
- **D2.** If somebody else holds the lock, that holder must see the frame. It may already have emptied the queue but not yet released the lock (DDR-988 section 4.1 calls this the residual window). So after a release the queue is looked at again, and emptied again if the lock can be had. A full barrier stands between the release and the look, because the CPU may otherwise do them in the other order.
- **D3.** Both loops are bounded. What is left after the last round waits for the next frame or the tick, as today.

**What it costs.** lwIP now runs in the network interrupt, for up to 64 frames per interrupt. It already runs in the timer interrupt, with the same locks below it, so no new lock order appears.

**Gate arms.** W7 becomes stricter: all 64 pings of the burst are answered (before: 14). New W8: of 20 single pings, at least 15 are answered within 30 ms. With the old code each has a chance of about 3 in 10.

**Mutants.** WM7: D1 left out, red on W7 and W8. **Not gated:** D2. Its window is a few instructions wide and what it costs is one wait of up to 100 ms.

**Result** (local): all 64 pings of the burst are answered (before: 14), and all 20 single pings within 30 ms, the slowest after 3 ms. The timer tick releases the same lock by itself, so rule D2 applies there too. That was missing in the first version of the code and found by reading it again.

No key, trust root, workflow or merge setting. No gate is loosened; W7 asks for more.

## 12. Results of P2

First boot (local): every arm of `smoke-ipv6` as required, 28 s. `kernel.bin` grows by 32,776 B.

- **The gate boots with a random source** (`QEMU_RNG`). Without one the kernel has no IPv6 address on the network, only `::1`, and prints a line that says so. An address made from the MAC address would be the easy way out, and is what rule 3 of section 3 excludes.
- **Seen again in the code while writing:** with `IP_ANY_TYPE` the echo server would have taken IPv6 connections from the network as soon as IPv6 was on. V5 is the arm for that.
- **V6** sends the same router message twice for a second network. With hop limit 64 it must change nothing, with 255 the kernel must ask for an address there. So a gate that sends something the kernel cannot read would be red too (`near=0`).

## 12a. Amendment 3: the KASLR relocation table is nearly full (before the code)

**What is wrong.** KASLR's table has a fixed place of 8,192 bytes (DDR-1179). Each absolute
address in the kernel needs an entry of one to three bytes. Since DDR-1272 lwIP's own checks
are switched on, and each check brings addresses of texts. With IPv6 on top the `LOCKDEP=1`
kernel's table has 8,106 bytes, 86 left. Two branches later (the firewall's traffic limits,
DDR-1240 P2) it has 8,204 bytes and the build stops.

**Rule.** The place is not made larger: KASLR, the loader and the kernel's position do not
change. `kernel/main.c`, the file with the most entries, is compiled so that it finds its data
relative to its own position (`-fpie -fdirect-access-external-data`). Such code needs no entry.
Both options go on that one file only.

**How it is checked.** No new gate. The build already proves each table complete: it links the
kernel at a second address and compares it with the relocated image, and it stops when the
table does not fit. `smoke-kaslr` boots the result at different positions.

**Not covered.** As before, QEMU (TCG) only, not verified on real hardware.

## 13. P3 in detail (before the code is committed)

What section 4 left open, or says differently.

- **Numbers:** `SYS_SOCK_CONNECT6` 153, `SYS_NET_ALLOW6` 154, `SYS_DNS_RESOLVE6` 155. `ACTION_NET_ADDR6_HI` 19, `ACTION_NET_ADDR6_LO` 20.
- **The two address records carry the result of the decision too.** A reader who looks only at refusals then still finds the address.
- **The daemon** reads both kinds with the C library's `inet_pton` and installs every rule with `SYS_NET_ALLOW6`. An IPv4 rule is `::ffff:a.b.c.d` there. The reduced C library gets three more source files for this. Our own test image for `smoke-aether-sfsroot` has one IPv6 rule more, and that gate now requires two installed rules. The default configuration does not change.
- **`SYS_SOCK_CONNECT` to `0.0.0.0`** is `-EINVAL` (section 4.3 needs that). `SYS_NET_ALLOW` is unchanged.
- **The extra arm** for PM7 is P9: a program without `CAP_NET` and not sovereign, to a destination that is on the list: `r=-1`.

**The test** is one program, started five times in turn with different authority: it installs the rules (P0), P1 to P5 and P8, P9, P6 and P7, and a last call that tells the peer that all is done.

**The peer** has echo servers on ports 7777 and 7999 for both kinds of address, and a name server. An attempt on any other port, or on another address in its two networks, is answered with a reset and counted. So a refusal that let a packet out is seen from outside. (Corrected after the first boot, which was green in the kernel and red here: two older test programs call 192.0.2.1 in every boot, and the peer, as their gateway, had counted that.)

| Peer line | Shows |
|---|---|
| `WIRE_P1 six=1` | the allowed IPv6 connection was really IPv6 |
| `WIRE_P3 four=1 mapped=0` | `::ffff:10.88.0.1` was connected over IPv4, and no IPv6 packet to such an address appeared |
| `WIRE_P6 other=none done=1` | nothing arrived for the refused ports 7778, 7779, 7780 and 7781 |

**Not gated:** a list, slot or rule table that is full works as before (the code is shared). Name servers are reached over IPv4 only.

**Result** (local): every arm as required, 13 s. `smoke-aether-sfsroot` installs both rules.
