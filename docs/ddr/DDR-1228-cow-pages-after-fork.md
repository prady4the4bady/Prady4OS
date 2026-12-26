# DDR-1228: pages that parent and child still share after `fork`

Status: **design, then the code in the same PR.** Found by `smoke-rgroup` arm G6 (DDR-1225 §12, C3.2 P5a): a `read` into a buffer allocated before a `fork` returned `-EFAULT`.
QEMU (TCG) only. Not verified on real hardware.

## 1. The defects

`fork` copies no memory. It leaves every writable private page read-only in both processes, with the mark `PTE_SW_COW`, and the first write to it makes a private copy. A store from ring 3 is handled by the page fault path (`kernel/idt.c`, `vmm_cow_fault`). Four other cases are not handled.

**1. A system call cannot write to such a page.** `copyout` first checks the range (`vmm_user_range_ok`), and that check refuses a page without the write bit. The call returns `-EFAULT` after its work is done. What a program sees:

- `read` from a pipe into a buffer that was not written since the `fork` fails, and the bytes are gone.
- A signal with `SA_SIGINFO` that arrives before the process has written to its stack page again ends the process: `signal_deliver` cannot write the information block.
- A thread whose `clear_tid` word is on such a page ends without clearing it. Whoever joins it waits for good (`sched_exit_common`).
- `SYS_THREAD_CREATE` refuses a stack on such a page (`-EINVAL`), and `SYS_IO_URING_ENTER` refuses such a ring.

There is a second form. The check passes, another thread of the process calls `fork`, and the copy then meets a page that has just become read-only. `uaccess_copy` returns `-EFAULT`.

**2. `mprotect(PROT_READ)` does not hold.** `vmm_protect_range` keeps the mark on the page, and the next store takes it for an ordinary shared page and makes a writable copy. `user/mprotecttest.c` describes this and works around it. DDR-1031 §3(b) called removing write from such a page "harmless and allowed"; it is allowed, but it had no effect.

**3. Another CPU keeps reading the old page.** `vmm_cow_fault` moves the process to a new frame and clears the translation on its own CPU only. A thread of the same process on another CPU goes on reading the old frame until its next context switch. So it misses writes that have already returned. The old frame can by then belong to the other process alone, or be free and in use elsewhere, so this can also show it memory of another process. DDR-1177 §3.5 decided that no shootdown is needed here, "RO -> RW upgrade". That is right only when the frame stays the same.

**4. Two threads that write to the same page at once end the process.** The first makes the copy. The second waited for the lock, finds the page already writable and without the mark, and `vmm_cow_fault` returns -1: the process is killed as if it had broken a protection.

All four are older than this DDR. Cases 1 and 2 need only `fork`; 3 and 4 also need threads (DDR-1181).

## 2. Evidence

The gate of §4, added to the unfixed kernel of `4c55dfc6` (local, QEMU, 4 CPUs):

```
PRADYOS_COW_R kid=-14 par=-14 got=0 keep=2 st=0 .
PRADYOS_COW_S ran=0 st=-1 .
PRADYOS_COW_T joined=0 st=0 .
PRADYOS_COW_C made=0 st=0 .
[trap] user #PF page fault pid=102 name=COWPAGES ... err=0x0000000000000007 ... — killing process
PRADYOS_COW_W both=0 st=-1 .
PRADYOS_COW_V stale=32 done=16 st=0 .
PRADYOS_COW_P rc=0 kread=-14 store=7 .
PRADYOS_COW_Q store=7 .
PRADYOS_COW_X text=-14 st=0 .
PRADYOS_COW_G bad=37529 enough=1 st=0 .
```

V: on all 32 pages the other CPU still read the old value after the write had returned.

## 3. Decision

**D1. The kernel makes the copy, as a store would.** `swap_user_range_ok_locked`, which every writer above goes through, checks the range as before. If the check fails and the caller wants to write, it walks the range, calls `vmm_cow_fault` for each page that carries the mark, stops at the first page that is really not writable, and checks again. Everything runs under the mm lock the caller already holds. `mm->rc_hold` is held for the walk, so that memory reclaim cannot evict one page of the range while the next is copied.

A range that is already writable costs nothing extra. `vmm_user_range_ok` itself stays a pure check that never allocates (ADR-022).

`copyout` repeats check and copy when the copy faults, at most 64 times. Each further round needs another `fork` between the two steps. A range that was unmapped is refused by the check and ends the loop at once.

**D2. A mark for "write was taken away".** The new software bit `PTE_SW_NOWRITE` (bit 56, ignored by the CPU) is set by `vmm_protect_range` on every page that carries `PTE_SW_COW`. `vmm_cow_fault` refuses such a page, so a store ends the process and a system call gets `-EFAULT`. `fork` passes the bit on to the child.

Dropping `PTE_SW_COW` instead would need no new bit, and a later `mprotect(PROT_READ|PROT_WRITE)` would then make the copy and succeed. It would also turn the pinned line `PRADYOS_MPROT_COW rc=-13` of `smoke-mprotect` into `rc=0`. An assertion is not changed for convenience, so it stays; see the limits.

**D3. The order in `vmm_cow_fault` when the frame changes.** This is the order `mprotect` already uses (DDR-1202):

1. copy the page and enter the new frame, still read-only;
2. clear the translation on every CPU that runs this address space (`tlb_shoot`);
3. give up the reference to the old frame;
4. set the write bit.

Read-only until step 2 is complete, because otherwise a third thread could already write to the new frame while another still reads the old one. When the frame stays the same, nothing changes and there is no shootdown.

**D4. A page that is already writable is not an error.** `vmm_cow_fault` returns 0 when it finds the page present, of the user, and writable. The store is then tried again. A fault that reports a reserved bit in the page's entry (error bit 3) no longer comes here: that entry is broken, and trying again would loop. It ends the process with the usual report.

Not changed: who may write where. A page that was never writable (program text, read-only data) carries no mark and is refused as before (arm X).

## 4. Gate: `smoke-cowpages` (4 CPUs)

`user/cowpagetest.c`, a program of the probe pack, so it adds nothing to `kernel.bin`. Each arm runs in a child of its own; `st` is that child's exit status.

| Arm | Shows | Expected |
|---|---|---|
| R | `read` from a pipe into a shared page, in the child and in the parent; neither sees the other's bytes | `kid=8 par=8 got=2 keep=2 st=0` |
| S | a signal with `SA_SIGINFO` is delivered right after `fork`, before anything writes to the stack | `ran=1 st=0` |
| T | the `clear_tid` word of a thread is on a shared page; the join returns | `joined=1 st=0` |
| C | the stack of a new thread is on a shared page | `made=1 st=0` |
| W | two threads on two CPUs write to the same page at once, 64 pages | `both=64 st=0` |
| V | a thread on another CPU reads the page all the time. Once a write has returned (a store on even pages, a `read` on odd ones), it never sees the old value | `stale=0 done=32 st=0` |
| P | after `mprotect(PROT_READ)`, a system call is refused and a store ends the process | `rc=0 kread=-14 store=-1` |
| Q | the same for a child forked after the `mprotect` | `store=-1` |
| X | `read` into the program's own code is refused | `text=-14 st=0` |
| G | one thread copies 4 KiB out of the kernel again and again while another calls `fork` in a loop, for at least 3 seconds | `bad=0 enough=1 st=0` |

`enough` means at least 100 successful copies and 100 forks. The arm goes on for up to 20 more seconds until it has them.

| Mutant | Change | Red on |
|---|---|---|
| CW1 | D1 without the walk | R, S, T, C, V `done`, G |
| CW3 | without D4 | W |
| CW4 | D3 without the shootdown | V `stale` |
| CW5 | `mprotect` does not set the bit | P, Q |
| CW6 | `fork` does not pass the bit on | Q |
| CW7 | the walk also makes pages without the mark writable | X |

**Vacuity.** Every arm except X fails on the unfixed kernel (§2). X guards against a fix that goes too far, and CW7 shows that it can fail.

**Not gated:**

- That `copyout` repeats. Mutant CW2 takes the repeat out and stays green: no copy was refused in 27,415 copies beside 678 forks, nor in 2,338 copies beside 1,120 forks from two threads that fork back to back (local, QEMU). The gap runs from the check, which gives up the mm lock, to the first access to the page: a few instructions with interrupts off, and no copy is longer than 4 KiB. A `fork` that waits for the lock is asleep, and by the time it runs, the copy is over. The repeat stays, because a hypervisor can stop a CPU inside that gap for any length of time.
- Steps 1 and 3 of D3. The time between them and a wrong order is a few instructions, and no arm could hit it reliably.
- `mm->rc_hold` during the walk. It needs memory pressure at the moment of a write.
- `SYS_IO_URING_ENTER` with a shared ring. It uses the same function as R.

## 5. Limits

- `mprotect` back to `PROT_READ|PROT_WRITE` on such a page is still refused with `-EACCES` (DDR-1031 §3(b)). Until now the page could be written all the same. Now the refusal is real, also after the other process has ended.
- `SYS_LEDGER`'s signature copy runs under a spinlock (`copyout_pinned`) and cannot repeat. It still returns `-EFAULT` if another thread of the caller forks at that moment. Only a sovereign process can call it, and it can call again.
- When no frame is free for the copy, a system call returns `-EFAULT`. A store ends the process in that case, as before.

## 6. Size and stop-list check

Two small functions grow and one is added. The test program is in the probe pack (`n=17`). No key, trust root, boot loader, KASLR, workflow or merge setting. No assertion is changed or loosened; one gate is added to shard 4.
