# DDR-1227: `SIGKILL` ends a process that is inside its own signal handler

Status: **design, then the code in the same PR.** Found while designing DDR-1225 §12 (a group in debt must still be killable). Issue #45 block C3.2 needs it before P5a.
QEMU (TCG) only. Not verified on real hardware.

## 1. The defect

`signal_deliver` (`kernel/proc/signal.c`) acts on a pending signal. It runs on the timer's way back to ring 3 and on a system call's exit. While a handler of the thread runs (`sig_active`), it returns before it looks at what is pending.

For an ordinary signal that is right: a thread has one saved frame, and a second handler would overwrite it. For `SIGKILL` it means the kill waits until the handler ends. A handler that never ends makes the process unkillable.

Two forms:

- `SIGKILL` arrives while a handler runs.
- `SIGKILL` and a signal with a lower number (1 to 8) and a handler are both pending. The lowest number goes first, so the handler starts, and the kill waits for it.

Every sender of `SIGKILL` only sets the bit and relies on this function:

| Sender | What a process in its handler escapes |
|---|---|
| `SYS_KILL`, `SYS_KILL_AGENT` | the kill, the sovereign's kill switch for an agent included |
| `sched_rollback_pid` (DDR-1171) | the rollback of a rejected action: it runs when the task ends, and the task does not end |
| `sched_exit_common` | the end of its own process: a thread that stays in its handler keeps the process alive after another thread has ended it, so the parent waits for good |
| `swap_prefault_locked`, `swap_in_all_locked` (DDR-1190) | the end after a page that cannot be read back |

`yield()` is the one other place that acts on `SIGKILL` (DDR-1090), so a handler that waits on a pipe or the console is killed. One that spins, or sleeps in `nanosleep`, is not. The sleeping one gets worse: the pending kill ends every `nanosleep` at once with `-EINTR`, so a loop around it becomes a spin.

A task with a CPU time budget is still stopped by it: that check comes first.

## 2. Evidence

Arms G and H of §4, added to the test program alone, on the unfixed kernel of `d15725dc` (local, QEMU):

```
PRADYOS_SIGSEM_G spin=0 sleep=0
PRADYOS_SIGSEM_H nest=0 after=1
```

G: neither child was gone 10 s after its `SIGKILL`.

## 3. Decision

**D1.** `signal_deliver` looks for `SIGKILL` first, before `sig_active` and before any lower number. It ends the process as it does today (`sched_exit(-1)`).

This is safe because it is the same place in which `SIGKILL` is acted on today when no handler runs: on the way back to ring 3, where the thread holds nothing in the kernel. `sig_active` describes only the thread's own saved frame, which goes with it.

**D2.** Everything else still waits for the handler. `signal_fatal_pending` (`SIGTERM` or `SIGPIPE` with no handler) keeps answering 0 inside one (DDR-1206 Amendment 1).

Not changed: the time budget before it, `yield()`, who may send a signal, and that `SIGKILL` can be neither caught nor masked.

## 4. Gate: arms G and H in `smoke-sigsem`

| Arm | Shows | Expected line |
|---|---|---|
| G | a child is inside its handler (it has said so through a pipe) and still alive 1 s later. After `SIGKILL` it can be reaped within 10 s. Once with a handler that spins in ring 3, which only the timer sees, and once with one that sleeps in a loop, which is seen on a system call's exit | `spin=1 sleep=1` |
| H | `SIGUSR2`, with a handler, is raised inside `SIGUSR1`'s handler, which then stays for a second, partly in ring 3. The second handler has not run when the first ends, and runs after it | `nest=0 after=1` |

| Mutant | Change | Red on |
|---|---|---|
| KH1 | `sig_active` is looked at first, as today | G `spin=0 sleep=0` |
| KH2 | `sig_active` is not looked at | H `nest=1` |

**Vacuity.** G fails on the unfixed kernel (§2). H passes on it by design: it guards against a fix that goes too far, and KH2 shows that it can fail.

**Not gated:** each sender in §1 by itself (all of them end in the one function that G tests), and the second form of the defect (the same check settles it).

## 5. Size and stop-list check

A few bytes of code. No key, trust root, boot loader, KASLR, workflow or merge setting. No assertion is loosened; one gate gets two more.
