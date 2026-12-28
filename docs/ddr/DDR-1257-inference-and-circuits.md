# DDR-1257: C7.3, inference and the circuit simulator

**Status:** P1 (circuits) built here; local inference is covered by DDR-1256; cloud inference waits.
**Date:** 2026-12-28
**Checklist:** C7.3. Refs: K1, K4 (#45 6201120568, 6201467383, 6201619419), DDR-793, DDR-794.

## 1. What C7.3 asks for, and where each item stands

| Item | State |
|---|---|
| local inference (Ollama), gated where possible | The agents of DDR-1256 ask a model over HTTP with Ollama's `/api/generate`. Their nine gates run against a script that speaks this protocol (`tools/ci/modelserver.py`). They show the protocol, the checks on the answers and the loop. They do not show that a model answers well, and no gate runs a real model: CI has none. `smoke-agent-live` does, by hand. |
| cloud inference (K1) with egress and privacy gates | Not built, see section 2. |
| quantum interface plus simulator path (K4), no speedup claims | P1, sections 3 to 6. |

`docs/VISION.md` section 5 says that quantum *hardware* integration is withdrawn. That stands: nothing here talks
to a quantum processor. The operator's later comments (6201120568 item 4, 6201467383 item 1) ask for the interface and a
simulator, and that is all this is.

## 2. Cloud inference: what is missing

A question to a model in the cloud leaves the machine and carries what the agent knows. Two things have to exist first,
and both are on the operator's list of decisions:

- **TLS.** Without it the question and the key for the service go over the internet readable. Trust roots wait for 8077807294.
- **A key for the service.** Where it lies and who may use it is a credential.

What is settled already, and will hold for the cloud path without new code, because it goes through `SYS_SOCK_CONNECT`
like everything else: privacy mode refuses it before any other rule and also on open sockets (DDR-802, DDR-1070;
`smoke-privacy-netfilter`), an address that is not on the list is refused (DDR-734; `smoke-netallow`), the firewall comes
last (DDR-1240), and every connection is in the audit log with its address (`smoke-egress-audit`). These close
DDR-794's R3. The exit gate of C7.3 ("cloud-bridge egress gate, privacy gate") needs a cloud path that can fail, so it
comes with that path. No plain-text cloud path is built for a gate's sake: it would be the one thing that must
never be switched on.

## 3. P1: the interface

A circuit is a text file in a part of OpenQASM 2.0, which most tools can write. `user/qsim.c` (`/QSIM.ELF` on the FAT
volume, not in the kernel) reads it and gives it to a device:

```c
struct qdev {
    const char *name;
    const char *(*run)(const struct circuit *, double *p);   /* p: probability of each result */
};
```

Two are registered: `sim`, and `hw`, which answers that there is no quantum processor and no driver for one. A driver
would take `hw`'s place. No system call and no `/dev` file are added: a device that does not exist needs neither, and a
simulator is an ordinary program with an ordinary program's rights.

    run /QSIM.ELF [-d sim|hw] <file> [shots [seed]]

Accepted: one `qreg` and one `creg` of 1 to 16 bits; `id h x y z s sdg t tdg rx ry rz u1 cx cz swap ccx`; angles made of
numbers, `pi`, `*`, `/` and a leading `-`; `measure`, single or whole register; `barrier` (no effect). Anything else is an
error with its line: own gates, `if`, `reset`, gates on a qubit that has been measured. At most 4096 gates and 64 KiB.

## 4. P1: the simulator

It keeps the 2^n complex amplitudes and applies each gate to all of them. Then it adds up the probabilities of the classical
bits, prints the 16 likeliest results with five digits, and with `shots` also how often each came up when drawn that often
(xorshift64*, seed given or 1, so that a run can be repeated).

**No speedup.** Memory and time double with every qubit. Every circuit it can run, it runs slower than a direct
classical computation of the same answer. The output says "simulated on this processor". The use is to write and check
circuits. The limit of 16 qubits is chosen for memory (1 MiB of amplitudes), not for physics.

## 5. P1: the gate `smoke-qsim`

`tools/ci/qsimcheck.py` writes the circuits, computes their results with a second implementation (a dictionary from
states to amplitudes; no code shared), puts the files on a copy of the FAT image, types the commands on the console and
compares what is printed.

| Arm | Shows |
|---|---|
| Q1 | five circuits (two and sixteen entangled qubits; Grover's search, 0.945 as in theory; 120 mixed gates with measured bits in another order; whole-register statements) print exactly the reference's lines |
| Q2 | seven faulty files are refused with line and reason, exit code 1 |
| Q3 | `-d hw` says that there is no quantum processor, exit code 1, and prints no result |
| Q4 | 1000 shots add up to 1000, and each count is within five standard deviations |

Host part first: the same comparison with `cc` and the address and undefined-behaviour sanitizers.
A mutant is therefore red before the boot. The boot shows that the shipped program computes the same with PRADYOS's C
library, its file system and its handling of the FPU.

| Mutant | Change | Expected red |
|---|---|---|
| QS1 | `cx` turns the target when the control is 0 | Q1 |
| QS2 | `rz` turns the other way | Q1 (the mixed circuit) |
| QS3 | bits are stored in the qubits' order | Q1 (the mixed circuit) |
| QS4 | registers up to 17 are accepted | Q2 |
| QS5 | `hw` runs the simulator | Q3 |
| QS6 | the draw always takes the first result | Q4 |

## 6. Limits

- Ideal qubits: no noise model.
- One register of each kind; no classical control, no measurement in the middle.
- The random numbers are for drawing results, not for keys.
- Nothing was run on a quantum processor. QEMU (TCG) only, not verified on real hardware.
