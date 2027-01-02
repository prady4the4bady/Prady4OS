# DDR-1272: holes in the network stack that are known by name

Status: built. Results in the pull request. Ref: ADR-025 (the network stack), DDR-NET-B, DDR-1271 (its limits), DDR-1264 (fuzzing), owner comment 6201619419 item 5 (dependency scanning).

## 1. What was found

The first look through the published advisories (OSV and NVD, 2027-01-02) for the code that this system takes from others: lwIP 2.2.1 and musl 1.2.5.

**lwIP 2.2.1 has holes that reach this kernel.** Upstream has repaired them since, all but one; no new release exists. The first five were tried out on this kernel before anything was changed, and all five worked:

| Hole | What it does here |
|---|---|
| CVE-2026-147166: a TCP piece that arrives out of order may end behind the receive window | the window that we keep and announce jumps to 65,535 bytes, from 0. The other side can then send far more than the program has room for |
| upstream `777e6d4`: the end of a connection that waits out of order, under a piece that fills the window | the same |
| upstream `6a3a944`: the third step of opening a connection was taken with any sequence number | a connection opens that the other side never confirmed correctly |
| CVE-2026-133944: a name server's answer to a longer question than ours is accepted | the comparison reads on behind the stored name, also behind the table, and the address in such an answer is believed. **Not repaired upstream.** An answer to a shorter question is believed too |
| upstream `dc08cf7`: an ARP message may be shorter than an ARP message | what an earlier packet left in the buffer is read as the rest. A cut-off message puts an address into the table |

The others (bounds checks for DHCP options that lie across several buffers, TCP options, IPv4 and IPv6 headers, neighbour discovery) come with the same update. Of the remaining entries for lwIP, CVE-2026-147165 needs address conflict detection, which is off here (`LWIP_ACD 0`). CVE-2026-112062 is in mDNS, CVE-2026-119053 and CVE-2026-8836 in SNMP, CVE-2026-148995 and CVE-2026-87121 in MQTT, CVE-2026-15340 in SMTP, and CVE-2026-91018 in 6LoWPAN. None of these files is compiled.

**musl 1.2.5 has holes too, in the shared library.** `tools/build_musl.sh` compiles 64 files into the library that our own programs are linked with, and none of the files with a published hole is among them. The shared `ld-musl-x86_64.so.1` on the boot volume is a complete musl and has `iconv`, `regcomp` and `getifaddrs` with their holes. None of our programs calls them, but a program that somebody brings along can. That is an update of its own, DDR-1273.

**lwIP's own assertions were never on.** `lwipopts.h` says `#define LWIP_NOASSERT 0`. lwIP asks whether the name is defined and not for its value, so this turned every one of them off, some 390 in the files that we compile. Two of the five holes above break an assertion, and the kernel said nothing. The search over the network stack on the build machine (DDR-1264) ran without them as well. It had not found these holes: a piece must end one byte behind a window of 8,192 bytes, and then everything before it must arrive in order.

## 2. Change

1. **`third_party/lwip` goes from `77dcd25a` (2.2.1) to `af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75`** (upstream's main line, 2026-12-04, from the same repository). Single repairs on top of 2.2.1 would be 20 or so patches that nobody but us has tested together. The whole difference in `src/core` and `src/include` was read: about 500 lines in, 200 out, nearly all of it checks.
2. **Our own patch for the name comparison**, in `third_party/lwip-port/patches/`. The submodule is still never changed: `tools/lwip_src.sh` copies the sources into `build/lwip/src` and applies the patch there. A patch that no longer fits stops the build. It goes away when upstream repairs this.
3. **Assertions are on.** A failed one prints `[lwip-assert] <file>:<line>` and the kernel goes on, as the port layer always intended. The texts are not compiled in, which saves about 4 KB.
4. **A tree with the old submodule does not compile** (`#error` in `lwip_port.c`): after a merge without `git submodule update` everything would otherwise build quietly with the old code. The library also depends on every lwIP source now, so an update is built.

This is no change of what the system trusts: the same upstream repository, pinned by commit as before.

## 3. Gate

Six lines more in `smoke-net-fuzz` (`net_hole_test`, after the limits of DDR-1271):

| Line | What runs | Expected |
|---|---|---|
| `PRADYOS_NET_H1` | a piece that ends one byte behind the window, then everything before it | the window is 0, kept and announced |
| `PRADYOS_NET_H2` | a waiting end of connection, then a piece that fills the last 1,000 bytes over it | less than 1,000 bytes of window left |
| `PRADYOS_NET_H3` | the third step of opening a connection with a sequence number far outside, then the right one | only the second opens it |
| `PRADYOS_NET_H4` | answers to a longer and to a shorter question, then the right one | only the last is believed |
| `PRADYOS_NET_H5` | an ARP message of 6 bytes in a buffer that held a whole one, then the whole one | only the whole one counts |
| `PRADYOS_NET_H6` | one assertion that fails on purpose | it is counted, and none failed before it since the start |

Each line has a part that must succeed, so a stack that drops everything fails too.

Mutants, each takes one repair back: LH1 the trimming (H1), LH2 the check before the end of connection is copied (H2), LH3 the sequence check (H3), LH4 the end of the stored name (H4), LH5 the end of the question (H4), LH6 the length of an ARP message (H5), LH7 `LWIP_NOASSERT 0` again (H6).

## 4. Limits

- The bounds checks that have no line above are not gated: DHCP options across buffers, TCP options, header lengths. What they read too far stays inside a receive buffer of 1,536 bytes here, so a boot shows no difference.
- The kernel grows by 12,288 bytes, nearly all of it the assertions (`LOCKDEP=1` 1,811,024 B, 89,520 B left).
- The main line is not a release. When 2.2.2 comes out, the pin should go there.
- A name server on the same network can still send false answers if it guesses the number and port of a question. That is DNS without signatures, not this hole.
- The advisories were read on one day. DDR-1274 makes that a list that is checked.
- QEMU (TCG) only, not verified on real hardware.
