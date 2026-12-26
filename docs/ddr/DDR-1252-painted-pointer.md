# DDR-1252: a pointer where the device draws none

**Status:** design, then code. C6.1, before the moving backdrop of DDR-1251 P3.

## 1. The defect

DDR-1242 P2 gave the pointer to the device: a virtio GPU draws it over the picture. Its
section 5 also says what was there before: "Between clicks there is no pointer on the
screen at all." For every other screen that is still so. `draw_cursor()` paints a white
block, only while a window is dragged or a key of the on-screen keyboard is tapped, and
the next repaint removes it.

Every other screen means the firmware's framebuffer (DDR-1142), so **every real machine**:
whoever moves the mouse there sees nothing move. No gate looks at that: `smoke-gop` has no
pointer device, and the pointer gates have a virtio GPU. It came up while DDR-1251 P2 was
checked: a tile that grows would also paint over the block.

## 2. The painted pointer

The compositor paints the same arrow that it gives to a GPU, and keeps what is under it.

- `pointer_on()`: saves the 12 x 19 pixels at the pointer's place and paints the arrow.
- `pointer_off()`: puts the saved pixels back.
- **Whatever paints takes it away first, whatever shows puts it back.** `render()`,
  the ripple of a click, the on-screen keyboard and the question's box call
  `pointer_off()`; `present()` and `present_part()` call `pointer_on()` as the last step
  before the flush. A part that is repainted may lie under the pointer or beside it; the
  rule is the same.
- When the mouse has moved, the loop does off, new place, on, and flushes the two places.
- Nothing is painted before a mouse has been read once: `SYS_MOUSE_POLL` answers
  `-ENODEV` without one.
- With `hw=1` all of it returns at once. The block and `draw_cursor()` go.

The saved pixels are read from the framebuffer. That is slow on real hardware (it is not
cached), but it is 228 pixels.

## 3. Gate

`smoke-gop` boots OVMF with a framebuffer and no GPU. It gets a tablet, and after arm C
`tools/ci/softptrcheck.py` reads pictures of the emulated display.

| Arm | Claim |
|---|---|
| M1 | the arrow is where the mouse is; when it moves, the only other pixels that change are those that it covered, and back at the first place the picture is the first one again |
| M2 | after a click, and so after the ripple and a whole repaint, the arrow is there |
| M3 | on a tile that grows under it (DDR-1251 3.2) the arrow stays on top, and when it has left the picture is as before |
| M4 | while a window is dragged and after it is let go the arrow is there |

| Mutant | Change | Red |
|---|---|---|
| PO1 | a movement alone paints nothing (as before) | M1 |
| PO2 | the saved pixels are not put back | M1 |
| PO3 | `present()` does not put it back | M2 |
| PO4 | a repaint does not take it away first | M3 |
| PO5 | `present_part()` does not put it back | M3 |
| PO6 | it is painted with a GPU's pointer too | `smoke-taskbar`, T1: the arrow covers a part of the tile's frame |

## 4. Limits

- It can flicker: on a framebuffer without a second buffer each step is visible at once.
- It moves when the compositor's loop comes round, not in the mouse's interrupt as with a
  GPU.
- OVMF's framebuffer in QEMU only, not verified on real hardware.
