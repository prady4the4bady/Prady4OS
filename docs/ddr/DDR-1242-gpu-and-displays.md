# DDR-1242 — GPU path, hardware pointer and more than one display (C4.5)

Status: design (before code). QEMU (TCG) only, not verified on real hardware.

## 0. Scope

The first checklist line of C4.5 is "GPU acceleration path (virtio-gpu first), multi-monitor". Power, touch and accessibility, and printing get records of their own.

| Phase | What | Gate |
|---|---|---|
| P1 | the driver: requests end by interrupt, only changed areas are sent, frames of several callers do not get lost | `smoke-display` |
| P2 | the pointer is drawn by the device, not by the compositor | `smoke-pointer` |
| P3 | the screen's own size, more than one output, plugging and unplugging | `smoke-monitors` |

P2 and P3 get their design as sections of this record before their code.

**3D is not in this record.** virtio-gpu can pass 3D commands to the host (`virtio-gpu-gl`). QEMU needs a render node of the host for that, and neither this container nor the CI runner has one: such code could not be run once. What is built here is the 2D path. Whether V1 needs 3D is a question of scope, so it is asked on #45; nothing here depends on the answer.

## 1. What exists (on `2507f11a`)

[Certain] from `kernel/drivers/gpu/virtio_gpu.c`, `kernel/syscall/sys_fb.c` and `user/compositor.c`.

- **D1. A late answer is taken for the next one's.** All commands share one request buffer and one answer buffer. After a timeout (20 s) the next command is written into the buffer the device may still read, and the late completion counts as its answer. The same defect as DDR-1241 D3.
- **D2. A frame can be refused.** `virtio_gpu_present` has a busy flag that is tested and then set, without a lock. Two callers on two CPUs can both pass and use the one buffer together. A caller that sees the flag set gets `-EIO`, and the compositor repeats up to ten times; after that its frame is lost.
- **D3. Interrupts are switched on in the middle of a system call.** The wait is `sti; hlt; cli`. The CPU does nothing else until the device answers or a timer tick comes.
- **D4. Everything is sent every time.** Moving a 12 by 12 pointer sends 3 MiB.
- **D5. Three round trips per frame:** transfer, switch, flush, each with its own notification and its own wait.

None of these was seen in a failing run.

## 2. P1: the design

**Requests.** 8 slots, each 512 bytes: the request and the answer. A slot belongs to the device until its completion comes, however late. One lock over the queue, the slots and the frame state.

**The interrupt** (MSI-X vector 52) walks the completions, marks the slots, and ends the frame when all of its commands are answered. Without MSI-X the driver works by looking at the queue each tick.

**A frame** is one batch with one notification: up to 4 transfers, the switch to the resource that was filled, and the flush. The device works through a queue in order, so the switch cannot come before the transfers. There is at most one frame at the device.

**What changed.** `SYS_FB_FLUSH(rects, n)` takes up to 16 rectangles `{x, y, w, h}`. `(0, 0)` means everything, as every caller says today. The two host resources (DDR-721) are filled in turn, so each keeps a list of its own of what it lacks: a new rectangle goes into both lists, and a frame empties the list of the resource it fills. A list holds 4 rectangles; when a fifth comes, all become the one rectangle that contains them.

**Waiting.** A caller adds its rectangles and needs the first frame that starts after that.
1. If no frame is at the device, it starts one.
2. Otherwise its rectangles wait for the next frame. The interrupt that ends a frame starts the next one at once, if a caller still waits.
3. The caller sleeps until its frame has ended.

So ten callers at once cost two frames, and none is refused.

**A lost interrupt.** The sleep is cut into pieces of 1 s; after each, the caller looks at the queue itself. After 5 s it gets `-EIO`. The frame stays at the device, and a later caller waits for the same frame first.

**An error answer** ends the frame with `-EIO` for those who waited for it, and marks everything as changed in both lists, so the next good frame repairs the screen.

**Before the scheduler can switch.** `virtio_gpu_init` runs in the boot thread, which must not sleep. It sends one command at a time and waits as today, with `hlt`. There interrupts are on anyway.

**Checks.** `n` above 16, a rectangle of size 0 or one that is not wholly on the screen: `-EINVAL`. A bad pointer: `-EFAULT`. Only root may flush, as before (DDR-1222 A4). With a GOP framebuffer there is nothing to send; the arguments are checked all the same.

**`SYS_DISPLAY` (158)**, new, for root: `(op, ptr, len)`. Op 0 returns counters: width, height, frames, transfers, notifications, frames ended by the interrupt and by hand. P2 and P3 add ops. Ops from 90 on are for the test: they work only with the probe `display`.

| Op | What |
|---|---|
| 90 | 1: completions are not looked at, so a frame stays at the device. 0: let go |
| 91 | switch the device's interrupt off or on |
| 92 | the next transfer names a resource that does not exist, so the device refuses it |

**The compositor** goes on flushing everything in P1. Telling it what changed is P2's work, because there the pointer leaves the picture.

## 3. P1: the gate

`smoke-display` boots with four CPUs, `virtio-gpu-pci` and the opt-in probe `display`, which starts `displaytest` in place of the compositor. The program draws, flushes, prints a `SHOT` line and waits for a click. `tools/ci/dispcheck.py` sees the line, takes a screenshot through QMP, compares every pixel, and clicks on a tablet that only this gate attaches. Not a key: `inputtest` reads those. A screenshot shows what the device displays, not what the kernel wrote.

| Arm | What | Expected |
|---|---|---|
| G1 | a pattern on the whole screen, flushed with `(0, 0)`, then a flush of one small area, so that the other host resource gets everything too | every pixel as drawn |
| G2 | two areas are drawn, only the first is flushed | the first is new, the second still old |
| G3 | then a third area is drawn and flushed | first and third new, second old |
| G4 | six small areas in one call | all six new, the second area still old |
| G5 | counters over G1 to G4 | one notification per frame; no frame ended by hand |
| G6 | hold; one process flushes, then four more draw and flush; let go | all return 0; two frames; none of the four returned before the second frame ended; they slept; the screenshot shows all five areas |
| G7 | interrupt off, flush | 0, ended by hand, after 1 s to 4 s |
| G8 | the device refuses the transfer of an area; then two more small areas, one flush each | `-EIO`, 0, 0, and the screenshot shows the whole screen as drawn, G2's second area too. Two flushes, because the resource that missed the area is filled again only by the second |
| G9 | 17 rectangles; width 0; one column too wide; `x + w` over 32 bits; a bad pointer; not root | `-22 -22 -22 -22 -14 -1` |

**Mutants:**

| Mutant | Change | Red on |
|---|---|---|
| GP1 | the rectangles are ignored, everything is sent | G2 |
| GP2 | a rectangle goes only into the list of the next frame's resource | G3 |
| GP3 | the interrupt only counts | G5 |
| GP4 | nobody looks at the queue by hand | G7 |
| GP5 | one notification for each command | G5 |
| GP6 | the fifth rectangle is dropped | G4 |
| GP7 | the rectangles are not checked | G9 |
| GP8 | the interrupt does not start the next frame | G6 |
| GP9 | the end of a frame wakes everybody | G6 |
| GP10 | an error answer counts as success | G8 `-EIO` |
| GP11 | after an error the lists stay empty | G8 screenshot |
| GP12 | waiting spins | G6 (slept) |

**Would these arms pass on the tree before this change?** No: `SYS_FB_FLUSH` ignores its arguments, so G2 fails, and `SYS_DISPLAY` does not exist.

**Not gated:** the wait of the boot thread; a device without MSI-X; a frame that is never answered (5 s, `-EIO`): the hold of G6 is let go before that.

## 4. Limits

- One virtio-gpu device. A second one is ignored, as today.
- No speed is claimed. The counters say how many transfers and notifications there are, not how long they take.

## 5. P2: the device draws the pointer

**Today** the compositor paints a white block of 12 by 12 pixels, and only after a click or during a drag. Between clicks there is no pointer on the screen at all. Each click sends the whole screen five times.

**P2:** the device draws the pointer over the picture. It has a queue of its own for that. The kernel moves the pointer in the interrupt of the mouse, so it moves even when no program runs.

**The image.** `SYS_DISPLAY` op 1, `(ptr, 16384)`: 64 by 64 pixels, BGRA. The tip is the pixel at the top left. `(0, 0)` hides the pointer. The image goes to a third host resource, as one more transfer in the next frame, so nothing of P1's waiting changes. Only when that frame has ended without an error does the kernel tell the device to show it: the two queues have no order between them. A refused transfer is sent again with the next frame, like the picture's own areas.

**Moving.** The input drivers call `pointer_moved()` once per report, not once per axis; else a diagonal step would show a corner that the mouse never was at. At most one pointer command is at the device. While one is there, only the newest position is kept, and the interrupt that ends the command sends it. So a fast mouse cannot fill the queue, and the last position always arrives.

**A lost interrupt** of this queue: every further move looks at the answers itself. The same holds on a device without MSI-X; there the last step of a movement can come late, with the next move.

**Which display.** Without a virtio GPU op 1 returns `-ENODEV`. The compositor then paints the block as before.

**The compositor** sets an arrow when it starts and says so: `PRADYOS_POINTER hw=1`. It then paints no block. The ripple of a click sends only the ring's square, 4 times 50 by 50 pixels at most, and then the whole screen once. Everything else still sends the whole screen: the compositor paints everything again on each change and does not know what differs. Finding that out would take a comparison of 3 MiB, and no gain could be shown under TCG.

**Lock.** One lock of its own for the pointer, taken in the input interrupt, never together with the frame lock from inside it. Order: frame lock, then pointer lock.

### 5.1 Gate

`smoke-pointer`: the same boot as `smoke-display`, but the probe `pointer`. A screenshot does not contain the device's pointer. So QEMU writes each pointer command it carries out to a trace file, and `dispcheck.py` is a VNC client: QEMU sends such a client the pointer's image. The kernel's own words are not used for C1 to C5.

| Arm | What | Expected |
|---|---|---|
| C1 | the program sets an image | the VNC client gets exactly these 16384 bytes; the tip is at 0, 0 |
| C2 | the host puts the tablet on five places, while the program sleeps | five commands with exactly these pixels; no frame was sent |
| C3 | hold: the device's answers are not looked at; the host moves three times; let go | the first and the last place, nothing between |
| C4 | a second image | the VNC client gets it |
| C5 | hide; the host moves; show | a command without a resource; none for the moves; then the image at the newest place |
| C6 | another length; a bad pointer; not root | `-22 -14 -1`, and the image stays |
| C7 | a screenshot | the picture as drawn, no trace of the pointer |

`smoke-mouse` (the compositor) also wants `PRADYOS_POINTER hw=1`.

| Mutant | Change | Red on |
|---|---|---|
| CP1 | the image is not transferred | C1 |
| CP2 | every axis is a move of its own | C2 |
| CP3 | the newest position is not sent when a command ends | C3 |
| CP4 | a move starts a frame | C2 (frames) |
| CP5 | a hidden pointer still moves | C5 |
| CP6 | the length is not checked | C6 |
| CP7 | the second image is not transferred | C4 |
| CP8 | hiding does nothing | C5 |

**Not gated:** a refused image transfer; a lost interrupt of the pointer queue; the order between the end of the transfer and the command. QEMU works through the first queue at once, so a too early command would not show here.

**Limits:** one image at a time, chosen by whoever may flush. Other shapes for window edges need a tip that is not at the top left; no program asks for one yet.
