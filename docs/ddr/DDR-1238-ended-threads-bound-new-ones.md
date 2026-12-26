# DDR-1238: a program must not start threads faster than ended ones are freed

Written 2026-12-25, before the code, on `fix-first-run` `4ef2a40c` (DDR-1188 A12, #254). It carries on from DDR-1207 and DDR-1200 D5.

## 1. The failing run and the mechanism

**The run.** Local `smoke-schedclass` on `bfd48a8e`, arm C5 without a pace: `[kheap] large registry full in_use=1024`, then `SCHED FAIL: C5 create`. `SYS_THREAD_CREATE` had returned an error. 24,608 pages were free.

**What fills.** An ended thread keeps its record (`struct tcb`, 10,304 B) and its kernel stack (16 KiB) until the kernel thread `reaper` has freed them. Each is one entry of the heap's table of large blocks, `large[1024]` in `kernel/mm/kheap.c`. About 100 entries are in steady use, so about 460 ended threads fill it. Then every `kmalloc` above 2 KiB fails, for the whole system.

**How fast they are freed.** `reaper` takes at most 64 threads in a pass and then waits for a grace period, which is at least one tick. Like any thread it waits for its turn, and a pass needs two. Measured with counters in the kernel (QEMU, 4 CPUs), behind a thread that never sleeps: 12 or 13 turns and 6 or 7 passes in 25 ticks. That is about 16 threads per tick at most.

**How fast they are made.**

| Boot | Threads started and ended | Time | Per tick |
|---|---|---|---|
| the parent shares its CPU with other busy threads (4 boots) | 1,000 | 5.0 to 10.0 s | 1 to 2 |
| the parent has the CPU to itself, `reaper` is on the same CPU | 1,000 | 280 ms | 36 |
| the same, `reaper` is on another CPU behind a busy thread (2 boots) | 699, then refused | 156 and 180 ms | 39 to 45 |

In the last two boots the kernel kept other threads off the parent's CPU, and both failed at the same round. So chance only decides whether a boot meets the fast case.

**What it means.** Nothing makes the starting side wait for the freeing side. Any program can fill the table with an ordinary loop that starts a thread and waits for its end. A faster machine does it more easily, because the grace period is counted in ticks of 10 ms: at 20 µs per thread, 460 threads end within one tick. DDR-1207 raised the table from 256 to 1,024 entries for the same kind of loop (#135). A larger table only moves the point where it fills.

## 2. Decision

**D1. Count.** The kernel counts the threads and processes that have ended and whose memory is not free yet:

- a thread made by `SYS_THREAD_CREATE` from its end on, because `reaper` has to find it;
- anything else from the moment it is collected (by `wait4` or by `reaper`), because its memory still waits for a grace period;
- each until its memory has been freed.

A process that has ended and whose parent has not asked for it yet is not counted. Its parent decides how long it stays.

**D2. Wait.** `SYS_THREAD_CREATE` and `SYS_FORK` sleep while that count is 128 or more, one tick at a time, and look again. They do so before they take any lock or memory. A program that starts threads one after another then runs at the pace of `reaper`.

**D3. A bound.** After 100 ticks (1 s) a caller goes on all the same. If `reaper` could not run at all, a start would be slow, not stuck. A caller with a pending `SIGKILL` stops waiting at once.

**D4. Why these numbers.**

- 128 ended threads hold 256 entries of the table and 4 MiB. With the 100 in steady use, about 660 entries are left for threads that live, that is about 330.
- 128 is twice what `reaper` frees in one pass. So it never finds its next pass empty while callers wait.
- A burst of fewer than 128 short threads is not slowed down at all.

**D5. What stays.** `REAP_BATCH` (64), the grace period, the table's size, `THREAD_MAX_PER_MM` (64 live threads in a process).

**Not taken:**

- *A larger table, or records and stacks outside it.* DDR-1207 calls the second the better design in the long run, and it still is one for the number of living threads. For ended threads it only trades the table for memory: 45 threads per tick are 36,000 pages in a second, and this machine had 27,000 free.
- *A higher priority for `reaper`.* It would free faster, but a pass cannot be shorter than a grace period. So there would still be a speed at which the table fills.
- *An error, `-EAGAIN`.* Programs that start and join threads in a loop are correct programs. They would fail.
- *A count per process.* It would be fairer: here a program that starts one thread can wait because another one starts thousands. But the table is shared by all, so the bound has to be one for all too. A pass frees 64 at once, which leaves room for every caller that waits.

## 3. Gate: arm C6 in `smoke-schedclass`

After C5. Three operations of `SYS_SCHED_CPU` help it, only in the test boot, like operations 3 to 8 and 10: 11 stops `reaper` before its next pass or lets it go on, 12 says how often a start has slept, 13 says how many ended threads the kernel counts.

1. All ended threads are freed first. Then `reaper` is stopped. A thread starts threads and waits for each one's end, without a pace.
2. The arm waits until a start has slept, or was refused. `waited`: a start has slept, and at most 200 threads had been started by then.
3. `bound`: within 10 s another thread is started although `reaper` is still stopped (D3). Then the starting thread ends.
4. `fork`: now a `SYS_FORK` takes at least 0.5 s. It sleeps for the whole second of D3; without the sleep it takes milliseconds.
5. `reaper` goes on, and so does the loop. `after`: at least 50 more threads are started within 10 s. With the bound of 1 s alone it would be 10.
6. `left`: the count comes back to 0 within 10 s after the last thread.

`PRADYOS_SCHED_C6 refused=0 waited=1 bound=1 fork=1 after=1 left=0`

Nothing in it depends on how fast the machine is. Without D2 the table fills while `reaper` stands still, whatever the speed.

| Mutant | Change | Red on |
|---|---|---|
| TS1 | `SYS_THREAD_CREATE` does not wait (the kernel before D2) | `refused=1`, `waited=0` |
| TS2 | `SYS_FORK` does not wait | `fork=0` |
| TS3 | the wait has no bound | `bound=0` |
| TS4 | freed threads are not taken off the count | C5 `ran_ok=0`, because every start takes a second; C6 `after=0`, `left` above 0 |
| TS5 | threads are counted only when `reaper` collects them, not from their end | `refused=1`: while `reaper` stands still, nothing is counted |

**Not gated:** the pending `SIGKILL` in D3. Without it a killed program would only end up to 1 s later.

## 4. Limits

- Living threads and processes, and ended children that their parent never asks for, still fill the table at about 460, less what ended threads hold. The limits per group of C3.2 (DDR-1225 P5a) cover that for groups that have one.
- A process whose parent has ended goes to `init`. It is counted once `init` has collected it. So a chain of forks in which nobody waits is held back only by how fast `init` collects.
- `SYS_SPAWN_AGENT` and `SYS_SPAWN_TASK` do not wait. They need a capability or the sovereign shell, and each of them loads a program first.
- Threads that end can be freed no faster than 64 per pass. Measured here that is 16 to 64 per tick, 1,600 to 6,400 in a second.
- QEMU (TCG, 4 CPUs) only, not verified on real hardware.

## 5. Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened. No change to V1 scope or checklist order. No change to what a program is allowed to do: a start that would have succeeded still succeeds, perhaps later.
