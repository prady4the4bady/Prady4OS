# DDR-1276: at most ten ICMP error answers in a second

Status: built, gate `smoke-net-fuzz`, lines L5 to L7. Ref: ADR-025 D6 item 3, DDR-NET-B, DDR-1271 section 4, DDR-1272 (patches of our own), RFC 1812 section 4.3.2.8, RFC 4443 section 2.4 (f). Checklist C9.3.

## 1. What was found

ADR-025 D6 is headed "all enforced; this is the binding part". Its item 3 orders a limit for ICMP error answers: at most 10 in a second. DDR-1271 found that nothing of it was ever built.

An error answer repeats the beginning of the packet that caused it and goes to the address that the packet names as its sender. Whoever writes a false sender into it can send our answers to somebody else, as many as they send packets. Each answer also takes memory from the kernel's heap.

## 2. Change

- Before lwIP builds an error answer (`icmp_send_response`, and `icmp6_send_response_with_addrs_and_netif` for IPv6) it asks the port: `pradyos_icmp_may_answer`. A refusal drops the answer before it takes any memory.
- The port keeps the times of the last ten answers. An eleventh goes out only when the oldest of them is a second old. So no second, wherever it begins, has more than ten. Both protocols share the ten.
- A refusal prints `ICMP_RATELIMITED`, at most once a minute, so that an attacker cannot fill the console. ADR-025 says once in a window of one second; this is less.
- lwIP has no hook at this place. The question comes in through a patch to the copy that is compiled (`third_party/lwip-port/patches/0002-icmp-limit.patch`), as for DDR-1272.

Answers to a ping are not error answers and are not counted, as ADR-025 has it.

## 3. Gate

Three lines more in `smoke-net-fuzz`:

- `PRADYOS_NET_L5`: 40 datagrams for a port that nobody has, at one moment. lwIP's own counter of ICMP messages goes up by 10.
- `PRADYOS_NET_L6`: a second later the same again, 10 more.
- `PRADYOS_NET_L7`: the console was told once in all this. The first version of the code told it 30 times.

Before the change L5 says 40.

Mutants: IL1 the port always says yes (L5), IL2 it never says yes again (L6), IL3 lwIP does not ask (L5), IL4 every refusal is printed (L7).

## 4. Limits

- A burst uses up the ten, and for the rest of that second honest senders get no answer either. That is what such a limit does.
- The IPv6 half is compiled from C4.2 P2 on. It is the same question at the same place, and has no line of its own.
- SYN cookies (D6 item 5) are still not there. lwIP has none. What stands in their place is the fixed number of connections of DDR-1271: a flood costs no memory and cannot keep an outgoing connection from its entry, but it can keep others out of a port that listens.
- QEMU (TCG) only, not verified on real hardware.
