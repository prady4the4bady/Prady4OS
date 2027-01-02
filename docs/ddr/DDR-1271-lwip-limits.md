# DDR-1271: the network stack's limits hold

Status: built. Results in the pull request. Ref: ADR-025 D4 and D6 (the design of the network stack), DDR-NET-B, DDR-987 (one lock around the stack), DDR-1264 (the fuzzer that found it).

## 1. The defect

ADR-025 D4 orders `MEMP_MEM_MALLOC=0`: lwIP takes its connections, segments, timers and receive buffers from pools of a fixed size. `lwipopts.h` has `MEMP_MEM_MALLOC 1` and says that "determinism is kept via the MEMP_NUM_* count caps below". It is not: with that setting `memp_malloc` asks the kernel heap and never looks at a count. No `MEMP_NUM_*` and no `PBUF_POOL_SIZE` has any effect. Two things follow.

**Connections without limit.** The echo server on port 8007 always runs. Everybody who can reach the machine can open connections to it until the kernel's heap is used up, one packet each. A connection that was opened and then stays silent is never given back. lwIP would push out old connections when its pool is empty, but the pool is never empty.

**A timer that fails once is gone.** lwIP arms each of its timers again after it ran (`lwip_cyclic_timer`), and that takes a small piece of memory. If the heap has none at that moment, the timer is not armed and nothing ever arms it again. That is the clock of TCP (nothing is repeated, nothing times out), of ARP, of DHCP (the address is not renewed) or of DNS (a question never ends). Until the next start, even when memory is there again a moment later. The first defect is one way to get there.

Both were found by the search over the network stack on the build machine (DDR-1264 section 5). The setting is as old as the stack.

## 2. Change

`MEMP_MEM_MALLOC 0`, as ADR-025 says. The pools are in the kernel's BSS, so `kernel.bin` does not grow by them. Data that is sent still comes from the heap (`PBUF_RAM`), as before.

| Pool | Entries | Why this many |
|---|---|---|
| connections (`MEMP_NUM_TCP_PCB`) | 16 | as written until now; programs have at most 8 |
| segments (`MEMP_NUM_TCP_SEG`) | 16 × (`TCP_SND_QUEUELEN` + `TCP_OOSEQ_MAX_PBUFS`) | every connection can have its send queue full, so a program's `write` never fails because of other connections |
| receive buffers (`PBUF_POOL_SIZE`) | 128 of 1,536 bytes | as ADR-025 says; a whole frame fits into one |
| timers (`MEMP_NUM_SYS_TIMEOUT`) | lwIP's own count | one for each timer there is. A timer gives its entry back before it takes the next, so it always gets one |

With fixed pools two more things have to hold:

- **The kernel's own connections come first.** The echo server listens with the lowest priority, and a connection inherits it. When the table is full, lwIP closes the oldest connection of lower priority for a new outgoing one. So strangers on port 8007 cannot keep a program from connecting.
- **One connection cannot hold all receive buffers.** Pieces that arrive out of order wait in a receive buffer each, even one byte. At most 8 of them per connection (`TCP_OOSEQ_MAX_PBUFS`), the rest is dropped and sent again by the other side. When a program does not read, its connection can also hold what was put together from them. Eight programs' connections hold 72 buffers at most in that way, so at least 56 remain. Pieces that only wait are freed by lwIP when the buffers run out.

## 3. Gate

Four lines more in the boot test that `smoke-net-fuzz` looks at (`net_limit_test`, after the hostile frames):

| Line | What runs | Expected |
|---|---|---|
| `PRADYOS_NET_L1` | 64 connection requests to port 8007 from different senders | at most 16 connections exist |
| `PRADYOS_NET_L2` | one outgoing connection while the table is full | it gets its entry |
| `PRADYOS_NET_L3` | one of the connections is opened completely and gets 40 single bytes, all out of order | between 1 and 8 wait |
| `PRADYOS_NET_L4` | all timers become due (the stack's clock is put forward by 2 s) while the heap refuses every request | as many timers as before |

The old code fails three of them: L1 with 66 connections, L3 with 40 waiting pieces, L4 with 1 timer left of 6.

| Mutant | Change | Expected red on |
|---|---|---|
| NP1 | `MEMP_MEM_MALLOC 1` (the old setting) | L1, and L4 in the same log |
| NP2 | the echo server listens with normal priority | L2 |
| NP3 | no limit for pieces out of order | L3 |

The test uses the kernel's own receive path, as the hostile frames do, because QEMU's user network does not let the host send such packets. It closes the connections it made.

## 4. Limits

- Strangers can still occupy the echo server itself: 16 silent connections, and it takes no more until they are closed or pushed out. It is a test service.
- ADR-025 D6 also orders a limit for ICMP answers (at most 10 in a second, item 3) and SYN cookies (item 5). Neither is there: this lwIP has no SYN cookies, and nothing counts ICMP answers. With this change half-open connections are limited by the pool and end after 20 s. The limit for ICMP is open.
- Data to be sent still needs the heap. If it is refused, the data is sent again later or the program's `write` fails, as before.
- QEMU (TCG) only, not verified on real hardware.
