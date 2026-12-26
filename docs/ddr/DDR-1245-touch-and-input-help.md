# DDR-1245: touch screens, and keyboards for hands that need help

**Status:** design. **Checklist:** C4.5, "touch and accessibility input".
**Builds on:** DDR-705 (virtio-input), DDR-1235 (one pointer for all mice), DDR-1242 (the
device's pointer picture), DDR-991 to 993 (key events), DDR-1243 (suspend).
QEMU (TCG) only, not verified on real hardware.

## 1. What is there

- One virtio-input device is used, as a tablet or a mouse. A second is ignored.
- A press that is over before a program looks is kept, but not its place: the program
  gets the place where the pointer is when it looks.
- Keys go from the PS/2 and the USB driver through one decoder. Its keypad digits are
  thrown away. A chord like Ctrl+Alt+T needs three fingers at once.

## 2. Parts

| Part | Content | Gate |
|---|---|---|
| P1 | touch screen: driver, gestures, the place of a press | `smoke-touch` |
| P2 | sticky, slow and bounce keys, mouse keys, the keypad; `SYS_INPUT_HELP` | `smoke-keyhelp` |
| P3 | the desktop's panel: a keyboard on the screen, switches for P2, a sign that shows held modifiers | `smoke-screenkeys` |

## 3. P1, touch

**Driver** (`virtio_input.c`): up to four devices. The device's configuration says which
axes it has; one with `ABS_MT_POSITION_X` and `_Y` is a touch screen, its largest value
is asked. All use vector 55 and one handler that looks at each device's queue. For each,
its own stop and start around a suspend. Buttons that a touch screen reports are ignored,
since the contacts say the same.

One touch screen is used. A second is stopped with a line on the console, since the
contacts of two are not told apart; so is a device that is neither a pointer nor a touch
screen.

**Contacts:** protocol B: a slot, a tracking number (-1: lifted), a place. Up to ten
slots; others are ignored. Work is done when the report is complete (`EV_SYN`).

**Gestures** (`touch.c`), on the boot CPU with interrupts off, like all of the pointer:

| What the fingers do | What a program sees |
|---|---|
| one finger down and up, less than 12 pixels apart | a left click at the place where it came down |
| one finger that moves 12 pixels or more | left button down where the finger came down, then the pointer follows; up when it is lifted |
| one finger that rests for 500 ms | a right click there |
| a second finger before any of these | no click; both together moved 40 pixels are one step of the wheel; the content follows the fingers |
| more fingers, or a second one later | nothing |

After a gesture nothing starts until all fingers are gone. **A finger that comes down is
not a click yet:** if it were, scrolling with two fingers over a window's close box would
close it.

**The place of a press** is kept with the press. `SYS_MOUSE_POLL` returns it in the call
that reports a press which no call has reported yet. The next call returns the present
place. This holds for mice too. Without it a drag that starts at a window's corner would
be seen 12 pixels away from the corner.

**The pointer's picture** is not shown while a finger points. It comes back when a mouse
moves. A machine with only a touch screen has no picture.

**Suspend:** a gesture under way ends, a held button is released, contacts are forgotten.

## 4. Gate `smoke-touch`

QEMU's `virtio-multitouch-pci` and its QMP events for touch. The checker plays a gesture
and then presses a key; the test program sums up what `SYS_MOUSE_POLL` gave until the
key: presses, their button and place, releases, the last place, wheel steps.

| Arm | Checks |
|---|---|
| T1 (step 1) | a tap: one left click at its place |
| T2 (2) | a drag whose first report after contact is already 60 pixels away: pressed at the start, released at the end |
| T3 (3, 4) | two fingers: wheel steps in both directions, no press |
| T4 (5 to 7) | a finger that rests: one right click, before it is lifted, and none after; one that rests 200 ms: a left click |
| T5 (8) | a finger that trembles by 4 pixels each way: a left click where it came down |
| T6 (9, 10) | a second finger during a drag, which stays when the first is lifted: the drag ends properly, and the finger that is left does nothing; the next tap works |
| T7 (12) | the picture: a mouse moves, it is shown; a finger comes, it is gone; the mouse moves again, it is there (QEMU's trace) |
| T8 (11) | a mouse next to the touch screen still works: move, click, wheel |
| T9 (13, 14) | a suspend during a drag: the button is up afterwards, and the next tap works |

| Mutant | Change | Red on |
|---|---|---|
| TC1 | a press at contact | T3 |
| TC2 | the place of a press is not kept | T2 |
| TC3 | no limit for trembling | T5 |
| TC4 | the time is not looked at | T4 |
| TC5 | the wheel turns the other way | T3 |
| TC6 | the second finger moves the pointer in a drag | T6 |
| TC7 | a new gesture starts while a finger is still there | T6 |
| TC8 | the picture stays | T7 |
| TC9 | only the first device is used | the pointer's line, T8 |
| TC10 | contacts are kept over a suspend | T9 |

## 5. P2, keys

All of it lies between the drivers and the decoder, so it works for PS/2 and USB alike,
and is off until somebody switches it on. Each can be used alone or with the others.

| Help | Effect | Switched by |
|---|---|---|
| sticky keys | a modifier pressed and released alone counts for the next key; pressed twice, it stays until it is pressed a third time | five times Shift, nothing between, within 5 s; or the call |
| slow keys | a key counts when it was held for `slow_ms` (100 to 2000) | the call |
| bounce keys | the same key again within `bounce_ms` (50 to 1000) after its release does not count | the call |
| mouse keys | the keypad moves the pointer: 1 to 9 without 5 are directions, 5 clicks, 0 holds the left button, the point releases it, + is a right click. It gets faster while the key is held | the call |

The order is: bounce keys, slow keys, mouse keys, sticky keys, decoder (`keyhelp.c`; the
decoder's part that puts bytes together into keys is split from the part that knows what a
key means). A key takes the way of its press also when it is released, whatever was
switched in between.

- Repeats that a PS/2 keyboard sends for a held key are not new presses. A key that did
  not count has no release either.
- **Sticky:** a modifier that waits is released when the key that used it is, or when the
  next key is pressed. So a repeated key keeps its capital. A modifier that is held while
  another key is pressed works as always and does not wait. When sticky keys go off, all
  that waits or stays is released.
- **Bounce:** the time runs from the last release, also from one that did not count.
- **Mouse keys:** one press moves one pixel. After 200 ms the pointer goes on by itself,
  from 1 to 10 pixels per tick (10 ms) in one second. 0 to 9, + and the point no longer
  type then; the other signs do. Going off, or a suspend, releases the button.
- While mouse keys are off, the keypad types its digits and signs, also from a USB
  keyboard. Before, nothing came from it. There is no Num Lock. The keypad's 7 has the
  same `code` as the other 7.
- **Suspend:** nothing waits, stays or is held afterwards. The settings stay.

`SYS_INPUT_HELP` (160), for root as the other input calls:

| Op | Call | Result |
|---|---|---|
| 0 | `(struct input_help *, size)` | the settings, and which modifiers wait or stay |
| 1 | `(struct input_help *, size)` | sets them; `-EINVAL` for a value outside its range |
| 2 | `(key, down)` | a key from the screen: the same codes as in `struct key_ev`. It passes sticky keys, but not slow, bounce or mouse keys. `-EINVAL` for a code that no key has, `-EAGAIN` when 64 wait |

`struct input_help`: `sticky`, `mouse` (0 or 1), `slow_ms`, `bounce_ms` (0: off), and, only
read, `waiting` and `staying` with the bits of `KMOD_*`. The settings are one 64-bit word,
so a reader never sees half of a change.

A key from the screen goes through a ring that the boot CPU's timer empties, since the
decoder has no lock and belongs to that CPU. The other two need the timer as well: a slow
key counts while it is still held, and the pointer moves while a key is held.

### Gate `smoke-keyhelp`

`keyhelpcheck.py` presses keys over QMP; the program sets the helps for each step and
prints what came: the text of `SYS_INPUT_POLL` and the events of `SYS_KEY_POLL`.

| Arm | Checks |
|---|---|
| H1 | no help: the keypad types `7/*-+5.` and Enter |
| H2 | sticky: Shift, then a, b gives `Ab` |
| H3 | sticky: Shift twice, a, b, Shift, c gives `ABc` |
| H4 | sticky: Ctrl, Alt, t gives the event t with both, and no text |
| H5 | sticky: Shift held while a is pressed, then b gives `Ab` |
| H6 | slow (500 ms): x for 100 ms, with two repeats, gives nothing, not even a release; y for 1 s gives `y`, before it is released |
| H7 | bounce (300 ms): z three times, the second at once and the third after 700 ms, gives `zz` |
| H8 | five times Shift switches sticky keys on, five times again off; with a key between, nothing |
| H9 | mouse keys: 6 three times is 3 pixels; 2 held for 1 s is far more; 5 and + click; 0 holds until the point; nothing is typed |
| H10 | from the screen: Shift, then a gives `A` at once with sticky and slow keys on; an unknown code is refused |
| H11 | values outside the ranges are refused, and nothing changes |
| H12 | a suspend while Shift stays and mouse keys hold the button: neither is there afterwards |
| H13 | first, on a USB keyboard: H1 and H2 together. Then it is pulled, and the PS/2 keyboard has the other arms |

| Mutant | Change | Red on |
|---|---|---|
| HK1 | the keypad is thrown away as before | H1 |
| HK2 | a waiting modifier is not released | H2 |
| HK3 | the second press does not make it stay | H3 |
| HK4 | a modifier waits also when it was used with a key | H5 |
| HK5 | repeats count as presses for slow keys | H6 |
| HK6 | a slow key counts at its release | H6 |
| HK7 | the bounce time is not looked at | H7 |
| HK8 | a key between does not matter for five times Shift | H8 |
| HK9 | the pointer does not go on by itself | H9 |
| HK10 | mouse keys type too | H9 |
| HK11 | keys from the screen pass slow keys | H10 |
| HK12 | the ranges are not checked | H11 |
| HK13 | a suspend keeps what stays | H12 |
| HK14 | the USB table has no keypad | H13 |

**Limits:** the settings are not kept over a restart (C5.1 has the configuration store). A
program that ends while a key of its screen keyboard is down leaves it down until that key
is pressed and released on a keyboard.

## 6. P3, the desktop

A sign at the bar's end opens a panel at the bottom of the screen: five rows of keys, at
least 40 pixels high, and four switches. A tap on a key types it. Shift, Ctrl, Alt and
Super stay marked for the next key. Modifiers that sticky keys hold are shown in the bar
also when the panel is closed. The panel lies above the windows. Its arms and mutants
follow with its code.

## 7. Limits of the whole

- Touch screens on real notebooks are mostly I2C or USB devices with their own report
  descriptions. QEMU has none, so there is no driver for them.
- Programs do not get single contacts, only the pointer. No pinch, no rotation.
- No screen reader, no magnifier: this item is about input.
