# DDR-1253: the agents' action queue has a lock and gives slots back

Status: design, before code. Ref: ADR-026 (the queue), DDR-839 (dependent actions), DDR-1171 (rejection).

Every action of an agent goes through one table of 256 entries (`kernel/aether/aether_queue.c`). Found while reading it for C7.1. Both defects are from the source; section 3's test shows them in a boot.

## 1. The defects

**1. No lock.** `aether_submit` looks for a free entry, writes the number, the owner, the type and the payload into it, and only at the end marks it as used. Nothing keeps a second processor out. Two agents that submit at the same moment take the same entry, and one action is lost: its agent asks for the answer and gets `-ESRCH`. Taking the next number (`g_next_action_id++`) has the same gap, so two actions can get one number.

The entry can also hold one agent's type with the other's payload. The operator approves by number, so what is approved need not be what was shown. `aether_approve`, `aether_poll` and `aether_drop_pid` have the same gap between reading the state and changing it.

Since the queue exists (ADR-026). It could not happen while only one processor ran programs.

**2. Entries are not given back.** An approved, rejected or expired entry becomes free only when its owner asks for the answer. An agent that ends without asking leaves it behind for good. `aether_drop_pid` says that it is "called from teardown", but only the three kills for memory, rate and budget call it. After 256 such entries every submit on the machine returns `-EAGAIN` until the next start.

## 2. Change

- One spinlock around each of the six functions that use the table. The audit record is written with it held, so the log has the order of the decisions. The audit log's own lock is taken inside it, never the other way round.
- When the last thread of a process ends, its entries are marked: nobody will ask any more. A submit that finds no free entry takes a marked one that is decided or expired.
- A marked entry that still waits for the operator stays. An agent may propose something and end, and the operator can still approve or reject it. It expires after 60 seconds as before and can then be taken.
- A decided entry is not freed at once when its owner ends, because a dependent action may name it (DDR-839). It goes only when the table is full.

An entry whose owner still runs is never taken. The agent may still ask.

## 3. Gate

New gate `smoke-queue-race`, four processors, one test program `user/queuetest.c` started by the kernel as an agent in three parts:

| Arm | What runs | Expected |
|---|---|---|
| R | four agents, one per processor, submit at the same moment and ask for the answer, 200 times each. They meet by the time stamp counter, without a system call | every answer is "approved": `rounds=200 lost=0` |
| F | one agent submits without asking until it is refused, then asks for its first action and fills the place that this gave back | refused with `-11`, and the first one is still there: `r=-11 first=2` |
| C | after F has ended, another agent submits and asks | `st=2` |

| Mutant | Change | Red on |
|---|---|---|
| QL1 | the entry is chosen before the lock is taken | R |
| QL2 | a marked entry is never taken | C |
| QL3 | any decided entry is taken, marked or not | F |

The first version of F did not fill that place again. Then C always found a free one, and QL2 stayed green. The mutant run showed it.

The old queue (no lock, nothing given back) in this gate: `lost=74`, `140`, `138` and `88` of 200 on processors 0 to 3.

**Not gated:** the locks in `aether_approve`, `aether_poll` and `aether_drop_pid`, the order in the audit log, and a type and a payload from two agents. They follow from the same lock and were checked by reading. An agent may send 60 calls a second, too few for a test that has to meet such short gaps.

## 4. Limits and stop list

- One running agent can still fill the table alone, and then the others wait. A limit per agent belongs to C7.4 (budget overrun).
- `g_agent`, the table behind the desktop's cards, is written without a lock too. It is only shown, never decided on. Not changed here.
- No right changes: who may submit, ask or approve is the same as before. No key, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened.

QEMU (TCG) only, not verified on real hardware.
