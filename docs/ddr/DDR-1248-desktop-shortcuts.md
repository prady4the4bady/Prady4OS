# DDR-1248: the desktop takes shortcuts, not letters

**Status:** design. **Builds on:** DDR-992 (a chord is not text), DDR-1147 section 1.5
(Super+M asks first), DDR-1152 (two key queues), DDR-1245 (input help, keyboard on the
screen). **Checklist:** C4.5, input.

## 1. The defect

The compositor reads each typed character and takes eight letters for itself, whatever
window has the focus (`user/compositor.c`, the loop over `SYS_INPUT_POLL`):

| Letter | Effect |
|---|---|
| `q` | the desktop ends |
| `p`, `b` | the machine powers off, restarts |
| `z` | the machine sleeps |
| `s`, `m` | Sovereign or Manual mode at once |
| `r`, `k` | all minimized windows come back; the test speed of the day cycle |

They began as hooks for gates. With a terminal on the desktop (DDR-1027) they are in the
way of all typing: `ps`, `mkdir` and `exit` cannot be typed, and the first `p` turns the
machine off. `s` is worse than a nuisance: in Sovereign mode the agents' actions are
approved without asking, and DDR-1147 made Super+M ask first for that reason. The plain
`s` never asked.

Two more defects are in the same loop:

- **The answer to a question reaches the window.** Super+M, Enter: the loop takes Enter
  from the queue of key events, but the same Enter is also in the queue of characters and
  goes to the window. A terminal runs the line that was being typed.
- **Shortcuts and text are in two queues,** so their order is lost. Characters typed after
  Alt+Tab can go to the window from before it.

## 2. Shortcuts

All with the Super key, which types nothing (DDR-992). The eight letters are ordinary text.

| Keys | Effect | Asks first |
|---|---|---|
| Super+M | the other mode | yes, as before |
| Super+Q | end the desktop | yes |
| Super+P | power off | yes |
| Super+B | restart | yes |
| Super+Z | sleep until the power button | no: nothing is lost |
| Super+R | all minimized windows come back | no |
| Super+K | test speed of the day cycle | no |

Alt+Tab and Ctrl+Alt+T stay. There is no key that sets one certain mode; Super+M toggles.

A shortcut counts once for each press. A held key repeats (the keyboard sends it again),
and a repeated Super+K or Super+Z would act again and again.

**Sleep.** What was typed between Super+Z and the sleep is dropped on waking. Otherwise a
second Super+Z, typed because nothing seemed to happen, would put the machine to sleep
again as soon as it wakes.

## 3. The question

Until now the question of Super+M was a line on the serial console; nobody at the screen
saw it. Now a box shows it: in the middle of the first output, at a third of its height,
360 by 72 pixels (less on a narrower screen), a frame in the accent's color, the question
and `Enter: yes    Esc: no`. It is painted by `present()` after the keyboard on the screen
and so lies above everything.

- Enter does it. Esc and every other key close the question; a different shortcut closes it
  and acts itself.
- After 10 s it closes by itself. The time starts when the box is on the screen. Before,
  an expired question stayed until the next key.
- While it is open no key reaches a window, neither the answer nor the key that closes it.
  Modifier keys do nothing.

The lines `PRADYOS_MODE_CONFIRM` and `PRADYOS_SUPERKEY_TOGGLE` stay as they are.

## 4. One queue

The desktop takes its text from the events (`SYS_KEY_POLL`), whose field `ascii` has the
character: a press without Ctrl, Alt and Super. So text and shortcuts keep their order, and
Alt+Tab changes the window for the very next key.

The queue of characters stays for other programs. The desktop empties it and throws the
characters away, so that they are not left for a program that reads it later.

**Limit.** The event queue holds 127 events, a press and a release each, against 255
characters before. The desktop has to be stopped for 64 key strokes to lose one.

## 5. The windows stay

Found while writing the test for Super+M. The mode change, the change of the day's colors,
its announcement, a change in the list of agents, a click on an agent's card and a click
beside all windows painted the desktop without its windows and showed that. The windows
came back only when one of them moved, opened or closed, or the focus changed: an agent
that started made all windows vanish. All of them now repaint the whole scene, as
minimizing and dragging do.

## 6. What this does not do

- The box is not a button: with a finger or a mouse, Enter and Esc are on the keyboard on
  the screen.
- Shortcuts cannot be changed, and no list of them is shown.
- Super+Q still ends the desktop with nothing after it. A login screen is not part of V1's
  checklist item.

## 7. Gates

The gates that pressed the letters press the shortcuts: `smoke-compositor`, `smoke-motion`
(Super+M, Enter), `smoke-poweroff`, `smoke-reboot` (with Enter), `smoke-wmmin` (Super+R),
`smoke-cadence` (Super+K). Their assertions do not change. `smoke-superkey` still sends its
plain `m`, which must now do nothing. `smoke-screenkeys` types all letters, not all but
eight, and changes the mode with Super, M and Enter on the screen.

New: `smoke-shortcuts` (`tools/ci/shortcheck.py`): the desktop with its three test windows,
real keys through QEMU, screen pictures, and QEMU's own events for the sleep. The window
BETA has the focus and prints each character that it gets.

| Arm | What must hold |
|---|---|
| C1 | `smqpzbrk` and the rest of the alphabet reach the window, in order; the desktop does nothing |
| C2 | Super+Q shows the box: frame, inside, writing. Esc: the box is gone, the desktop lives, the window got nothing |
| C3 | Super+M, Enter: the mode changes; the window did not get the Enter, and is still on the screen |
| C4 | Super+P, then `x`: closed, and the window did not get the `x`; the next `y` it gets |
| C5 | Super+B and no answer: closed after 10 s, not before 9 s; Enter then reaches the window |
| C6 | Alt+Tab and `w` in one go: the other window gets the `w` |
| C7 | Super+K held, five presses without a release: one time; again after a release |
| C8 | Super+Z twice in one go: one sleep; after the wake-up the desktop goes on |
| C9 | Super+Q, Enter: the desktop ends |

| Mutant | Change | Arm |
|---|---|---|
| SC1 | the letters act again without Super | C1 |
| SC2 | the box is not painted | C2 |
| SC3 | Esc does it | C2 |
| SC4 | the picture is not restored when the question closes | C2 |
| SC5 | Enter as an answer goes to the window too | C3 |
| SC6 | the key that closes a question goes to the window | C4 |
| SC7 | no closing by time | C5 |
| SC8 | text goes to the window that had the focus before Alt+Tab | C6 |
| SC9 | a held key repeats a shortcut | C7 |
| SC10 | nothing is dropped on waking | C8 |
| SC11 | the question is asked, and Enter does nothing | C3 |
| SC12 | the mode change paints the desktop alone | C3 |

QEMU only, not verified on real hardware.
