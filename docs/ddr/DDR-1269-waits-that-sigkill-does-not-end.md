# DDR-1269: waits that SIGKILL does not end

Status: built (branch `fix-kill-waits`). Ref: DDR-837 (checkpoint and resume), DDR-1090 (SIGKILL in `yield`), DDR-1181 (threads, `wait4`), DDR-1206 (signals in a wait), DDR-1264 (the fuzzer).

## 1. The defects

SIGKILL ends a thread at two places: on the way back to the program, and in `yield`. A thread that sleeps or waits in the kernel has to look for the signal itself, and has to be woken to do so. The waits on a futex, in `nanosleep` and for a file lock do both. Four others do not:

| Wait | What happens to a killed thread |
|---|---|
| `wait4` with a child that lives on | Sleeps until a child of its process ends, maybe for ever. |
| A process frozen by `SYS_CHECKPOINT_AGENT` | Sleeps until somebody resumes it. Its memory is never given back. |
| `sock_read` with a timeout | Waits for data until the timeout that the program chose, up to 49 days. |
| `dns_resolve` | Waits up to 5 s. |

An agent may use `sock_read`. So an agent can put off the operator's kill switch (`SYS_KILL_AGENT`) for as long as it likes.

**The first line has a second effect.** When a program of several threads ends, the kernel sends SIGKILL to the other threads, and the process is over once the last of them has ended. If one of them sleeps in `wait4`, the process never ends, and its parent waits for it in vain.

**Found by** the system-call fuzzer: "a child cannot be killed: in sock_read" (seen once) and "pages are not given back" after `fork(); checkpoint_agent(child)` (repeated). `wait4` was found by reading every sleep in the kernel after that.

**A third defect, by reading, in the same lines:** a frozen thread checks the flag and goes to sleep without a lock. If another processor resumes it between the two, the wake-up is lost and the thread sleeps for good.

## 2. Change

- `sig_raise` wakes a thread that sleeps in `wait4` or frozen. Both sleep under the scheduler's lock, and every sender of a signal to another thread holds that lock, so no wake-up is lost.
- `sched_wait_child` ends its sleep with `-EINTR` when a signal is waiting that ends the thread (SIGKILL, or one whose default action is to end it). It looks for an ended child first, as before.
- The sleep of a frozen thread moves into `sched_frozen_wait()` under the scheduler's lock; that closes the gap in the resume. A frozen thread that gets SIGKILL ends there. Other signals wait until it is resumed.
- `sock_read` and `dns_resolve` return `-EINTR` in the same case.

**Limit:** a signal with a handler does not interrupt these waits; the handler runs when the wait is over. POSIX wants `-EINTR` from `waitpid` there. This is left as it is: the programs of the system do not rely on it, and a change could break one that does not expect `-EINTR`.

## 3. Gate

New gate `smoke-killwait`, `user/killwait.c`, one processor. "Ended" means within 2 s of the kill.

| Arm | Test |
|---|---|
| W | A child waits in `wait4` for a grandchild that sleeps. Killed, it ends, and the grandchild is still alive. The exit status must be that of a killed program: if the wait had ended by itself, the child would have left with 0. |
| G | A child of two threads: one waits in `wait4` in the same way, the other calls `exit`. The child ends. |
| F | A frozen child (its counter stands still) ends when it is killed. |
| R | A frozen child runs on when it is resumed, and not before, although it was sent SIGCHLD meanwhile. |
| S | The program itself reads, with a timeout of 60 s, from a connection to an address that nobody has. Its child kills it; it ends. |
| D | The same with `dns_resolve` and a name server that nobody has (without the kill 5 s). |

| Mutant | Change | Expected red on |
|---|---|---|
| KW1 | `sig_raise` does not wake `wait4` | W, G |
| KW2 | `sched_wait_child` does not look for the signal | W, G |
| KW3 | `sig_raise` does not wake a frozen thread | F |
| KW4 | a killed frozen thread is not ended | F |
| KW5 | `sock_read` does not look | S |
| KW6 | `dns_resolve` does not look | D |
| KW7 | any signal ends the sleep of a frozen thread | R |

**Not gated:** the lost wake-up in the resume. It needs two processors in a window of a few instructions.
