# DDR-1240 — Stateful firewall and traffic shaping (C3.4)

Status: design (before code). QEMU (TCG) only, not verified on real hardware.

## 0. Scope

C3.4 is "general stateful firewall and traffic shaping (beyond egress allowlist)", exit gate "firewall gate (name TBD)". It needs C4.2. Its needed parts are built (DDR-1239 P1 to P3). TLS, which waits for the operator, plays no part in it.

| Phase | What | Gate |
|---|---|---|
| P1 | rules for both directions, for IPv4 and IPv6 | `smoke-firewall` |
| P2 | traffic shaping | more arms there |

## 1. What exists (on `dacdd018`)

[Certain] from the code:

- The allowlist decides which destination a **program** may connect to. It does not look at packets, and nothing at all decides about packets that come in.
- From outside one TCP port is open on every address: 8007, the kernel's echo server for the tests. Programs cannot listen.
- A TCP segment that belongs to no connection is answered with a reset, and a UDP packet to a closed port with an ICMP error. Both tell a scanner that a machine is there.
- The hooks lwIP offers for a filter run before it has checked the header, and before fragments are joined. A filter there must check every length itself, and there is no such hook for what goes out.

## 2. P1: the rules

**Where.** The filter reads the flat Ethernet frame at the two places where the port layer hands one over: `net_drain_locked` before lwIP sees a received frame, and `pradyos_linkoutput` before the driver gets one to send. Both hold the network lock. So one function sees both directions and both kinds of address, and lwIP stays unpatched. What the machine sends to itself never becomes a frame, so no rule is asked about it, and neither is a `connect` to an own address.

### 2.1 One rule

`struct fw_rule` (40 bytes, the same in the kernel and in programs):

| Field | Meaning |
|---|---|
| `dir` | 1 = connections others open to us, 2 = connections we open |
| `action` | 1 = allow, 2 = drop |
| `proto` | 0 any, 1 ping, 6 TCP, 17 UDP |
| `prefix`, `addr` | the other side, as 16 bytes and 0 to 128 bits. IPv4 is `::ffff:a.b.c.d`, so `10.0.0.0/8` has 104 bits. 0 bits is everybody, on both |
| `port_lo`, `port_hi` | the port of the **service**: ours for `dir` 1, theirs for `dir` 2. Not used for ping. A rule for "any" with a port range that is not 0 to 65535 therefore fits only TCP and UDP |
| `rate` | section 4 (P2); 0 is no limit |
| `hits` | filled in by the kernel |

Up to 32 rules in order, the first that fits decides. If none fits: a connection to us is dropped, one we open is allowed.

At boot the list is: ping to us allowed, TCP 8007 to us allowed. So every gate sees what it saw before, and what is open is written down in a list that can be read and changed.

### 2.2 What "stateful" means here

The kernel is a host, not a router. The TCP stack already knows every connection, with its sequence numbers. A second table beside it could only disagree with the first and be filled up by an attacker. So the filter asks the stack:

| TCP segment | Judged by |
|---|---|
| its local port has a listener, and it is a first SYN or belongs to a connection | the rules for `dir` 1 |
| belongs to a connection we opened | the rules for `dir` 2 |
| first SYN to a port without a listener | dropped if a `dir` 1 rule says so; else the stack answers with a reset, as before |
| anything else | dropped |

**Every segment is judged, not only the first, and in both directions by the same list:** what we answer on a connection others opened is judged by the rules for `dir` 1. A new rule therefore also ends the connections that are open.

A reset that goes out and belongs to no connection is the answer to a segment that was let in. It is judged by the rules for `dir` 2, like everything we send.

UDP has no connections. The filter remembers what was sent: 16 entries of own port, other address and other port, for 30 s, the oldest one makes room. A UDP packet to us passes if it is an answer to one of them, or if a `dir` 1 rule allows it and somebody listens. A UDP packet to nobody is dropped without an answer.

### 2.3 What no rule can touch

ARP, DHCP between ports 67 and 68, IPv6 neighbour and router messages, "packet too big", and multicast group messages. Without them there is no network, or a machine that is connected wrongly without a sign of it. lwIP checks each of them as before. A pong goes out without a question too, because the ping was let in.

All other ICMP messages, and all other protocols, are dropped. lwIP does nothing with them but answer.

### 2.4 Hard edges

1. **Fragments.** The first one must hold the whole header of TCP, UDP or ICMP, else it is dropped. Later ones pass: lwIP throws overlapping ones away, so they cannot change what was judged, and without the first they never become a packet.
2. **IPv6 extension headers.** Only a fragment header directly after the IPv6 header is accepted. Others are dropped, except hop-by-hop options before an ICMPv6 group message.
3. **A packet from the wire with one of our own addresses as its sender**, or with a loopback address, is dropped. Packets the machine sends to itself never reach the filter.
4. **An IPv6 packet with a `::ffff:a.b.c.d` address** is dropped. Such an address stands for IPv4 in the rules and has no business on a wire.
5. **Replacing the list is one step.** It is checked completely, then exchanged under the network lock. A wrong rule leaves the old list in place.
6. **Drops are counted, not audited.** Otherwise anybody on the network could fill the audit log.

### 2.5 For programs

`SYS_FIREWALL(op, rules, n)`, number 156:

| `op` | Does | Returns |
|---|---|---|
| 1 | replace the list by `n` rules (0 to 32) | 0, `-EINVAL`, `-EFAULT` |
| 2 | copy the list with its counters out, at most `n` | the number of rules |
| 3 | copy two counters out: dropped coming in, dropped going out | 0 |

For the operator's own programs only (`is_sovereign`), everybody else gets `-EPERM`. As with the sockets, a program in its own network namespace gets it too. Each replacement and each refused one is one audit record: `ACTION_FIREWALL` 21, number of rules, `AR_FW_SET` 32 or `AR_CAP_DENIED`.

**A connect that a rule forbids** is refused at once: `-EPERM`, audited with `AR_FW_BLOCKED` 33. The question comes last, after privacy mode, namespace, access profile, `CAP_NET` and allowlist. So the firewall can only take away, never give. It holds for the operator's programs too: they can change the rule, not ignore it. Name lookups ask the same for UDP port 53 of the name server.

### 2.6 The configuration file

`/etc/aether/config` gets `fw=` lines, one rule each:

    fw=in allow tcp 10.0.0.0/8 8007
    fw=in allow ping any
    fw=out drop any [2001:db8::]/32

Direction, action, protocol (`any`, `ping`, `tcp`, `udp`), address with an optional `/bits` or `any`, and a port, a range `a-b`, or nothing for all. A ping has no port. If there is at least one such line, the lines are the whole list. **If one of them cannot be read, the daemon installs "drop everything" in both directions and says so.** Leaving out one line quietly could leave something open that its author believes closed. For the same reason a file of 4096 bytes or more counts as one that cannot be read: until now the daemon read 256 bytes and ignored the rest, and now it reads 4096.

The reader is `user/fwcfg.h`. `tools/ci/fwcfg_test.c` runs it on the build machine inside `smoke-aether-sfsroot`: six good lines with every field compared, 22 wrong ones, and the rule that one wrong line closes everything.

## 3. Gate `smoke-firewall`

One boot with the peer from DDR-1239, `QEMU_PROBES=fw`. `user/fwtest.c` changes the rules and calls the peer; the peer then tries, and answers when it is done. So each arm is seen from outside.

| Arm | Rules | Required |
|---|---|---|
| F1 | as at boot | SYN to 8007 answered, to a closed port reset; a stray ACK, UDP to a closed port and an unknown protocol unanswered; ping answered: `open=1 rst=1 stray=0 udp=0 proto=0 ping=1` |
| F2 | allow TCP 8007 from 10.88.0.9/32, drop it from 10.88.0.0/24, allow everything | `nine=1 other=0 ping=1 six=1` |
| F3 | none | a connection opened before gets no more answers, a new one neither: `cut=1 open=0 ping=0` |
| F4 | drop out TCP to 2001:db8:88::1/128 ports 7778 to 7780 | connect to 7777 and 7781 works, to 7778 and 7780 gives `-EPERM`, IPv4 7778 works, the peer sees no segment to the forbidden ones |
| F5 | as F4, after 7777 is added to it | the open connection to 7777 sends nothing more: `cutout=1` |
| F6 | as at boot | ping in two fragments answered, a SYN whose header is split unanswered, an unknown extension header unanswered, a fragment header that says "whole" answered: `whole=1 six=1 tiny=0 ext=0`. Five pings with our own address as sender: the drop counter rises by five, `self=1` (an answer would go to ourselves, so the peer cannot see one) |
| F7 | wrong lists, wrong callers | `dir` 3, 129 bits, an upside-down port range, no action, 33 rules and a rate give `-EINVAL`; a plain program and the operator's program in its own network namespace get `-EPERM`; the list is as before |
| F8 | – | the counters of the rules in F2 and the two drop counters have moved |
| F9 | `fw=` lines, in `smoke-aether-sfsroot` | the daemon installs them and reads them back: `PRADYOS_FW_CFG rc=0 n=3 bad=0 last=25`; the host test of 2.6 passes |

| Mutant | Change | Red on |
|---|---|---|
| FW1 | no rule fits a connection to us: allowed | F3 |
| FW2 | a segment that belongs to nothing passes | F1 |
| FW3 | the number of bits is not used, every address fits | F2 |
| FW4 | the last rule that fits decides | F2 |
| FW5 | segments of a connection others opened are not judged | F3 (`cut`) |
| FW6 | packets that go out are not judged | F5 |
| FW7 | the connect does not ask | F4 |
| FW8 | the first fragment may be shorter than the header | F6 (`tiny`) |
| FW9 | the check of the sender's address is skipped | F6 (`self`) |
| FW10 | a wrong rule does not stop the exchange | F7 |
| FW11 | anybody may change the rules | F7 |
| FW12 | UDP answers from anywhere pass | see 3.1 |

### 3.1 The UDP arm

lwIP's name lookup compares the sender itself, so a wrong answer that gets past the filter changes nothing that a program sees. The counter does show it: before the right answer the peer sends one from another port, and F8 requires that it was dropped.

### 3.2 The fuzz test

`net_fuzz_test` still hands its random frames straight to lwIP, so its strength is unchanged. It now hands the same bytes to the filter first, as IPv4 and as IPv6, because the filter is the first code that reads what a stranger sent.

## 4. P2: traffic shaping

### 4.1 The rate of a rule

`rate` in an "allow" rule limits what **goes out** through it, in bytes per second, counted as whole Ethernet frames. 0 is no limit, as before. For a `dir` 1 rule that is what we answer, for a `dir` 2 rule what we send.

Shaping means waiting, not losing: a frame over the limit is kept and goes out later. TCP then slows down by itself, because it sends no more until the other side has acknowledged.

| Value | Why |
|---|---|
| at least 8000 | a connection has at most 8 KB on the way (`TCP_SND_BUF`). At 8000 that leaves within about a second, before the stack believes it lost and sends it again |
| at most 125,000,000 | one gigabit per second; above it a number is more likely a mistake than a limit |
| not in a "drop" rule, not for ping | `-EINVAL`: a pong is not judged on its way out (2.3), so a rate there would do nothing |

A rule for "any" limits its TCP and UDP together. Two rules never share a budget.

### 4.2 How

Each rule has a credit in bytes. It grows with the time by `rate` and stops at **a tenth of a second's worth plus one full frame** (1514). The tenth is the time between two network ticks: with less, a quiet machine would not reach the rate; with more, an idle rule could save up a burst.

A frame that the filter lets out through a rule with a rate:

1. goes at once, if nothing of this rule is waiting and the credit covers its length;
2. else is copied into a queue of 48 places for the whole machine, at most 16 of them for one rule;
3. else is dropped and counted under "dropped going out". That is what a full queue does in any router.

Waiting frames are looked at in the order they came, whenever the network lock is about to be released and with every network tick. A rule without credit is skipped, the others go on: **one slow rule never holds up another**, and within a rule nothing overtakes.

**A new list empties the queue.** What waited was allowed by the old rules and may be forbidden by the new ones. TCP sends it again and is then judged again.

All of this runs under the network lock that the send path holds anyway, in fixed memory (48 × 1536 bytes, not part of the image). Nothing is allocated, and a look at the queue is at most 48 steps.

### 4.3 The configuration file

`rate` and a number at the end of an `fw=` line, after the port if there is one:

    fw=in allow tcp any 8007 rate 50000
    fw=out allow tcp any rate 200000

### 4.4 Gate: new arms in `smoke-firewall`

The peer measures on its own clock what arrives.

| Arm | Rules | Required |
|---|---|---|
| R1 | none with a rate | 40 KB through the echo server take less than half the time that R2 allows as the shortest: `free=1` |
| R2 | TCP 8007 from 10.88.0.1 with rate 16000, from 10.88.0.9 with 64000 | the same 40 KB come back unchanged; at no moment has more arrived than 1.25 × 16000 × the time since the start, plus the credit of 4.2 and one frame: `echo=40960 over=0`; it takes at most three times the ideal time: `slow=0` |
| R3 | as R2 | no frame arrives before an earlier one: `gaps=0` |
| R4 | as R2, but 8000 for 10.88.0.1 | 6 KB from 10.88.0.1 and 12 KB from 10.88.0.9 at the same time. Frames of both have to wait, and 10.88.0.9 is ready first; a ping in between is answered: `other=1 both=1 ping=1` |
| R5 | as R4, with six connections of 8 KB at once from 10.88.0.1 | about 36 full frames for 16 places: the queue overflows (the drop counter moves, `full=1`), and all six still get everything back: `all=6` |
| R6 | as R4; while frames of an 8 KB echo wait, the list becomes one that drops TCP 8007 | the beginning has arrived, the rest never does: `some=1 late=0` |
| R7 | wrong rates | a rate of 7999, of 125,000,001, in a "drop" rule and for ping give `-EINVAL` |
| F9 | one `fw=` line with a rate | read back with its rate; the host test covers the lines of 4.3 and wrong ones |

R2's factor 1.25 is for two clocks that do not run alike in an emulator, not for the shaper.

| Mutant | Change | Red on |
|---|---|---|
| SH1 | the rate is ignored | R2 (`over`) |
| SH2 | the credit has no upper end | R2 (`over`), after the idle time before it |
| SH3 | the newest waiting frame goes first | R3 |
| SH4 | a rule without credit ends the look at the queue | R4 |
| SH5 | a frame that finds the queue full is sent | R5 (`full`) |
| SH6 | a new list leaves the queue alone | R6 |
| SH7 | a rate under 8000 is accepted | R7 |

### 4.5 What it does not do

Nothing slows down what others send to us: the wire has carried it by the time we see it. No priorities, no shares between connections of one rule, no limit per program. Later pieces of a fragmented packet are not judged (2.4) and so not shaped; TCP never sends any.

## 5. Limits

- The filter sits on the one network card. A second card would need its own `dir`.
- The rules are the same for all programs. What one program may do is the allowlist, the namespace and the access profile.
- No rules for time of day, no logging of single packets, no address translation: the machine is not a router.
- A dropped connection shows a scanner that something is there, because a closed port answers with a reset. Dropping both would hide it, and would also take the quick "nobody here" from everybody else.

## 6. Stop-list check

- **Keys, secrets, trust roots:** none.
- **Capability model:** the firewall only refuses. Who may change it is who may change the allowlist today. Nobody can do anything they could not do before.
- **Gates:** one is added, `smoke-aether-sfsroot` gets one more required line, none is loosened.
- **Workflow, branch protection, boot loaders, KASLR:** no change.
- **Scope and order:** the next open line of the checklist whose needs are built. C4.2 is not finished (TLS), and C3.4 uses nothing of what is missing.
