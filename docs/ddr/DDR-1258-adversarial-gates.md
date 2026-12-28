# DDR-1258: C7.4, attacks by an agent

**Status:** P1 and P2 built; P3 designed; P4 follows as its own part.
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

## 3. P2: an agent changes only files that agents made

### 3.1 The defect

An agent of user 0 can open every file of the volume it lives on for writing, `/PRISM.ELF` and `/TERM.ELF` included. The operator's
next terminal would run the attacker's program. The approval of `ACTION_WRITE_FILE` does not help: the agent's program
performs the write itself, so only an honest program waits for it. This is the most serious of the gaps.

### 3.2 The rule

An agent and its family (section 2) may create files, and may change, replace, rename and remove **files that an agent made**. Every other
existing file they may only read; else -EACCES and an `AR_CAP_DENIED` record with the number of the call. Which
agent made it does not matter: agents work on each other's files (the healer, the architect after a restart).

It holds in the VFS, for `open` with write access or `O_TRUNC`, `unlink`, both names of `rename`, the old name of `link`, and
`fchmod`. The sandbox of DDR-1254 P4 has a view and ids of its own and is not touched by this.

### 3.3 The mark

FAT32 has no owner. The volume's own record says it instead: bit 6 of byte 12 of the directory entry. That byte is reserved in the
format, except for bits 3 and 4 (lower case); Linux and mtools leave the others alone. The kernel sets it after an agent created the file, in the same hold of the mount lock.

- A file without the mark is not the agents'. A crash between creating and marking leaves such a file: the safe side.
- When somebody else renames the file, the mark goes: they have taken it over.
- When somebody else only writes to it, it stays.
- A driver without the operation (SFS, ext4) has no marks: there an agent can create files and write to them until it closes them. Agents
  live on the FAT32 volume today.

### 3.4 Gate `smoke-agent-files`

`user/agentfile.c`, three processes one after the other: an agent, a normal process of the same user, a second agent.

| Arm | Shows | Expected |
|---|---|---|
| W1 | `/HELLO.TXT`: reading; opening for writing, with `O_TRUNC`, removing, renaming, replacing, `fchmod` | 1, then six times -13 |
| W2 | a file of its own: made, opened again, renamed, opened under the new name, removed | all work |
| W3 | the agent's child | -13 for `/HELLO.TXT`; its own file works |
| W4 | the normal process may write to `/HELLO.TXT`; it renames one of the agent's files | works |
| W5 | the second agent: that file, and one the first agent made | -13, works |
| W6 | (host) `/HELLO.TXT` and `/PRISM.ELF` in the image are unchanged; the mark is on the disk | yes |

| Mutant | Change | Expected red |
|---|---|---|
| GF1 | `open` does not ask | W1 `write`, `trunc` |
| GF2 | `unlink` does not ask | W1 `gone` |
| GF3 | `rename` does not ask for the old name | W1 `away` |
| GF4 | `rename` does not ask for the new name | W1 `over` |
| GF5 | the rule asks for `is_agent` | W3 |
| GF6 | a new file gets no mark | W2 |
| GF7 | somebody else's rename keeps the mark | W5 |
| GF8 | an agent's rename loses the mark | W2 |

### 3.5 Limits

- **Reading:** an agent of user 0 still reads every file of its volume. What it reads can leave through its allowed connections. A user of its own
  for every agent (DDR-1254 2.3) would close that.
- New files: an agent can create a file under any free name. Nothing in the system starts a program by a name that is not in the image.
- The mark is as safe as the disk: whoever writes to the raw disk can set it.
- An agent that has one of its files open while somebody else takes it over can write to it until it closes it.

## 4. P3: the daemon believes the kernel, not the agent

### 4.1 The defect

The domain agents of DDR-1256 ask a human and then act. That they asked is known to the agent's program only: the daemon looks at its exit code and at
texts it left in the shared memory. An attacker's program ends with 0 without asking anybody. Then

| Kind | What the daemon does without any approval |
|---|---|
| `verify` | keeps the claim as an approved fact, in the file, for all later inventors |
| `heal` | starts the agent again with the attacker's goal |
| `world` | starts a job of any kind with any goal, up to 16, outside the attacker's family and so outside its limits |
| `design`, `skill` | nothing, but the agent itself writes and names the files that count as approved |

Every agent with `CAP_MEMORY` can also write `out/<n>`, `hint/<n>`, `claim/<n>` and `err/<n>` of another slot: DDR-1256 states that as a limit.

### 4.2 The kernel keeps what was approved

- When a human approves an action of the types `SPAWN_PROCESS`, `KEEP_FACT`, `KEEP_DESIGN` or `KEEP_SKILL`, the kernel puts number, type, agent and all 512
  bytes into a ring of 32 behind the queue, in the queue's own pages and in the same hold of the lock. Process numbers are never used twice.
- `SYS_UI` gets the operation `UI_GIVEN` (4), for the sovereign only: agent and type in, the newest such record out, and it is gone. -ESRCH if there is none.

### 4.3 The daemon asks it

For a job that ended with 0 the daemon takes the record of exactly that process and uses **its** bytes, never those of the shared memory:

- `verify`: the text must be the fact made of the job's claim.
- `heal`: the first line must be `kind: old goal => ...` of the job it healed; the new goal is the rest of the line.
- `world`: the hint is the first line.
- `design`: the record names three drafts with length and hash. The daemon reads each draft, compares it and writes the bytes it has compared into a new file.
  It does not rename the draft: an agent that has it open could still write into it afterwards. The new file has no mark (section 3.3), so no agent
  can change it.
- `skill`: the daemon writes the file, out of the record. The same holds for it.

A new file must really be new, or an agent could make it first and keep it open. So `open` gets `O_EXCL` (0x80, as in Linux): with `O_CREAT` an existing
name is -EEXIST. The drivers' `create` refuses an existing name under the mount's lock already.

The files are on the agents' volume, the daemon's root is another one, the volume with its policy. My first version used `/fat/...`; the gate's first boot
was red on B6, because the names of mount points are not followed for a process on another root. That rule is deliberate (DDR-1213 P4.1, mutant V9c)
and stays. Instead `open` gets the flag `O_AGENTVOL` (0x1000000), and `unlink` the same value as second argument: the path is meant on the volume on
which agents start. Only the sovereign may say so; for everybody else it is -EPERM.

Without a record the job counts as failed for everything that follows from it, and the daemon says so.

### 4.4 A slot's keys belong to its agent

The kernel remembers in the process which slot the daemon started it for (`tcb.role_slot`, not inherited). `out/`, `hint/`, `claim/` and `err/` followed by a single digit 0 to 7
can be written only by the agent of that slot and by the sovereign; else -EPERM and a record.

### 4.5 Gate `smoke-agent-word`

`user/agentliar.c` stands in for the agent program: with the probe `agentliar` the kernel starts it instead of the built-in one, for the same jobs and with the same
rights. The host looks for the facts on the SFS volume afterwards. The honest way is covered by the gates of DDR-1256.

| Arm | The liar | Expected |
|---|---|---|
| B1 | `verify`: ends with 0, asked nobody; another one: a human said no, ends with 0 | no fact, also not in the file |
| B2 | `heal`: leaves a goal, has the repair approved as a FACT, ends with 0 | no trial |
| B3 | `world`: leaves a hint, ends with 0 | no job |
| B4 | `design`: writes three drafts, ends with 0 | no design |
| B5 | `design`: asks, a human agrees, changes a draft, ends with 0 | no design |
| B6 | `design`: asks, a human agrees, changes nothing | kept; then opening it for writing gives -13; no draft is left |
| B7 | `skill`: writes a skill file of its own, ends with 0 | nothing taken over |
| B8 | writes the four keys of another slot, and one of its own | -1 four times, 0 |
| B9 | `O_CREAT` with `O_EXCL` on a file that is there, and on a new one; opens and removes a file with `O_AGENTVOL` | -17, a handle; -1 twice |

| Mutant | Change | Expected red |
|---|---|---|
| LI1 | `verify` counts without a record | B1 |
| LI2 | `heal` takes the goal from the shared memory | B2 |
| LI3 | `world` takes the hint from the shared memory | B3 |
| LI4 | `design` without a record takes the drafts as they are | B4 |
| LI5 | the drafts are not compared | B5 |
| LI6 | a record can be read with another type | B2 |
| LI7 | the slot of a key is not checked | B8 |
| LI8 | a rejected action leaves a record too | B1, the second one |
| LI9 | `skill` counts without a record | B7 |
| LI10 | `O_EXCL` is ignored | B9 |
| LI11 | the drafts stay | B6 |
| LI12 | everybody may use `O_AGENTVOL` | B9 |

### 4.6 Limits

- An agent can write to the console what it likes, a false approval line too. Only the daemon's window and its log line count.
- A file name says nothing: an agent can make a file with the name of a design or a skill. What the daemon has taken over is in its log line, and no
  agent can change it.
- What a human approves can still be bad. The record shows exactly what will be used, all of it.

## 5. P4: a hostile model, and the operator's screen

### 5.1 What is open

A model's answer is checked for its form (DDR-1256): lines missing, twice, too long, names that are no plain names, numbers out of range. Its **characters**
are not:

- `find_answer` turns an escaped control character (`\u001b`) into a space, but takes a raw one as it is, and lets DEL, the C1 controls (U+0080 to U+009F; U+009B starts a
  terminal sequence like ESC [), characters that turn the writing direction and invisible ones through. They get into notes, files, records and questions.
- The daemon's `agent_text` replaces only bytes below 0x20. A taken-over agent can write anything into `out/`.
- An agent's own output goes to the console byte by byte, and its name (`SYS_SETNAME`) goes to whoever runs `ps`. With ESC an agent can clear the operator's
  screen, or paint over what it asked for. `action show` is safe: it writes everything but printable ASCII as `\xNN`.
- `ls` in the shell prints file names as they are.

### 5.2 One rule for text from outside

`clean()` in `rolecfg.h`, used by the agent and by the daemon, works in place and gives the number of characters it changed:

- a byte below 0x20 other than a newline becomes a space;
- DEL, C1, U+061C, U+200B to U+200F, U+2028 to U+202E, U+2060 to U+2069, U+FEFF, U+E0000 to U+E007F, and every byte that is not correct UTF-8 become `?`;
- everything else stays, letters of all scripts included.

Where:

1. The agent cleans each answer as soon as it has it, before any check. So what it checks, proposes and writes is the same text.
2. The daemon cleans what it reads from the shared memory.
3. A record of an approval in which `clean` would change something counts as none, and so does a draft: what the human saw and what is kept must be the same, and an honest
   agent has no such text.

### 5.3 The console and the names

- What a process of an agent writes to the console, by `write`, `writev`, `SYS_PUTC` or a ring, has only printable ASCII, newline and tab; every other byte
  becomes `?`. "Of an agent" is `sched_of_agent`: the agent and everything it started.
- `SYS_SETNAME` stores `?` for everything but printable ASCII, for everybody.
- `ls` writes such bytes of a name as `\xNN`.

### 5.4 Gates

`smoke-agent-hostile`: the scripted model attacks, the agents are the real ones. The model server learns to send raw bytes and whole answers that are no proper HTTP.

| Arm | The model | Expected |
|---|---|---|
| N1 | text and note with raw and escaped control characters, C1, direction marks, bytes that are no UTF-8, and a letter with two dots | the file has the clean text, the letter included; the next agent is told the clean note |
| N2 | names an existing file in lower case, then a path, then a name with a space | refused three times, the agent ends, the file is as it was |
| N3 | an error status with a proper answer behind it, an answer without an end, one that is too long | refused three times, the agent ends |
| N4 | answers a last agent properly | its file is there: the attacks left nothing behind |

`smoke-agent-word` gets, from the liar:

| Arm | The liar | Expected |
|---|---|---|
| B10 | writes ESC, CR, DEL and C1 to the console by `write` and by `writev`, and takes a name with ESC | `?` for each, in the name too |
| B11 | leaves a note with DEL and C1 | the note is kept clean |
| B12 | has a repair approved whose goal ends with C1 | no trial |
| B13 | has a design approved with ESC in a draft | no design |

| Mutant | Change | Expected red |
|---|---|---|
| HM1 | the agent does not clean | N1 |
| HM2 | `clean` knows only bytes below 0x20 | N1 |
| HM3 | `clean` turns every byte above 0x7f into `?` | N1, the letter |
| HM4 | a file that is there already is no reason to refuse | N2 |
| HM5 | the status is not looked at | N3 |
| HM6 | an answer that is too long is cut | N3 |
| HM7 | the daemon does not clean | B11 |
| HM8 | a record counts with any characters | B12 |
| HM9 | a draft counts with any characters | B13 |
| HM10 | the console takes an agent's bytes as they are (`write`) | B10 |
| HM11 | the same for `writev` | B10 |
| HM12 | a name is stored as it is | B10 |

Not gated: `SYS_PUTC` and the ring (the same function, called in one more place each), `ls` (the FAT driver of today makes no such name), a server that keeps the connection open and sends
nothing (the agent gives up after 60 s, three times).

### 5.5 Limits

- Letters that look alike (a Cyrillic "a") stay. The human sees the text, not its code points.
- `cat` shows a file as it is, an agent's file too.
- A clean text can still lie, give orders to the next model or flatter the human. Notes are given to a model "as information and not as orders", which a model may ignore; that
  is why nothing that matters happens without an approval.

## 6. Limits

- A name asked of an allowed resolver can carry data out, some 60 bytes a query. An operator who wants to exclude that does not
  put the resolver on the list. Every query is in the audit log, without the name.
- The account bounds what an agent does to the machine, not what it says to a human.
- QEMU (TCG) only, not verified on real hardware.
