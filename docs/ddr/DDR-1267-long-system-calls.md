# DDR-1267: system calls whose length a program chooses give up the processor

Status: built, gate `smoke-longcall`. Ref: DDR-981 (`yield` opens an interrupt window), DDR-1090 (SIGKILL in `yield`), DDR-1177 (TLB shootdown), DDR-1181 (the mm lock), DDR-1265 (the same defect in a console write), DDR-1264 (the fuzzer that found it).

## 1. The defect

A system call runs with interrupts off from its first instruction to its last. Some of them do an amount of work that the calling program chooses. While such a call runs, its processor takes no timer, disk or network interrupt, runs nobody else, and the caller cannot be killed. On the boot processor the system's clock stands still as well.

DDR-1265 repaired the write to the console. The search over all system calls then reported "no answer" again, and this line alone did it, on one processor with 512 MB:

```
mmap(0, 0x40000000, 2, 0x22, -1, 0)
```

**Measured** in the default kernel (QEMU, one processor, 512 MB, one call each, by an ordinary program):

| Call | 64 MB | 128 MB | 256 MB | 1 GB |
|---|---|---|---|---|
| `mmap`, anonymous | 63 ms | 880 ms | 1,198 ms | 12,400 ms, then `-ENOMEM` |
| `munmap` | 157 ms | 272 ms | 841 ms | |
| `fork` | 221 ms | 32 ms | 79 ms | |
| `wait4` for the child, which had ended | 5 ms | 336 ms | 934 ms | |

The numbers differ from run to run (the first rows contain the host's own first touch of the memory), but not the shape: no limit but the size asked for. They are emulator times; on a real computer the same calls are faster by some factor and hold the processor just the same.

By reading, the same holds for `mmap` with `MAP_HUGETLB` and with `MAP_FIXED` over old pages, `mprotect`, `execve` of a large program (it frees the old memory), and `read` of a long piece of a file that is in memory. Shared memory objects end at 1 MiB and a file write at its budget of 1 MiB; those are left alone.

The memory of a process that ended is freed by its parent, inside `wait4`. So a program can also slow down its parent this way. A process without a parent is taken down by a kernel thread, which runs with interrupts on.

## 2. Change

`int sched_breathe(uint64_t *since)` (`kernel/proc/sched.c`): if the calling program's thread has worked for 10 ms since `*since`, it opens the interrupt window and lets others run, as `yield` does, and starts a new turn. It answers 1 if the thread has been killed meanwhile, so that the caller can stop early.

Three differences from `yield`:

1. **It never ends the thread.** These calls hold the lock of the address space. The killed thread has to give the lock back first; it ends when the system call returns.
2. **It loads CR3 again afterwards.** The thread may come back on another processor. That one may hold old translations of the same address space, from another thread of the program, and the scheduler does not reload CR3 between two threads that share it. `tlb_shoot` at the end of these calls tells every processor but its own. With the reload its own has nothing old either.
3. It does nothing for kernel threads, which have interrupts on.

Where it is called, always between two whole steps, never with a spinlock held:

| Where | Between |
|---|---|
| `sys_mmap_locked`, `fixed_replace`, `mmap_huge` | two pages (two blocks of 2 MiB) |
| `vmm_unmap_range_flush` | two pages, in both passes; frames are freed only after the shootdown, as before |
| `vmm_protect_range` | two pages, in every pass |
| `vmm_fork_address_space_cow` | two page tables of 512 entries |
| `free_subtree` (`wait4`, `execve`) | two page tables |
| `vfs_fd_read_locked` | two pieces of 256 bytes |

- **A killed caller** stops `mmap` and `read` early. `mmap` gives back what it had mapped.
- **Nobody sees a half-done call** that could not see one before: a program's other threads on other processors could always look at the page tables in the middle. Everything that changes them waits for the lock.
- **`mmap` of more pages than memory and swap together have** is refused at once with `-ENOMEM`, before the first page. It could never succeed, because every page is filled at once.

## 3. Gate

New gate `smoke-longcall`, one processor, 512 MB (the new setting `QEMU_MEM` of `boot_test.sh`; the other gates boot 128 MB). `user/longcall.c` starts a watcher that sleeps 10 ms again and again and counts its wake-ups in shared memory. The main program makes one long call and compares the count before and after with the call's length.

While a call holds the processor the watcher cannot wake, whatever the call's length. Right after the call it can wake once, before the program reads the count. So a count of 2 or more in one call means that the call gave up the processor. To be sure that it did so all the way, the gate asks for one wake-up per 200 ms of the call, and at least two. A call shorter than 60 ms is too short to judge and passes; the line shows the time, so that this is not hidden.

| Arm | Call |
|---|---|
| L1 | `mmap` of 192 MB |
| L2 | `mprotect` of it |
| L3 | `fork` with it |
| L4 | `munmap` of it |
| L9 | `wait4` for a child that has ended and had 192 MB of its own |
| L5 | `mmap` of 128 MB in huge pages |
| L6 | `read` of a file of 0.8 MB that is in memory (the C library); L6R: all of it arrives |
| L7 | a child killed in the middle of an `mmap` ends, and its pages come back |
| L8 | `mmap` of 1 GB, in small and in huge pages, is refused in less than 300 ms |

**Measured** in one boot of the repaired kernel (QEMU, one processor, 512 MB), while the rest of the system was starting beside it. The times contain the turns of the others, so they are longer than in section 1.

| Arm | L1 | L2 | L2, back to writable | L3 | L4 | L9 | L5 | L6 | L8 |
|---|---|---|---|---|---|---|---|---|---|
| ms | 1,042 | 504 | 495 | 183 | 3,003 | 1,545 | 231 | 828 | 0 |
| wake-ups | 60 | 30 | 33 | 10 | 241 | 135 | 19 | 77 | |

| Mutant | Change | Expected red on |
|---|---|---|
| LC1 | `mmap` does not give up the processor | L1 |
| LC2 | `vmm_protect_range` does not | L2 |
| LC3 | `fork` does not | L3 |
| LC4 | `vmm_unmap_range_flush` does not | L4 |
| LC5 | `mmap_huge` does not | L5 |
| LC6 | the file read does not | L6 |
| LC7 | `mmap` goes on although the caller was killed | L7 |
| LC8 | no early refusal | L8 |
| LC9 | `sched_breathe` opens no window for interrupts | L1 |
| LC10 | `free_subtree` does not give up the processor | L9 |

**Not gated:** the reload of CR3. It matters only when a thread moves to another processor in the middle of such a call and a second thread of the same program had run there. A test for it would be a matter of luck. `execve` has no arm of its own: it frees the old memory with the function that L9 tests, and the program that could measure it is the one that is gone.
