# DDR-1255: a pipe has a lock

Status: design, before code. Ref: DDR-787 (separate counts for the two ends), DDR-790 (a double free of a pipe, never explained).

A pipe is a ring of 4096 bytes with two positions and two counts of open ends (`kernel/proc/pipe.c`). Found while reading it for C7.1's sandboxed shell, which talks to its agent through pipes. The defects are from the source and the compiled code; section 3's test shows them in a boot.

## 1. The defects

Nothing in `pipe.c`, nor in its callers, keeps two processors apart. It could not matter while only one processor ran programs.

**1. A reader can take a byte that is not there yet.** `pipe_write` does `ring[p->head++ & MASK] = s[i++]`. In the kernel we build, the new `head` is written first and the byte after it (`pipe_write` in `build/kernel.elf`: the store to `head`, three instructions later the store of the byte). A reader on another processor that sees the new `head` reads what lay in that place 4096 bytes ago.

`pipe_read` has the same defect the other way round: it writes the new `tail` first and reads the byte after it. When the pipe is full, a writer on another processor can put a new byte there in between, and the old one is lost.

**2. Two writers lose bytes.** Both take the same `head`, both write to the same place. One of them can also set `head` back to an older value. If the reader has already passed it, the pipe looks full and not empty at once, and gives out up to 4 GiB of old bytes. Two writers are normal: every program a shell starts writes to the same pipe as the shell.

**3. The counts of open ends get lost.** `fork`, `dup2`, `close` and exit change them with plain `++` and `--`. Two programs that do so at the same moment lose one change. If the count stays too high, a reader waits for ever for the end of the input. If it gets too low, the pipe is freed while somebody still has it: a use after free, and then a second free. [Guessing] This may be what DDR-790 saw and could not explain. It is not claimed here.

**4. Asking and doing are two steps.** `sys_write` waits until the pipe is not full and then writes. If another writer fills it in between, nothing is written and the call returns 0, which no program expects. `sys_read` waits until there is something and then reads. If another reader takes it in between, the call returns 0, which means "end of the input" although the writer goes on. A lock inside each step does not help. The first run of the gate with the lock alone showed the write: `a=1048576 b=14336`.

## 2. Change

One spinlock in each pipe. Reading, writing, opening and closing an end take it, with interrupts off, for at most the 256 bytes that the callers copy at a time. The last close decides under the lock that the pipe is unused and frees it after giving the lock back: nobody else can have it then.

The four questions (`pipe_full`, `pipe_has_data`, `pipe_readers`, `pipe_writers`) stay without the lock. Each reads one or two whole words, and every caller that waits asks again.

The lock is taken last and nothing else is taken under it.

`sys_write` and `sys_read` go back to waiting when their step did nothing. `sys_read` reports the end only when no writer is left and, asked after that, the pipe is empty. io_uring never waits, and still does not.

## 3. Gate

New gate `smoke-pipe-race`, four processors. `user/pipetest.c` forks, and each process pins itself to a processor of its own:

| Arm | What runs | Expected |
|---|---|---|
| D | one writer, one reader, 4 MiB of a pattern whose period (251) does not divide the ring | every byte is right: `n=4194304 bad=0` |
| W | two writers, 1 MiB each of its own letter, one reader | `a=1048576 b=1048576 other=0` |
| R | one writer, 1 MiB, and two readers. Each one asks after its last read whether the input has really ended | `sum=1048576 early=0` |
| C | two processes duplicate and close the write end, 20000 times each. Then: is the input ended while one writer is left, and after that one has closed? | `open=0 closed=1` |

| Mutant | Change | Red on |
|---|---|---|
| PL1 | a writer takes no lock, but stores the byte before `head` | D and W |
| PL2 | a reader takes no lock | D |
| PL3 | the counts are changed without the lock | C |
| PL4 | a write that did nothing returns | W |
| PL5 | a read that did nothing returns | R |

**What the unchanged code (PL0) did:** `D bad=1`, then `W a=2180391 b=2014112`: the reader got about 4 MB out of a pipe into which 2 MB had been written. R and C printed nothing. With PL1: `D bad=15`, `W a=2537642 b=1656670`. My first table expected PL1 on W only. D is red because the reader moves `tail` before it has read the byte (section 1), so a writer without the lock can still overwrite it.

PL4 and PL5 depend on two processors meeting in a short gap. They happen many times in a run, but not a fixed number.

## 4. Limits and stop list

- A write is still cut into pieces of 256 bytes, or shorter when the pipe is nearly full, and another writer's bytes can come between them. POSIX wants up to 512 bytes in one piece. Older than this change, not changed here.
- Waiting for a pipe is still a loop with `yield`.
- No right changes, no key, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened.

QEMU (TCG) only, not verified on real hardware.
