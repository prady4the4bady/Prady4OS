# DDR-1241 — NVMe completion by interrupt, and audio (C4.4)

Status: design (before code). QEMU (TCG) only, not verified on real hardware.

## 0. Scope

C4.4 is "NVMe completion IRQ" and "HDA audio and mixer", exit gate "nvme-irq, audio gates (names TBD)". It needs C1.4, which is merged.

| Phase | What | Gate |
|---|---|---|
| P1 | an NVMe request waits for the interrupt instead of spinning, and several threads can use the disk at once | `smoke-nvme-irq` |
| P2 | HDA audio output and mixer | section 5, written before its code |

## 1. What exists (on `32ec4025`)

[Certain] from `kernel/drivers/nvme/nvme.c`. DDR-774c made the interrupts arrive, but the handler only counts them, and `nvme_submit` still spins on the completion queue.

- **D1. No lock.** The queue tail, the queue head, the phase bit, the command number and the one PRP-list page are shared by every caller. Two threads on two CPUs write the same submission entry, and one overwrites the page list the other's command is about to use: the disk then reads or writes the wrong memory. On one CPU a kernel thread that is preempted between two steps does the same. Not seen in a failing run: no gate has two threads on this disk.
- **D2. Spinning.** A program that reads holds its CPU, with interrupts off, until the disk answers.
- **D3. Any completion counts as mine.** The driver takes the next completion without looking at its command number. After a timeout the late answer of the old request is taken as the answer of the next one, which then returns success with data that has not arrived.
- **D4. The disk writes into the caller's page.** After a timeout the caller frees that page while the disk may still write to it. DDR-1208 D1 fixed the same in virtio-blk.
- **D5. The largest transfer is not asked for.** The driver sends up to 2 MiB in one command; the controller states its limit (MDTS) and refuses more.

## 2. P1: the design

**Slots.** The I/O queue gets 8 slots. Each has a buffer of 32 KiB of its own and its own PRP list, filled once, since the buffer never moves. The command number is the slot's number. The memory (288 KiB) is taken only when there is an NVMe disk. If not all of it can be had, the driver goes on with the slots it got, at least one.

**One lock** over both I/O rings and all slots. Data is copied between the caller and the slot's buffer without the lock: the slot belongs to the caller then.

**A request:**
1. Take a free slot, or wait for one (below).
2. For a write, copy the data in.
3. Under the lock, write the submission entry, move the tail and ring the doorbell.
4. Sleep until the slot is marked done.
5. For a read, copy the data out. Give the slot back.

**The interrupt** takes the lock and walks the completion queue. Each entry names its slot; the slot gets the status, is marked done and its sleeper is woken. An entry that names a slot nobody waits for is counted and ignored.

**Waiting for a slot.** A waiter puts a note on a list, oldest first, and sleeps. Who gives a slot back hands it straight to the oldest waiter, so nobody can take it in between. After 5 s the waiter takes its note off and returns an error. The priorities of DDR-1219 P2 are not copied; they need eight slots to be full at once, and that record is about virtio-blk.

**A lost interrupt.** The sleep is cut into pieces of 1 s. After each, the waiter walks the completion queue itself. So one lost interrupt costs up to a second, not the request. When there is no MSI-X, the pieces are one tick, and the driver works without interrupts.

**Timeout.** After 5 s the request returns an error, as in virtio-blk. The slot is not given back: the disk may still use its buffer. It becomes free when the late completion comes. If none comes, the slot is lost until the next boot; with all of them lost the disk returns errors, and nothing hangs. Resetting the controller is not in V1.

**Before the scheduler can switch.** `nvme_init` runs in the boot thread, which must not sleep. Until it returns, waiting means walking the queue in a bounded loop. The admin queue stays polled for good: only `nvme_init` uses it.

**Size of a command.** The smaller of 32 KiB and the controller's limit. A larger request is split. This means more commands than before for a large read; no speed was measured.

**I/O pressure.** A thread waiting for a read counts as in virtio-blk (DDR-1188 A6). Not gated for NVMe.

## 3. P1: the gate

`smoke-nvme-irq` boots twice with the opt-in probe `nvmeio`, which prints the arms.

**Boot 1:** four CPUs, `mdts=2` (16 KiB).

| Arm | What | Expected |
|---|---|---|
| N1 | 12 threads, each on its own sectors: write a pattern that is different each round, read it back, compare. 24 rounds, 32 KiB each | `ok=12 bad=0`, `peak` at least 2 and at most 8 |
| N2 | the size of a command follows the controller | `max=32` sectors |
| N3 | who finished the requests of N1 | `irq` more than 0, `hand=0` |
| N4 | the interrupt is masked for one read | `r=0 hand=1` |
| N5 | without MSI-X, with the interrupt masked | `r=0`, at most 10 ticks |
| N6 | a read beyond the end of the namespace, then a good one | `r=-1 next=0` |

**Boot 2:** one CPU, the disk throttled by QEMU to one request per second after a burst that lets the boot tests through.

| Arm | What | Expected |
|---|---|---|
| N7 | a read that takes long | at least 20 ticks waited, at most 5 of them on the CPU |
| N8 | 8 readers at once: some must wait longer than 5 s | `tmo` more than 0 |
| N9 | a read of other sectors straight after the first timeout | its own data (`mine=1`) |
| N10 | a while later | `late` equals `tmo`, all slots free, and the pages of the readers that gave up are untouched (`dirty=0`) |

N8 to N10 need a disk that answers late but does answer. If QEMU's throttle cannot be set so that the boot tests pass and the readers time out, this record is corrected before the code is committed.

**Vacuity, on the tree before P1:** N1 fails, because the threads share one submission entry [Likely, to be shown by a boot of the old driver with the new probe]. N2 fails, `mdts=2` refuses the large command. N3 fails, nothing is finished by the interrupt. N7 fails, the wait is spent on the CPU. N4, N5, N8, N9 and N10 test things that only exist with P1.

**`smoke-nvme` stays as it is.**

## 4. P1: mutants

| Mutant | Change | Red on |
|---|---|---|
| NV1 | all slots use the first slot's buffer | N1 (`bad`) |
| NV2 | the controller's limit is ignored | N2 |
| NV3 | the interrupt only counts, as before P1 | N3 |
| NV4 | no walk by hand after a piece of the wait | N4 |
| NV5 | the pieces are 1 s also without MSI-X | N5 |
| NV6 | the status of a completion is ignored | N6 |
| NV7 | waiting spins instead of sleeping | N7 |
| NV8 | a slot is given back at the timeout | N9 or N10 |
| NV9 | a slot given back is not handed to a waiter | N1 (`ok`) |
| NV10 | a one-page read goes straight into the caller's page | N10 (`dirty`) |

**Not gated:** the case with fewer than eight slots for lack of memory; a slot whose completion never comes; the count for I/O pressure; a real controller.

**No change** to what a process may do, to boot, to keys or to the disk format.

## 5. P2: audio

To be written before its code.
