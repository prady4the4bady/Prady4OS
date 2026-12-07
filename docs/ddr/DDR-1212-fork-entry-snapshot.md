# DDR-1212: fork reads its entry registers from the thread, not the CPU

Status: accepted (2026-12-06). Scope: `kernel/syscall/syscall.c`,
`kernel/syscall/sys_fork.c`, `kernel/proc/sched.c`, `kernel/proc/sched.h`;
gate arm FS in `user/memtest.c` (`smoke-mempressure`). Raised by CodeRabbit
on #181 (comment 4814651683), against C2.1 P3 (DDR-1190 Amendment 4).

## 1. The failing artefact

Local run, QEMU (TCG), `make smoke-mempressure` on the #181 tree (head
`15a5017` plus the new arm FS, no fix), log kept as
`build/gatelogs/fs_unfixed_1.log` in that worktree:

```
[trap] user #PF page fault pid=104 name=MEM rip=0x0000008000000216 err=0x0000000000000006 cr2=0x0000008FF685BF18 bytes@rip=4F 53 5F 4D 45 4D 5F 4D 20 73 74 61 6C 65 3D 00
PRADYOS_MEM_FS evict=0 reaped=1 status=-1 spin=1 parent=1
```

- pid 104 is arm FS's forked child. It never printed `PRADYOS_MEM_FS child
  ok=`; it faulted instead.
- The bytes at its RIP are ASCII: `OS_MEM_M stale=`, part of a string in
  memtest's read-only data. The child was started at an address that is not
  the parent's return point.
- Every other arm passed in the same run (G 901/256, G0 eperm=1, J
  floor_ok=1), so the image and the store were sound.

## 2. Mechanism

- `syscall_entry.asm` writes the user's RSP, RIP, RFLAGS and callee-saved
  registers into the CPU's percpu slots (`PC_U_*`, cap-4). Only RSP, RIP and
  RFLAGS are also pushed on the kernel stack; RBX, RBP and R12–R15 exist only
  in the slots.
- `sys_fork` hands those slots to `sched_create_user_clone`, which builds the
  child's frame from `this_cpu()->u_*`.
- Before it gets there, `sys_fork` can sleep:
  - `mm_lock(parent)` is a kmutex (DDR-1181 §3.3);
  - `swap_in_all_locked` reads every swapped-out page back, and on the disk
    store each read sleeps in `blk_read` (`sched_block_timeout`,
    `kernel/drivers/blk/virtio_blk.c`) (DDR-1190 A1.6).
- While it sleeps, any thread that enters a syscall on that CPU rewrites the
  slots. If the parent wakes on another CPU, it reads that CPU's slots. The
  child then starts with another thread's RIP, RSP and registers.
- The `cli` at the top of `sched_create_user_clone` was the old guard for
  the snapshot ("the snapshot must be read on the CPU that took the
  syscall"). It comes after the sleeps, so it cannot protect the snapshot.
  It still has a job: it keeps the child BLOCKED-created until its frame is
  built (cap-2a D3, the comment in `sched_create_user_clone`). It stays.
- Syscalls run with IF clear (SFMASK), so a timer cannot open the window; only
  a voluntary sleep can. That is why arm P (DDR-1190 A1.6) never saw it: in
  `smoke-swapent` the swap store is RAM, swap-in is a copy, and fork never
  sleeps.
- C2.1 P3 (DDR-1190 A4.10) adds one more sleep before the handler:
  `swap_wset_repay` may wait for the mm lock and for swap I/O. A4.10 said it
  "holds nothing" there; the percpu snapshot is the thing it holds.

## 3. Decision

The snapshot fork needs is copied into the thread before anything can sleep,
and fork reads the copy.

1. `struct usnap` (`sched.h`): `rsp, rip, rflags, rbx, rbp, r12–r15`.
   `struct tcb` gains `struct usnap fork_snap`, after `psi_yld`, so no offset
   used from assembly (`TCB_SIG_*`) moves. `sched_create_state` zeroes it
   (rule 11: `kmalloc` does not zero).
2. `syscall_dispatch`, right after `gs_discipline_check` (the first point
   where `current_thread` may be dereferenced), calls
   `sched_fork_snap_take(current_thread)` when `num == SYS_FORK`. IF is
   still clear there and nothing before it waits, so the slots are still this
   thread's. Every other syscall pays one compare.
3. `sched_create_user_clone(parent, child_cr3, const struct usnap *snap)`
   builds the child's frame from `snap`. `sys_fork` passes
   `&parent->fork_snap`. Nothing reads `this_cpu()->u_*` after a possible
   sleep any more; `sys_fork` was the only reader.

### Rejected

- **Skip the repayment for `SYS_FORK`.** Removes only P3's new sleep; the two
  older ones (mm lock, swap-in) stay, and the artefact above comes from the
  swap-in one.
- **Take the snapshot for every syscall.** Nine stores on every entry for one
  consumer.
- **Rebuild the child's frame from the kernel stack.** RBX, RBP and R12–R15
  are not on it; the entry stub would have to push them for every syscall.

## 4. Gate

**Arm FS** (`user/memtest.c`, `smoke-mempressure`: disk store, `-smp 2`),
after G0:

- One spinner per CPU (`SYS_SCHED_CPU` pin) calls `SYS_YIELD` until MAIN
  raises a shared flag.
- MAIN fills 8 pages with a pattern, evicts them to the disk store
  (`SP_EVICT`), and forks. The fork's swap-in pre-pass sleeps in `blk_read`
  for each page, while the spinners' entries rewrite both CPUs' slots.
- The child checks a stack canary and the 8 pages, and prints
  `PRADYOS_MEM_FS child ok=1`. MAIN polls with `WNOHANG` for about 30 s
  (3000 naps of 10 ms; relative sleeps, not a wall-clock bound), then sends
  `SIGKILL` and waits for the child with a blocking `wait4`. Only the QEMU
  runner's own timeout (720 s for `smoke-mempressure`) bounds the whole
  gate. MAIN prints
  `PRADYOS_MEM_FS evict=0 reaped=1 status=0 spin=1 parent=1`.
- What `spin=1` shows, and what it does not: both spinners exited with
  status 0. A spinner also exits after 20,000,000 yields with MAIN's flag
  unset, and it does not check that its `SYS_SCHED_CPU` pin succeeded. So a
  green run does not by itself prove that both CPUs' slots were rewritten
  during the fork. Two things support the arm's sensitivity, without proving
  overlap on both CPUs in any given green run: the pre-fork setup (two
  spawns, 8 page fills, 8 evictions) is far shorter than 20,000,000 yields
  under TCG, so the spinners are normally still running at the fork; and
  mutant F1 (a late take after the sleeps) turned FS red in CI in the runs
  recorded, which shows the arm detects a late snapshot when an overlap
  occurs. Neither shows which CPUs' slots were rewritten in a passing run.
- Both lines are in `MEM_SENT`.

**Vacuity.** The arm fails on the unfixed tree (section 1). A first version
in `smoke-swapent` (RAM store) passed on the unfixed tree and was dropped.

**Mutant F1.** `sys_fork` calls `sched_fork_snap_take(parent)` again just
before `sched_create_user_clone`, after its sleeps, so the frame comes from
the per-CPU slots as they are then (the old `this_cpu()->u_*` read, in
effect; branch `mut/p3-F1`, f5b1cf0). Must be red on arm FS.

**Not gated.** A snapshot taken after the checkpoint loop or after the
repayment (still before the handler) passes FS, because FS's sleep is inside
`sys_fork`. That placement is wrong only when the checkpoint or the
repayment actually sleeps, and no gate makes either happen to a forking
thread: nothing parks one at a checkpoint, and the repayment needs the owed
mark (A4.10), which is timing-dependent. Recorded, not hidden; the code
comment at the take names the rule (before anything can wait).

## 5. Local evidence

QEMU (TCG), `make smoke-mempressure` on the fixed tree; logs
`build/gatelogs/fs_fixed_{1,2,3}.log` and `fs_mutF1.log` in that worktree.

| Run | FS | G | J | Result |
|---|---|---|---|---|
| fixed 1 | `child ok=1`, `reaped=1 status=0 spin=1 parent=1` | 901/256 | floor_ok=1 | pass |
| fixed 2 | same | 901/256 | floor_ok=1 | pass |
| fixed 3 | same | 901/256 | floor_ok=1 | pass |
| F1 | no `child ok` line; child pid 104 `#GP` at `rip=0x...0668`; `status=-1` | 901/256 | floor_ok=1 | red on FS only |

- `kernel.bin` 1,794,520 B, zero warnings at `-Werror`; the hash changed
  (`57b0251e...` to `cd3fd1b3...`); the size did not, within the image's
  padding.
- `smoke-shell` passes on the fixed kernel.

## 6. Labels

QEMU (TCG) only, not verified on real hardware. Verified only when arm FS is
green in CI on the PR head and F1 is shown red in CI.
