# DDR-1265: a long write to the console gives up the processor

Status: built. Local results in section 3; the CI results are in the pull request. Ref: DDR-981 (`yield` opens an interrupt window), DDR-1090 (SIGKILL is honoured in `yield`), DDR-1174 (`EINTR`), DDR-1264 (the fuzzer that found it).

## 1. The defect

`write` to the console (`fd_write_user`, `kernel/syscall/sys_io.c`) copies and prints 256 bytes at a time until the whole length is out, all inside one system call. A system call runs with interrupts off (`SFMASK` clears IF, and nothing sets it again). So for as long as the serial port needs:

- the processor takes no timer interrupt: no other program on it runs, and on the boot processor the system's clock (`g_ticks`) stands still;
- it takes no interrupt from a disk or the network card;
- the writer cannot be killed.

Every program may write to its console, no right is needed.

**Seen.** The fuzzer's first search over all system calls reported "no answer". Played alone on a fresh machine with one processor, this program of an ordinary user did it again:

```
mmap(0, 0x4000000, 3, 0x22, -1, 0)
write(1, <that>, 0x4000000)
```

The machine gave no answer for the 30 s that the fuzzer waits. 16 MB had come out by then.

On real hardware it would be worse: a serial port at 115200 baud sends about 11 KB a second, so 1 MB would take about 90 s. That is arithmetic, not a measurement.

## 2. Change

Between two pieces the writer looks at the clock (`ktime_mono_ns`, which does not need the timer interrupt). When it has written for 10 ms, one tick, it calls `yield()`. That opens the interrupt window, lets others run, and ends the process if it has been killed (DDR-1090). After that, if a signal with a handler waits, `write` returns the number of bytes written so far, as a pipe write does (DDR-1174).

- **Why not after every piece:** beside a program that computes, each `yield` costs up to its whole slice of 20 ms, so a listing would come out at 256 bytes per 20 ms.
- **What stays:** a piece of 256 bytes is still printed as one, with interrupts off. That is about 22 ms on a real port at 115200 baud (arithmetic). Lines of up to 256 bytes still come out whole.
- **`writev`** longer than 256 bytes goes through the same function. io_uring writes at most 256 bytes per entry and needs no change.
- Nothing is held over the `yield`: the piece is on the thread's own stack, the console's lock is taken and given back inside `kwrite`.

## 3. Gate

New gate `smoke-conwrite`, one processor. `user/conwritetest.c` starts a child that writes 4 MiB to the console and notes in shared memory when `write` came back.

| Arm | What runs | Expected |
|---|---|---|
| W1 | the parent sleeps 50 ms while the child writes | it is awake again before the child's `write` is back: `back=0` |
| W2 | then it kills the child | the child ends inside its `write`: `back=0 status=-1` |
| W3 | a second child with a handler for SIGUSR1 gets that signal during its `write` | the handler ran once, and `write` returned a part, in whole pieces: `short=1 runs=1 status=7` |

No arm measures time. At the speed seen in the fuzzer's machine 4 MiB take more than 5 s, against the 50 ms the parent sleeps.

Expected on the old code: the parent does not run before the child has written everything, so W1 `back=1`, W2 `back=1 status=7`, W3 `short=0`.

| Mutant | Change | Must fail |
|---|---|---|
| CO1 | no `yield` | W1 (and W2, W3, which need it) |
| CO2 | a waiting signal does not end the write | W3 |
| CO3 | a write ended by a signal returns `-EINTR`, not what it has written | W3 |

**Local results.** Green in 19 s. CO1 is the old behaviour and shows what was expected of it: `back=1`, `back=1 status=7`, `short=0 runs=0`. The gate stops at another line first: the kernel's own disk test, which was running beside it, missed the deadline for its workers (`[smp] blk integrity FAIL workers-late`), because nothing else ran on that processor. CO2 and CO3 are red on W3 only (`short=0 runs=1`).

## 4. Limits

- Several programs that write at the same time still share one port: the console stays as slow as it is.
- Other system calls that work for a long time without giving up the processor may exist. The fuzzer goes on looking for them. `read` of a large file that is already in memory is a candidate, not measured.
- QEMU (TCG) only, not verified on real hardware.

## Amendment 1 (before code): signals that end a process, and signals that have to wait

From the review of #272. Three findings, all right.

**A1.1 A signal that ends the process.** After `yield` the loop looks only for a signal with a handler. `yield` itself ends the process only for SIGKILL. SIGTERM or SIGPIPE without a handler ends a process too, but only on the way out of the system call: after `kill <pid>` the writer prints all the rest first. Change: `write` also returns what it has written when `signal_fatal_pending` says so, and the process ends on the way out.

**A1.2 A signal that cannot be delivered yet.** While a handler runs, `signal_deliver` holds back everything but SIGKILL. `signal_interruptible` does not know that. So a handler that writes for more than 10 ms while another handled signal waits gets its `write` cut short at every turn, and a program that writes once loses the rest.

This is not special to the console. `signal_interruptible` is asked by every wait that a signal can end (a pipe, a console read, `poll`, `nanosleep`, futex, file locks), and each of them ends with `-EINTR` inside such a handler, although nothing can be delivered; when the handler tries again it ends at once again. `signal_fatal_pending` had the same fault and was repaired in DDR-1206 Amendment 1 with this argument. Change, in the one place: `signal_interruptible` says 0 while a handler runs. SIGKILL is asked for separately in all of them and is not touched.

**A1.3 W2 could not tell.** It waits for the killed child without a limit. A kernel that ends the child only when everything is printed shows the same `back=0 status=-1`. Change: the parent asks 100 times, 10 ms apart, whether the child has ended. The rest of the 4 MiB takes longer than that; the mutants CO4 and CO5 show it.

| Arm | What runs | Expected |
|---|---|---|
| W2 | as before, and the child has ended within the 100 questions | `back=0 soon=1 status=-1` |
| W4 | a child without a handler gets SIGTERM during its `write` | `back=0 soon=1 status=-1` |
| W5 | a child's handler for SIGUSR1 sends itself SIGUSR2, which has a handler too, and then writes 512 KiB | that `write` returns all of it, the second handler runs only after the first: `whole=1 inside=0 runs=1 status=7` |

| Mutant | Change | Must fail |
|---|---|---|
| CO4 | SIGKILL is kept from `yield` in this loop, so it acts on the way out | W2 |
| CO5 | the loop does not ask `signal_fatal_pending` | W4 |
| CO6 | `signal_interruptible` does not look whether a handler runs (the old code) | W5 |

CO1 to CO3 are built again on the new code.

**Local results.** The gate is green in 22 s. CO4 is red on W2 only (`back=0 soon=0 status=-1`): the arm as it was would have passed it. CO5 is red on W4 only (`soon=0`), CO6 on W5 only. So the rest of the 4 MiB takes longer than the 100 questions.

**Seen while testing, not changed.** `sigreturn` goes straight back to the program. A signal that waited for the handler's end is delivered at the program's next system call or timer tick, at most 10 ms later, not at once. W5's child makes one more call for that reason.
