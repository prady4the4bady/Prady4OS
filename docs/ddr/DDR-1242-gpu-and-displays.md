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

## 6. P3: sizes, several outputs, plugging

**Today** the framebuffer is one block of at most 1024 by 768 pixels, made at boot and never changed. The device's first output shows it. Other outputs are ignored, and so is the device's message that something was plugged in or resized.

**P3** is the kernel's part, with a test program. The desktop uses it in P4.

**One desktop.** All outputs in use stand side by side, in the device's order, with their upper edges in line. The framebuffer covers all of them: its width is the sum, its height the largest. Each output shows its own part of the same host resource. So a program still draws into one framebuffer, and a rectangle may cross from one output to the next.

**Which outputs.** Up to four. Each at the size that the device reports, from 320 by 240 to 4096 by 2160. An output is used while the whole stays within 16 MiB; those after it stay dark. If none can be used, the first one is, at 1024 by 768, as today.

**Noticing.** The device's configuration interrupt goes to the same vector 52. The handler reads the event bits on every interrupt, because two messages can arrive as one. For a display event it asks the device for its outputs. The answer is kept, and a counter goes up when it differs from the one before. Nothing on the screen changes yet.

**Switching** is a program's decision, because only it can draw the new picture: `SYS_DISPLAY` op 3. The kernel then

1. makes a new framebuffer and its two host resources, while the old picture stays;
2. takes it as the framebuffer from now on. A frame of the old one that is at the device ends as usual; the next frame sets every output and shows the new one, black until the program draws;
3. after that frame, removes the old host resources and lets go of the old memory.

If step 1 fails, everything stays as it was and the caller gets `-ENOMEM` or `-EIO`. Two switches at once: the second gets `-EBUSY`. When nothing differs, op 3 does nothing and returns 0. The program then calls `SYS_FB_INFO` and `SYS_FB_MAP` again.

**Memory.** The framebuffer is made of single pages, each with a count of its users (as `MAP_SHARED` memory, DDR-1178). The kernel holds one count, each program that maps it another. A program that still draws into the old framebuffer after a switch does no harm: it writes to memory that nobody shows, and which is freed when the last user has gone. `SYS_FB_MAP` puts the new pages in place of the old. A GOP framebuffer stays as it is: device memory without a count.

**Waiting callers** of `SYS_FB_FLUSH` go on as in P1. One that is still waiting for its turn at step 2 gets the first frame of the new framebuffer. Rectangles are checked under the lock, against the size that holds at that moment.

**The pointer** moves over the whole desktop. It is shown by the output that it is on, and hidden on the one that it left. Below the lower edge of a smaller output there is no picture, so it stops at that edge.

**Calls** (for root, as before):

| Op of `SYS_DISPLAY` | What |
|---|---|
| 0 | the counters of P1, and `changes`: how often the device's outputs were different |
| 2 | `(ptr, size)`: for each of the four outputs its place on the desktop, `0 0 0 0` when it is dark |
| 3 | switch to what the device reports now |

**The size at boot** stays at 1024 by 768 at most in P3, so no existing gate sees another screen.

### 6.1 Gate

`smoke-monitors`: a GPU with two outputs and a VNC server on each. A VNC client may ask for another size; QEMU passes that to the guest exactly as a window that is resized, or as a monitor that is plugged in. `dispcheck.py` does so, and compares screenshots of both outputs.

| Arm | What | Expected |
|---|---|---|
| H1 | boot | one output, 1024 by 768 |
| H2 | output 0 becomes 1280 by 800 | `changes` goes up, the framebuffer is as before; after op 3 it is 1280 by 800, and the screenshot is as drawn |
| H3 | output 1 is plugged in, 800 by 600 | 2080 by 800; each output shows its own part (the pattern does not repeat every 256 pixels: 1280 is 5 times 256, and MN2 was red on H4 only) |
| H4 | one small area across the border is drawn and flushed | both outputs show their part of it; an area drawn but not flushed is not shown |
| H5 | a second process maps the framebuffer before a switch and draws after it | it goes on running; the screen does not show it |
| H6 | the pointer goes from output 0 to output 1 and below its edge | commands: hidden on 0, shown on 1 at the right place; stops at 599 |
| H7 | output 1 is unplugged | 1280 by 800, output 1 dark, output 0 as drawn |
| H8 | a rectangle of the old, larger desktop; op 3 again; op 3 not root | `-22`, `0` with no frame, `-1` |
| H9 | four processes flush all the time during four switches | no call fails |
| H10 | free memory before and after H9's four switches, the framebuffer's own size apart | fewer than 64 pages less (one framebuffer has 469 or more) |
| H11 | a request slot is taken as a switch takes it; then a frame is shown (6.2) | the slot is as it was left |

| Mutant | Change | Red on |
|---|---|---|
| MN1 | the event bits are not read | H2 |
| MN2 | every output shows the desktop from its left edge | H3 |
| MN3 | the second output is not set | H3 |
| MN4 | an area is cut at the border | H4 |
| MN5 | the old memory is freed at once, whoever maps it | a kernel panic after H1, at the first switch: `[pmm] DOUBLE FREE rejected`, then a #GP. Expected was H5 or H10 |
| MN6 | the old memory is never freed | H10 (`r=-5 kept=2778`), and H9: the memory for its four switches is already gone |
| MN7 | the pointer stays on the first output | H6 |
| MN8 | the pointer goes below the edge | H6 |
| MN9 | rectangles are checked against the largest size so far | H8 |
| MN10 | the old host resources are removed before the switch | H9 |
| MN11 | a slot that a switch has taken counts as free (the code before 6.2) | H11 |

**Not gated:** that the driver switches a dark output off (QEMU does it by itself when it removes the old picture); more than two outputs; a desktop above 16 MiB; no memory for the new framebuffer; a device that refuses a new resource.

**Limits:** the device's sizes only, no choice by the user; outputs only side by side. A tablet's whole surface stands for the whole desktop, also when its window is only one of the outputs.

### 6.2 A frame could take the slot of a switch

Found by reading, before this was in any release. A switch makes its host resources while frames go on. For each command it takes a request slot under the lock (`one_slot()`, mark -2), lets go of the lock, writes the request, and takes the lock again to send it. `slot_get()` held every slot with a negative mark for free, and -2 is negative. A frame that an interrupt started in between took the same slot:

- it wrote its own command over the request that was being written, and sent it;
- the switch then sent the slot a second time and replaced the slot's mark. The answer to the frame's command then belongs to no slot, so the frame never ends. At most one frame is at the device, so no later frame starts: each `SYS_FB_FLUSH` returns `-EIO` after 5 s, and the picture stays as it is until the next boot.

The window is a few instructions long, so H9's four switches under load never met it.

**Repair:** only the mark -1 means free. A request that did not fit into the queue leaves -1 as well (`virtq_add`), so nothing else changes.

**H11** does not wait for the chance. Test op 93, for the probes of these gates only, takes a slot with the same function as the switch and fills it with a pattern; the program shows a frame; op 93 then says whether the slot still has its mark and its pattern, and gives it back. On the code before the repair the frame takes this slot every time, because it is the first one that seems free.

**Not gated:** the stopped picture itself; the arm shows its cause.

## 7. P4: the desktop follows the outputs

Until now the compositor asks for the size once, when it starts, and gets 1024 by 768 whatever the screen is.

### 7.1 Design

- Four times a second the compositor reads `changes` (op 0). If the count is new, it switches (op 3), asks for the size and each output's part (op 2), and maps the new framebuffer. The first look is at its start, so its first frame already has the output's own size. The count is read before the switch: a change during the switch is seen at the next look.
- If the switch fails, the old screen stays and the next look tries again. A GOP screen has no outputs to follow: nothing changes there.
- **The first output that is lit** has the bar, the agent panel, the dock and, in Manual, the menu bar and the task bar. The wallpaper covers the whole desktop.
- **A window** may be on any output. After a switch, one whose title bar is not on lit outputs from its left to its right end is moved: into the output that has its middle, else into the first. A window that lies across two outputs stays.
- **Maximize** fills the output that has the window's middle; the panel's strip is left free on the first output only. After a switch a maximized window is fitted again.
- A window has at most 1024 by 1024 pixels (`SURFACE_DIM_MAX`, one block of 4 MiB). On a wider output a maximized window does not reach the right end. That limit is older than this change and stays.

### 7.2 Gates that exist

Many gates have pixel positions of a screen of 1024 by 768. All now ask QEMU for that screen (`virtio-gpu-pci,xres=1024,yres=768`), where the compositor finds the size that it had before. No position, arm or time changes.

### 7.3 Gate: `smoke-desktop`

The real compositor and the two windows of `surfacetest`, with a GPU of two outputs, the first 1280 by 800. `tools/ci/dispcheck.py desktop` waits for the compositor's `PRADYOS_DESK` lines, takes screenshots, uses the tablet, and changes the outputs. The panel has eight squares of 12 by 12 pixels of one color each; their place is exact.

| Arm | What | Right |
|---|---|---|
| K1 | the start | the first frame and the desktop are 1280 by 800; a bar over the full width, the squares 32 pixels from the right end |
| K2 | the second output comes, 1000 by 900 | desktop 2280 by 900; the squares stay on the first output, none on the second; the second has the wallpaper on every line and no bar |
| K3 | a window is minimized | its tile is at the bottom of the first output, not of the desktop |
| K4 | the other window is dragged to the second output and maximized | asked for 984 wide; its left end is at the second output's |
| K5 | the second output goes | desktop 1280 by 800; the window is on the first output, with the size of its work area |
| K6 | the first output becomes 800 by 600 | the squares at its right end; the window fits again |
| K7 | before K4: the window, not maximized, is dragged to the second output, and that output goes | the window's right end is at the first output's right end. Then the output comes back |

The backdrop's glow tints the bar, so the test is that every pixel of it is bright.

### 7.4 Mutants

| | Change | Red |
|---|---|---|
| DM1 | no look at the start | K1 |
| DM2 | no look after the start | K2 |
| DM3 | the framebuffer is not mapped again | K1 |
| DM4 | the panel is at the desktop's right end | K2 |
| DM5 | the dock is at the desktop's bottom | K3 |
| DM6 | maximize always fills the first output | K4 |
| DM7 | windows are not moved after a switch | K7 |
| DM8 | a maximized window is not fitted again | K5 |

K7 was added after the first run of the mutants. DM7 was green there: in K5 and K6 the only window that has to move is maximized, and that is the other branch.

Not gated: a switch that fails (QEMU does not refuse one), Manual's bars on two outputs, and a window across two outputs.
