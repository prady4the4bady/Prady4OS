# DDR-1275: numbers in the network stack that nobody can guess

Status: built, gate `smoke-net-random`. Ref: ADR-025 D6 (security of the network stack), DDR-1189 L2 (`aslr_random`), DDR-811 (SHA-256, HMAC), DDR-1271, DDR-1272 (the same stack), RFC 6528 (start numbers of TCP), RFC 5452 (answers of name servers). Checklist C9.3.

## 1. What was found

By reading, for the report of C9.3. Nothing was broken into; what follows is arithmetic on the source.

**The start number of every TCP connection is known to everybody.** `tcp_next_iss` in lwIP adds the age of the stack, in half seconds, to a counter that begins at 6510, unless the port defines `LWIP_HOOK_TCP_ISN`. Ours does not. Somebody who cannot see our packets can work out the number, open a connection in the name of another address and send data into it: exactly what the start number is there to prevent. The comment on `pradyos_lwip_rand` says that it makes these numbers. lwIP never asks it for them.

**The other numbers follow from each other.** `pradyos_lwip_rand` is a xorshift generator with 32 bits of state, and it returns the state. Whoever sees one value computes all that follow. It gives the number and the source port of a question to a name server, the source port of a connection and the number of a DHCP request. It starts with the clock, a few hundred ticks after power-on, so the first values can be tried out as well. A false answer from a name server is then a matter of knowing one earlier number, for instance from a question for a name of the attacker's.

## 2. Change

All in `third_party/lwip-port`.

1. `net_init` makes a secret of 32 bytes before the stack starts: SHA-256 over eight values of `aslr_random`. It stays in memory for this one start and is never printed, stored or used for anything else. It is no key in the sense of C3.3: nothing is encrypted or signed with it.
2. `pradyos_lwip_rand` returns HMAC-SHA-256 of the secret over a counter, eight values from each block.
3. `LWIP_HOOK_TCP_ISN` is defined as RFC 6528 says: HMAC of the secret over both addresses and both ports, plus the clock of the stack (`sys_now`) in steps of 4 microseconds. Each pair of ends has a number space of its own, and a new connection between the same ends starts behind the old one.

The three uses of the secret begin with different bytes, so no output of one is an output of another.

## 3. Gate

`smoke-net-random`, two starts, each until the last line:

- **N1** eight connections from one address, eight ports: the first bytes of their start numbers take at least three values. (By chance fewer: once in 10^12.)
- **N2** the same with one port and eight addresses.
- **N3** the same connection twice, with the stack's clock put forward by 100 ms in between: the second number lies behind the first by at least 25,000 and less than 2^20, which is 4.2 s.
- **N4** eight times: a value, and the value that the old generator would give after it. None is equal. (By chance one: once in 5 * 10^8.)
- **N5** a value made for this test alone differs between the two starts.
- **N6** (from C4.2 P2 on) the same with one port and eight addresses of IPv6 that differ in their last byte only.

Before the change N1 and N2 say 1, N4 says 8, and N5 does not exist.

Mutants: RN1 the hook is not defined (N1, N2, N3), RN2 no clock in the start number (N3), RN3 the old generator (N4), RN4 the secret is never made (N5), RN5 the ports are left out (N1), RN6 the addresses are left out (N2, N6), RN7 only the first four bytes of an address count (N2, N6).

From C4.2 P2 on an address goes in as 16 bytes, one of IPv4 as `::ffff:a.b.c.d`: lwIP's own `ip_addr_t` has gaps and a zone number, and would give one connection two numbers.

## 4. Limits

- The secret is as good as `aslr_random`: a virtio random device or RDSEED, else RDRAND, else the time stamp counter. The last is weak; the kernel says so at every such start (`aslr: weak entropy`). The gate's machine has neither device nor instruction, so N5 shows that the starts differ and not that they cannot be guessed.
- Somebody who sees the packets does not need to guess. Against them only encryption helps (TLS, C4.2 P4).
- The clock moves every 10 ms. The precise one (`ktime_mono_ns`) is not running yet when the network comes up.
- Each new connection costs about four rounds of SHA-256 more.
- QEMU (TCG) only, not verified on real hardware.
