# DDR-1241 — NVMe completion by interrupt, and audio (C4.4)

Status: design (before code). QEMU (TCG) only, not verified on real hardware.

## 0. Scope

C4.4 is "NVMe completion IRQ" and "HDA audio and mixer", exit gate "nvme-irq, audio gates (names TBD)". It needs C1.4, which is merged.

| Phase | What | Gate |
|---|---|---|
| P1 | an NVMe request waits for the interrupt instead of spinning, and several threads can use the disk at once | `smoke-nvme-irq` |
| P2 | HDA audio output and mixer | `smoke-audio` (section 5) |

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
| N1 | 12 threads, each on its own sectors: write a pattern that is different each round, read it back, compare. 24 rounds, 32 KiB each | `ok=12 bad=0 many=1`: at least 2 and at most 8 slots were in use at once |
| N2 | the size of a command follows the controller | `max=32` sectors |
| N3 | who finished the requests of N1 | `irq=1152 hand=0`: 12 threads × 24 rounds × 2 (write, read) × 2 commands, every one by the interrupt |
| N4 | the interrupt is masked for one read | `r=0 hand=1` |
| N5 | without MSI-X, with the interrupt masked | `r=0`, at most 10 ticks |
| N6 | a read beyond the end of the namespace, then a good one | `r=-1 next=0` |

**Boot 2:** one CPU, the disk throttled by QEMU to one request per second after a burst of 12 that lets the boot tests through. The probe first reads until one read is slow.

| Arm | What | Expected |
|---|---|---|
| N7 | a read that takes long | at least 20 ticks waited, at most 5 of them on the CPU |
| N8 | 8 readers at once: some must wait longer than 5 s | `some=1`: at least one timed out, not all |
| N9 | a read of other sectors straight after the first timeout | its own data (`mine=1`) |
| N10 | a while later | `late` equals `tmo`, all slots free, and the pages of the readers that gave up are untouched (`dirty=0`) |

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

### 5.1 Scope

Sound output through an Intel HD Audio controller, and a mixer in the kernel, so that several programs can play at once. One format: 48,000 frames per second, two channels, signed 16-bit. A program with another format converts first.

**Not in V1:** recording (no program can listen through this interface), sound over HDMI or USB, headphone detection, other formats.

### 5.2 The codec

A controller has up to 15 codecs. Each is a graph of widgets that the driver explores with verbs. The driver takes the first codec with an audio function group in which an output pin (speaker, line out, headphones) reaches a converter within 5 steps. It sets that path up: power on, the connection selected, each amplifier on the path at 0 dB and not muted, the pin's output enabled. Every such pin of that codec is set up. All converters get the same stream, so all outputs play the same.

Pins that nothing is connected to and digital widgets are left out.

The answers come from a device, so they are not trusted. The number of widgets, the length of connection lists and the depth of the search are bounded, and a list entry outside the function group is ignored. This part is in a file of its own (`hda_codec.c`) which gets the "send a verb" function as an argument, so a test on the host can run it against made-up codecs.

Verbs go through the CORB and RIRB rings, one at a time, with bounded waits. `hda_init` runs in the boot thread's PCI scan and does not sleep.

### 5.3 The stream

One output stream with a ring of 32 periods. A period is 480 frames: 10 ms, 1,920 bytes. The ring lies in one block of 64 KiB.

The 100 Hz tick looks after it. No interrupt is used: the tick already comes once per period, and it works the same on a controller without message interrupts. On each tick, while the stream runs:

1. Read the position and count the periods that were played.
2. Clear them, so that a late tick gives silence and not old sound.
3. Mix new periods until 8 are ready after the one that is playing (80 ms).

If the tick was so late that the hardware has caught up, mixing starts again 5 periods after the position. The margin is that wide because a card may read ahead: QEMU's takes up to 40 ms at once. If it was away longer than 28 ticks, the position cannot be told any more: the ring is cleared and the count starts again.

The stream starts when a program has written something. It stops when it has played 10 periods of silence and no program has anything to play. Without a program that plays, the tick reads one variable.

### 5.4 The mixer

Up to 16 program streams, at most 4 per process. Each has a buffer of 32 KiB (8,192 frames, 170 ms), taken when it is opened and charged to the process's resource group like a window's buffer.

For each channel: the sum of all samples, each times its stream's volume (0 to 256, 256 is unchanged), then times the master volume, then limited to 16 bits. The sum has 32 bits before the master volume and 64 bits after it, so it cannot overflow.

A stream that has fewer than 480 frames left plays what it has, then silence.

### 5.5 The system call

`SYS_AUDIO` (157), `(op, a, b, c)`:

| Op | Does | Returns |
|---|---|---|
| 1 OPEN | a new stream | a handle |
| 2 WRITE | `(handle, ptr, bytes)`, whole frames; sleeps while the buffer is full | bytes taken |
| 3 VOLUME | `(handle, left, right)` | 0 |
| 4 DRAIN | sleeps until all of it has been played | 0 |
| 5 CLOSE | drops what has not been mixed yet | 0 |
| 6 MASTER | `(volume)` | the old volume |
| 7 INFO | `(ptr)`: rate, channels, free streams, master volume, how often mixing was too late | 0 |

- No card: every op gives `-ENODEV`. No stream free: `-ENOSPC` for the system, `-EMFILE` for the process. A handle that is closed or belongs to another process: `-EBADF`.
- A handle carries a generation number, so an old one never reaches the stream that took its place.
- A write or drain that makes no progress for 2 s returns `-EIO`. A signal ends it like other waits: the bytes taken so far, or `-EINTR`.
- One thread at a time per stream; a second one gets `-EBUSY`.
- Streams are freed when the process ends. A child does not inherit them.

### 5.6 Who may play

OPEN needs what opening a window needs: `mac_may(MAC_WINDOW)`. No new right, and no process gets anything through this call except sound. MASTER changes the sound of every program, so only a sovereign process may set it (`-EPERM` for others); everyone can read it with INFO.

### 5.7 The gate

`smoke-audio` boots with `ich9-intel-hda` and `hda-output`. QEMU writes what the card plays to a WAV file. The probe `audiotest` prints the arms the kernel can answer; `tools/ci/wavcheck.py` checks the file.

A slow host can make the sound stop for a moment. The checker therefore allows frames of silence between two expected frames, up to a limit in total, and nothing else: no expected frame may be missing, changed or repeated. The test sounds never contain a silent frame.

| Arm | What | Expected |
|---|---|---|
| W1 | 48,000 frames of a pseudo-random pattern | in the WAV, exactly |
| W2 | two processes at the same time, one with multiples of 256, the other with 1 to 100 | the sum splits into both patterns, each exact, with at least 4,800 frames where both play |
| W3 | stream volume 128 left, 64 right | the pattern divided by 2 and by 4 |
| W4 | master volume 128, then 256 again | the pattern divided by 2, then unchanged |
| W5 | two streams of 30,000 / -30,000 | where both play 32,767 / -32,768 |
| W6 | the tick leaves the stream alone for 15 periods | silence, then the rest; nothing repeated |
| A1 | writing and draining 48,000 frames takes as long as the sound | at least 90 ticks, at most 10 of them on the CPU |
| A2 | limits: the 5th stream of a process, the 17th of the system | `-EMFILE`, `-ENOSPC` |
| A3 | a closed handle, an old handle whose slot is in use again, another process's handle | `-EBADF` three times |
| A4 | bad arguments: an unmapped buffer, a length that is not whole frames, a volume of 257, op 99 | `-EFAULT`, `-EINVAL` three times |
| A5 | a process ends with 3 open streams | the number of free streams is as before |
| A6 | MASTER from a process that is not sovereign | `-EPERM`, and the volume is unchanged |
| A7 | SIGKILL to a process that sleeps in a write | it ends, and its stream is free |
| A8 | second boot, without a card | `-ENODEV` |

W6 needs a way to hold the tick: op 90, which exists only when the probe `audio` is on.

`tools/ci/hda_codec_test.c` runs `hda_codec.c` on the host with the address and undefined-behaviour checkers: QEMU's codec, one with a mixer and a selector on the path, digital and unconnected pins, a loop, a graph without a path, and random answers.

### 5.8 Mutants

| Mutant | Change | Red on |
|---|---|---|
| AU1 | the last stream replaces the sum | W2 |
| AU2 | the stream volume is ignored | W3 |
| AU3 | the master volume is ignored | W4 |
| AU4 | the sum is cut to 16 bits instead of limited | W5 |
| AU5 | played periods are not cleared | W6 |
| AU6 | DRAIN returns at once | A1 |
| AU7 | waiting spins | A1 |
| AU8 | no limit per process | A2 |
| AU9 | the generation number is not compared | A3 |
| AU10 | the owner is not compared | A3 |
| AU11 | streams stay after the process ends | A5 |
| AU12 | everyone may set the master volume | A6 |
| AU13 | a wait does not look for SIGKILL | A7 |
| AU14 | one frame per period is left out | W1 |

**Vacuity on the tree before P2:** the call does not exist, so every arm is missing, and the WAV holds no sound.

**Not gated:** the 2 s limit when the card stops; a ring that was left alone longer than 28 periods; the charge to the resource group (the same function as for windows, gated there); a real controller and a real codec.

**No change** to boot, keys, the disk format or what a process may do to anything but sound.
