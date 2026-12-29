# DDR-1261: The first processor looks for work after every interrupt

Status: built. Date: 2026-12-29. Needs: DDR-1188 A3 and A11 (one-shot timers), DDR-1160 (disk
requests sleep until the interrupt). Found by: arm T4 of the ARM gate (DDR-1260 P5).

## 1. The defect

When nothing is ready, a processor runs its idle thread, which halts until an interrupt.

- Processors 1 and up: `sched_ap_enter` runs the scheduler after every interrupt, looks at the
  queues again with interrupts off, and only then halts.
- Processor 0: `sched_demo` ends in `for (;;) hlt`. A device interrupt or a one-shot timer makes a
  thread ready, returns, and the processor halts again. Only the tick calls the scheduler, and only
  when the idle thread's slice of two ticks has run out.

DDR-1188 A11 made a one-shot switch threads at once, except on an idle processor, because "the idle
loop looks at the queue itself". That is true for processors 1 and up, not for processor 0.

On a machine with one processor every disk read by a thread that is alone therefore ends at a tick.

## 2. Measured

x86-64, QEMU (TCG), one processor, `ec252d7c` plus the measuring code of section 4, before any
other thread was started. The disk was limited to 1000 requests a second.

| | Total | Each | Without the defect |
|---|---|---|---|
| 300 reads of one sector | 5,918 ms | 19.7 ms (longest 20.3 ms) | about 1 ms |
| 50 sleeps of 1 ms, 50 one-shots armed | 1,003 ms | 20 ms | 1 to 2 ms |

20 ms is two ticks, the idle thread's slice.

With the change of section 3, same machine: 199 ms (longest read 3.0 ms) and 53 ms.

With a disk that answers at once the defect hides: the request is often done before the thread
sleeps.

## 3. The change

`sched_idle_first()` in `kernel/proc/sched.c`, called at the end of `sched_demo`:

1. `schedule()`;
2. interrupts off;
3. if `rq_has_ready()`: interrupts on, and again from 1;
4. otherwise `sti; hlt`. An interrupt that came after step 2 stays pending until the `hlt`, so no
   wake-up falls between the look and the halt.

It is the loop of `sched_ap_enter` without three things that processor 0 does not have: the mailbox
for jobs, stopping the tick, and the `idle` flag. Processor 0 still does not say that it is idle, and
no other processor sends it a wake-up (DDR-1014). A thread that another processor makes ready for
processor 0 alone waits for the tick, as before. That is a limit, not a part of this change.

The branch `c81-variants` has a function of this name for ARM and RISC-V. With the merge there will
be one for all.

Processor 0 now also takes waiting threads from other queues between two ticks. It could always do
that at a tick.

## 4. Gate

`smoke-idlewake`: one processor, probe `idlewake`, the FAT disk limited to 1000 requests a second
(`QEMU_FAT_IOPS`, new in the runner). The probe runs at the start of the file system thread, when
nothing else is ready.

| Arm | What | Wanted |
|---|---|---|
| W1 | 300 reads of one sector | no error, at most 1500 ms, and at least 150 ms: a disk that answers faster than that proves nothing |
| W2 | 50 sleeps of 1 ms by one-shot | 50 one-shots armed, at most 500 ms, at least 50 ms |

| Mutant | Change | Red on |
|---|---|---|
| IW1 | the old loop | W1 and W2 |
| IW2 | the gate does not slow the disk | W1 (too fast to prove anything) |

IW1 is red on both arms because both interrupts end in the same loop. The arms differ in who makes
the thread ready: the disk or the timer.

Not gated: step 2 and 3 (the look with interrupts off). Without them a wake-up is lost only when the
interrupt falls between two instructions, and then until the next tick.

## 5. Limits

- Times are the emulator's. This is a wait that is gone, not a speed claim for real hardware.
- With other threads running, a thread made ready by a disk interrupt still waits for the end of a
  slice, as before.
