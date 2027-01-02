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

By reading, the same holds for `mmap` with `MAP_HUGETLB` and with `MAP_FIXED` over old pages, `mprotect`, `execve` of a large program (it frees the old memory, and it fills the new one: see section 4). A `read` of a file is not among them: it waits for the disk again and again, and the others run meanwhile (measured: 24 ms at most in 0.8 MB). Shared memory objects end at 1 MiB and a file write at its budget of 1 MiB; those are left alone.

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

- **A killed caller** stops `mmap` early. `mmap` gives back what it had mapped.
- **Nobody sees a half-done call** that could not see one before: a program's other threads on other processors could always look at the page tables in the middle. Everything that changes them waits for the lock.
- **`mmap` of more pages than memory and swap together have** is refused at once with `-ENOMEM`, before the first page. It could never succeed, because every page is filled at once.

## 3. Gate

New gate `smoke-longcall`, one processor, 512 MB (the new setting `QEMU_MEM` of `boot_test.sh`; the other gates boot 128 MB). `user/longcall.c` starts a watcher that sleeps 10 ms again and again and keeps the longest time between two of its wake-ups. While a call holds the processor the watcher cannot wake, so this time is at least as long as the call held on.

Limit: 50 ms. Each call is tried up to four times and the best try counts: a call that holds on does so every time, a stall of the host does not come back in every try.

**The first version of this gate proved nothing.** It counted the watcher's wake-ups during the call. But after a long call the scheduler lets everybody else catch up first, and the watcher woke many times before the program read the count. Mutants LC2 and LC3 stayed green, which showed it.

| Arm | Call |
|---|---|
| L1 | `mmap` of 384 MB |
| L2, L2W | `mprotect` of it, to read-only and back |
| L3 | `fork` with it |
| L4 | `munmap` of it |
| L9 | `wait4` for a child that has ended and had 384 MB of its own |
| L5 | `mmap` of 384 MB in huge pages |
| L7 | a child killed in the middle of an `mmap` ends, and its pages come back |
| L8 | `mmap` of 1 GB, in small and in huge pages, is refused in less than 300 ms |

**Measured** (QEMU, one processor, 512 MB), longest time without a wake-up in the best try:

| Arm | L1 | L2 | L2W | L3 | L4 | L9 | L5 |
|---|---|---|---|---|---|---|---|
| without the repair, ms | 298 | 88 | 114 | 97 | 836 | 424 | 115 |
| with it, ms | 29 | 22 | 28 | 26 | 26 | 33 | 27 |

| Mutant | Change | Expected red on |
|---|---|---|
| LC1 | `mmap` does not give up the processor | L1, L7 |
| LC2 | `vmm_protect_range` does not | L2 |
| LC3 | `fork` does not | L3 |
| LC4 | `vmm_unmap_range_flush` does not | L4 |
| LC5 | `mmap_huge` does not | L5 |
| LC7 | `mmap` goes on although the caller was killed | L7 |
| LC8 | no early refusal | L8 |
| LC9 | `sched_breathe` opens no window for interrupts | none: it stayed green, see below |
| LC10 | `free_subtree` does not give up the processor | L9 |

**Not gated:** the window for interrupts in `sched_breathe`. LC9 passed the gate. The likely reason, read from the code and not measured: another thread is always ready here, the idle loop of the first processor at least, and it runs with interrupts on, so the switch to it lets the timer in. The `sti` counts only when the caller is the one ready thread. It stays, because `yield()` does the same for the same reason (DDR-981).

**Not gated:** the reload of CR3. It matters only when a thread moves to another processor in the middle of such a call and a second thread of the same program had run there. A test for it would be a matter of luck. The part of `execve` that frees the old memory has no arm of its own: it uses the function that L9 tests.

## 4. Amendment 1: the program loader

The first version missed a loop. `execve` maps every page of the new program before it starts, the ones filled with zeroes included (`elf_map_loads`, `kernel/exec/elf.c`). A program file says how much zeroed memory it wants, and a file of 192 bytes can ask for gigabytes. Found by reading the loader for the fuzzer's next target, then measured with the new arms on the unrepaired loader (QEMU, one processor, 512 MB):

| Call | Result |
|---|---|
| `execve` of a program that wants 384 MB | nobody else ran for 288 ms in the best of four tries |
| `execve` of a program that wants 1 GB | refused (`-ENOEXEC`), after 5.7 s |

Change:

- `elf_map_loads` calls `sched_breathe` between two pages. If the caller was killed, it stops with `ELF_E_NOMEM`; the caller of `elf_map_loads` frees what was mapped, as after any other failure. The new address space belongs to nobody yet, and the buffers belong to this one call (DDR-1229), so nothing else can see them meanwhile.
- A program whose segments have more pages than memory and swap together is refused before its address space is made. `execve` answers `-ENOEXEC`, as it did before, only at once.
- Programs that the kernel starts itself are loaded by kernel threads; `sched_breathe` does nothing there.

| Arm | Call |
|---|---|
| L10 | a child starts a program that wants 384 MB of zeroed memory; the program runs and ends with 7 |
| L11 | `execve` of a program that wants 1 GB is refused in less than 300 ms |

**Measured after the repair:** L10 24 ms instead of 288 ms, L11 1 ms instead of 5.7 s.

| Mutant | Change | Expected red on |
|---|---|---|
| LC11 | `elf_map_loads` does not give up the processor | L10 |
| LC12 | no early refusal in the loader | L11 |

**Not gated:** a kill in the middle of `execve`.

## 5. Amendment 2: the relocations of a program

Before `execve` maps a position-independent program it checks every relocation (`elf_dyn_rela`), and for each one it goes through the program's segments until it finds the one that holds the target. A file of 256 KiB, the largest that `execve` takes, has room for 5,550 relocations and 2,300 segments. That makes 12.8 million steps with interrupts off. Any program can write such a file and start it.

Found by reading the loader for the fuzzer's target. Measured with the new arm on the unrepaired loader (QEMU, one processor, 512 MB): nobody else ran for 369 ms in the best of four tries.

Change: the loop calls `sched_breathe` before every 16th relocation. If the caller was killed it returns `ELF_E_NOMEM`. Nothing has been taken at that point.

| Arm | Call |
|---|---|
| L12 | a child starts a program with 5,550 relocations, all for the last of 2,300 segments; the program runs and ends with 7 |

**Measured after the repair:** 31 ms.

| Mutant | Change | Expected red on |
|---|---|---|
| LC13 | `elf_dyn_rela` does not give up the processor | L12 |

The gate may take 200 seconds now instead of 150. A red arm is tried four times, and each try has become longer. The limit for an arm stays at 50 ms.
