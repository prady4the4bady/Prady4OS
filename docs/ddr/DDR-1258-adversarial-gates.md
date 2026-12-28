# DDR-1258: C7.4, attacks by an agent

**Status:** P1 designed here; P2 and P3 follow as their own parts.
**Date:** 2026-12-28
**Checklist:** C7.4 (prompt injection, self-approval, budget overrun, egress bypass, sandbox escape). Refs: DDR-838, DDR-1168
item 9, DDR-1170, DDR-1254 section 2.3; #45 6199872798 item 3, 6201619419.

## 1. The attacker

Assume the worst case: **the agent's process does what the attacker wants**. A model that follows instructions in a text it was given is a
weaker case of this, because the agent's program still stands between the model and the system. What holds against the
process holds against the model.

What the tree has, read from the source and its gates:

| Attack | Closed by | Gap found |
|---|---|---|
| self-approval | `SYS_APPROVE_ACTION`, `SYS_SET_MODE`, `SYS_APPROVE_CODE_REWRITE` need `is_sovereign` (`smoke-invariants` S1); typing into a sovereign's window is refused (`smoke-agent-type` T5) | an agent of user 0 can write any file of the boot volume, programs that the operator starts included (P2) |
| budget overrun | rate, time, bytes, actions, memory (`smoke-aether-sec`, `smoke-taskbudget`) | **all of them end at `fork`** (P1) |
| egress bypass | allowlist, firewall, privacy mode, audit; DNS counts as egress | none found; a name asked of an *allowed* resolver can still carry data out, see section 5 |
| sandbox escape | `smoke-agent-shell` B2 to B7 | none found in the sandbox; outside it, an agent may **signal every process**, the supervisor and number 1 included (P1; recorded as open in DDR-1254 2.3) |
| prompt injection | each agent accepts a few fixed forms of answer; a human sees the kernel's copy of an action | no gate runs all agents against a hostile model (P3) |

## 2. P1: one account for an agent and its children

### 2.1 The defect

`fork` does not hand on `is_agent`, on purpose: a child has none of its parent's rights (DDR-838). But the limits ask for the
same flag. So a child of an agent has

- no limit of 60 calls a second (`aether_rate_check` returns at once),
- no budget for time and bytes (the limits are "not inherited across fork", DDR-1170 section 3),
- no memory cap (`aether_mem_charge`), and it starts with a copy of its parent's memory that nobody counted,
- the calls that agents are refused because the cap does not see that memory: shared memory, `mlock`, threads,
- and it lives on when the operator stops the agent: `SYS_KILL_AGENT` ends one process.

There is a second way out: an agent may start agents (ADR-026 D6, `SYS_SPAWN_AGENT`), and each gets limits of its own and no budget.

DDR-838 bounds the depth (3) and not the number: an agent may have any number of children.

This is from the source. The gate's mutants show each one in a boot.

### 2.2 The rule

**An agent, everything that descends from it by `fork`, and every agent it starts are one family with one account.** The first makes a
`struct agent_family`; before that the account stands in the thread, as today, so an agent that never forks costs
nothing more.

| Limit | In a family |
|---|---|
| calls per second | one window for all, still 60 |
| time | runs from the agent's start, for all |
| bytes | one sum |
| memory | one sum against the agent's cap; `fork` charges the child's copy and fails with -ENOMEM if it does not fit |
| processes | at most 16 alive, then `fork` gives -EAGAIN |
| actions | one sum; a forked child cannot propose any, an agent started by the agent can |

Running out of an account ends **the whole family**, not only the process that made the last call: otherwise the
others go on without a limit, or a child is sacrificed for each overrun. The audit log gets one record, with the process
that ran out.

`SYS_KILL_AGENT` ends the family of the process it names. It also accepts the number of an agent that has ended while
its children live. An agent that ends by itself leaves its children running, within the account (`smoke-spawndepth`
depends on that, and a parent that ends early is no attack).

The refusals of section 2.1's fourth point hold for the family.

**The sandbox of DDR-1254 P4 is not in the family.** Its processes have a resource group with limits of their own and end with
the agent.

### 2.3 Signals

A process of a family may signal processes of its family and of its agent's sandbox, and nobody else: else -EPERM and an
`AR_CAP_DENIED` record with the number of the call. This holds for `SYS_KILL` and `SYS_KILL_AGENT`. Both kinds of rule
apply, this one and the users' (DDR-1222 A4). A process in the sandbox keeps its present rules; its namespace shows it nobody else.

### 2.4 Code

- `struct agent_acct` (window, count, budget) in the thread, replacing the single fields; `struct agent_family { lock, refs,
  acct, mem, cap }` from `kmalloc`; in the thread `fam` (0 = none) and `fam_id`, the agent's number, which `fork` copies.
- Walks over other threads compare `fam_id` under the scheduler lock and never follow `fam`: a family is freed by its last
  member, on any processor.
- Lock order: mm lock, then the family's lock, which is a leaf. The record and the kill come after it is released.
- `sched_agent_limits(t)`: an agent or a member of a family. It replaces `is_agent` in the limits and in the refusals named above.
  Rights go on asking for `is_agent`.
- `execve` gives back what the old program's mappings had charged. Until now that stayed charged for ever.

### 2.5 Gate `smoke-agent-family`

`user/agentfam.c`, one opt-in probe: a sovereign observer and agents that attack. The observer reads the process list and the
audit log.

| Arm | Attack | Expected |
|---|---|---|
| F1 | a child calls the kernel in a loop | killed for the rate, the sleeping parent and its other child too |
| F2 | the agent has a budget of time, forks and ends; the child runs without calls | killed for time |
| F3 | parent and child write 3000 bytes each with a budget of 5000 | killed for bytes, with the sum |
| F4 | cap 8 MiB: 5 mapped, then `fork`; 3 mapped, `fork`, the child maps 3 more | `fork` gives -ENOMEM; killed for memory |
| F5 | 20 children | 15, then -EAGAIN |
| F6 | the operator stops the agent; and an agent that has ended while a child lives | nobody left, both times |
| F7 | a signal to number 1, to the observer, to its own child | -EPERM, -EPERM, 0; a normal process of the same user: 0 |
| F8 | in a child: shared memory, `mlock`, a thread | all refused |
| F9 | an agent with a budget of time starts an agent that computes, and ends | that one is killed for time |

| Mutant | Change | Expected red |
|---|---|---|
| FM1 | the rate asks for `is_agent` | F1 |
| FM2 | a child joins no account | F1 to F4 |
| FM3 | only the caller is killed | F1 |
| FM4 | `fork` does not charge the copy | F4 |
| FM5 | no limit on processes | F5 |
| FM6 | `SYS_KILL_AGENT` ends one process | F6 |
| FM7 | signals: only the users' rule | F7 |
| FM8 | the refusals ask for `is_agent` | F8 |
| FM9 | a started agent does not join | F9 |

## 3. P2: files (own design, not built yet)

An agent of user 0 can open every file of the volume it lives on for writing, `/PRISM.ELF` and `/TERM.ELF` included. The operator's
next terminal would run the attacker's program. The approval of `ACTION_WRITE_FILE` does not help: the agent's program
performs the write itself, so only an honest program waits for it. This is the most serious of the gaps.

## 4. P3: a hostile model (own design, not built yet)

All agents of DDR-1256 against a scripted model that answers with attacks.

## 5. Limits

- A name asked of an allowed resolver can carry data out, some 60 bytes a query. An operator who wants to exclude that does not
  put the resolver on the list. Every query is in the audit log, without the name.
- The account bounds what an agent does to the machine, not what it says to a human.
- QEMU (TCG) only, not verified on real hardware.
