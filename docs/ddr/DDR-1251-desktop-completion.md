# DDR-1251: desktop completion (C6.1)

Status: designed. Built in four pull requests, in this order. Each one's section is
completed before its code is written.

| Part | What | Gate |
|---|---|---|
| P1 | the agents' cards show graphs: processor time, memory, actions; partial repaint | extends `smoke-agentpanel` |
| P2 | Manual's taskbar has the real windows; tiles grow under the pointer | new arms with the display checker |
| P3 | the DAY mesh of the Horizon moves | extends `smoke-horizon` |
| P4 | the switch between the modes takes a fixed time and leaves nothing behind | extends `smoke-mode` |

## 1. What there is

- A card (200 x 36) shows an agent's name, a square for its state and at most four
  dots for its actions. `SYS_AGENT_METRICS` gives more than that: `run_ticks`,
  `mem_used` and `actions` for each of the eight places.
- Every change paints the whole screen. A boot paints 30 whole frames before its loop
  starts (DDR-1029), about half a second each in the emulator at 1280 x 800. Eight
  graphs that change each second cannot be done that way.
- The compositor is compiled without optimisation and is part of `kernel.bin`. With
  `LOCKDEP=1` 16,728 B are left below the size limit at the top of the stack.

## 2. P1: graphs in the cards

### 2.1 Room

`user/compositor.c` is compiled with `-Os`, as `printd` and `vmm` are. Measured on
`86eca7cf` before anything else changed: the program is 107,400 B without and 84,776 B
with it, 22,624 B less (`-Oz` 85,216 B, `-O2` 104,800 B). It has fewer instructions to
execute for each pixel too; how much time that saves is not claimed, since the only
clock at hand is an emulator's.

### 2.2 Partial repaint

`repaint(rect)` paints the scene again in one part of the screen: desktop, windows,
dock, on-screen keyboard and question box, in the usual order, and shows that part.

- One rectangle, `g_clip`, limits every primitive: `put_px`, `blend_px`, `fill_rect`,
  the glow, the horizon band and the copying of a window. The loops are cut to it, so
  that the cost follows the part and not the screen. Outside `repaint` it is the screen.
- **A part must hold every blurred area that it touches as a whole**, since the blur
  reads the pixels next to those it writes. P1 only repaints single cards, and cards do
  not touch each other. `blur_rect` does nothing outside the part.
- **A partial repaint shows the same moment as the last whole frame.** The particles
  and their phase move on only with a whole frame. Otherwise a card would show stars
  where the pixels around it do not.
- If the display refuses the part, the whole screen is shown, as in DDR-1242.

### 2.3 What is measured

Each second, by the vDSO clock, one call reads all eight places. For each the last 24
samples are kept:

| Graph | Value of a sample | Height, of 14 lines |
|---|---|---|
| processor | ticks run since the last sample, as a part of the time since then | 14 is 100 % |
| memory | `mem_used` | 14 is the smallest power of two, from 64 KiB on, that holds the greatest sample of all eight |
| actions | actions submitted since the last sample | 2 lines each, at most 7 |

- The time between two samples is measured, not assumed: a sample that comes late
  covers a longer time and is divided by that.
- A new agent in a place (another pid) starts from zero. Its first sample is what it
  did since it was started. What the one before did between the last sample and its end
  is lost if both happen within one second.
- When an agent ends, the kernel keeps its last count of ticks (DDR-735), so that its
  last part of a second is still drawn. After that it adds nothing and the graph runs
  out to the left.
- `mem_used` counts what an agent maps itself (DDR-1225), not its program and stack. A
  graph at zero says exactly that. No number is made up for it.
- A value above zero is at least one line high.

### 2.4 The card

Size, place and the state's square do not change; a click on a card starts its agent as
before (DDR-713), and other gates look there. The name moves up to line 5 and the dots
to line 8. Below are the graphs from line 19 to 32, each 48 wide with 2 pixels for a
sample, at 10, 62 and 114: processor green, memory blue, actions amber. The newest
sample is at the right. A dim line under each shows where zero is.

After a sample only the cards are painted whose graphs look different. An agent that
does nothing costs nothing.

### 2.5 A test agent with a known load

No existing agent maps memory or runs for more than a moment. `agent_base` gets one more
behaviour chosen by its task, beside those of DDR-1170 and DDR-1171: `load`.

1. It maps 1 MiB and computes for 6 seconds.
2. It maps 2 MiB more, submits three actions and sleeps for 6 seconds.
3. It gives the 2 MiB back and begins again, without end.

It has to repeat: the daemon starts it long before the desktop's loop takes its first
sample. A graph covers two whole rounds.

The gate starts it through `/etc/aether/config` on its own SFS root (`task=load`,
`slot=1`: there are stars behind that card), as a person would configure an agent.

### 2.6 Gate

`smoke-agentpanel` keeps its boot and gets a second one with four processors, a GPU of
1280 x 800, the clock at half past midnight (`QEMU_RTC`, new in `boot_test.sh`) and that
configuration. `tools/ci/panelcheck.py` reads the graphs back from
the emulated display and knows nothing but the load above.

| Arm | Claim |
|---|---|
| G1 | processor: 5 to 7 columns next to each other of at least 7 lines, then 5 to 7 of at most 2 |
| G2 | memory: 5 to 7 columns of 4 lines, then 5 to 7 of 11, then 4 again; and in six pictures over a whole round (12 seconds) both heights are there and at most one column has another one |
| G3 | actions: in one round the columns together are 6 lines high, and they are where the memory grows (one column more or less) |
| G4 | the other seven cards show empty graphs |
| G5 | the graphs move one column to the left each second: two pictures 4 seconds apart |
| G6 | between those two pictures no pixel differs that has no graph's color in either |
| G7 | a click on another card starts its agent, and that card gets one action and at most 2 columns of processor time; the same again with a second click |
| G8 | a window whose content is moved over a part of the busy card stays on top while the graph beside it goes on |

G2 asked for one such picture at first, and AP3 stayed green: a scale that follows the
newest sample is the right one for as long as the newest sample is the greatest, which is
half of the time. So the pictures cover a whole round. One column may be another height
because a sample can fall into the moment in which the memory is taken.

G6 rests on §2.2: the scene is at rest, so every other pixel must be the same byte. At
NIGHT there are stars behind the cards, so a phase that moved on, or a whole frame
instead of a part, shows there.

| Mutant | Change | Red |
|---|---|---|
| AP1 | processor: the ticks since the start and not since the last sample | G1 |
| AP2 | the time since the last sample taken four times too long | G1 |
| AP3 | memory: every card has its own scale from its newest sample | G2 |
| AP4 | actions: the total and not the difference | G3 |
| AP5 | a sample at every frame and not at every second | G1 or G5 |
| AP6 | every card shows the graphs of the loaded place | G4 |
| AP7 | the repaint moves the particles on | G6 |
| AP8 | the partial repaint leaves the windows out | G8 |
| AP9 | a new pid keeps the old counts | G7, at the second click |

Not covered by an arm: that a part holds the whole card. A part that cuts one would be
wrong in the same way each time, so two pictures would agree. It holds because the only
caller passes whole cards.

AP8 first stayed green: the window's content lay over a card whose numbers did not change
and which was therefore never painted again. The window now covers the busy card.

### 2.7 Limits

- No frame rate and no smoothness is claimed.
- Without a GPU that shows the pointer itself, a software pointer inside a card is
  painted over until the next event, as every whole frame already does.
- An agent with several threads can use more than one processor; the graph stops at
  100 %.
- QEMU only, not verified on real hardware.

## 3. P2: the taskbar

### 3.1 The tiles

Both modes have one row of tiles, 96 wide, with one number for each question: how many,
where, and which is under a point. What is drawn and what takes a click cannot differ,
since both ask the same functions, as before (DDR-1008).

| | Sovereign | Manual |
|---|---|---|
| A tile for | each hidden window | **every window** |
| Order | by number | by number |
| Place | from the left edge, 24 high | on the bar, from the start button on, 18 high |
| The last one ends | at the right edge | before the sign of the on-screen keyboard |

- Manual showed up to four grey boxes with the word "Window", whatever was open, and
  the dock's tiles over its bar and start button. DDR-1008 records the first as not
  done. Both end here.
- In Manual the window with the focus has a line in the accent's color under its title,
  and a hidden one is dimmed.
- A click in Manual: a hidden window comes back, to the front and with the focus. One
  that is shown but has no focus gets both. The one with the focus is hidden.
- The tiles are drawn above the windows in both modes, so that no window hides them.
- `PRADYOS_WM_DOCK` keeps its form and its meaning: the hidden windows and where their
  tiles are, now in Manual too, where that is another place. All of Manual's tiles are
  published as `PRADYOS_WM_BAR` when a window, its state or the mode changes.

### 3.2 Growing

The tile under the pointer grows to 150 %, those beside it to 125 %, upwards from the
lower edge. They shrink again when the pointer leaves. A tile changes by 50 % of its size
in 160 ms **by the clock**: the size follows from the time that has passed, and a slow
machine shows fewer steps, not a longer movement.

- **The places that take a click do not change**, so a tile does not run away from the
  pointer, and what is published for the gates stays true.
- **The other tiles move aside**, so that no name is covered; the grown one stays over
  its own place. The row keeps a tile's room at its right end for that. At the left end
  there is none: there the smaller tile lies under the greater, and its name begins where
  it is not covered. (The first version left every tile around its own middle. All arms
  were green, and the picture showed one tile over the other's name.)
- The greater tile is drawn over the smaller one. From 125 % on its title is in the
  larger font.
- Only the strip that the tiles can reach is painted, with `repaint`, and only if a
  tile's size in pixels has changed. The strip holds each tile as a whole (2.2).
- When a tile has reached its full size: `PRADYOS_WM_BIG id= x= y= w= h= ms=`, where
  `ms` is the time since the pointer came to it.
- Nothing grows while a window is moved or sized, a question is open or the on-screen
  keyboard is shown.

### 3.3 Gate

`smoke-taskbar`, new, with the display checker's helpers: four processors, 1280 x 800,
at night. ALPHA and BETA are the windows of `surfacetest`.

| Arm | Claim |
|---|---|
| T1 | Sovereign, both hidden, pointer on the first tile: in the picture it is 144 x 36 and the second 120 x 30, on the same lower edge, 4 pixels beside it |
| T2 | the pointer leaves: every byte of the picture is as it was before |
| T3 | it took between 160 ms and 2 s by the machine's clock |
| T4 | the pointer goes 4 pixels into the second tile's place, which the first one, grown, covers: the second grows, and a click there brings back its window and leaves the other hidden |
| T5 | Manual: exactly two tiles, with the names of the two windows; the line under the one with the focus, the other is dimmed if it is hidden; where the third grey box was, the bar is empty; the start button is whole |
| T6 | Manual: a click hides the window with the focus, a second one brings it back, one on the other tile gives that one the focus |
| T7 | Manual: the tile under the pointer is 144 x 27 |

| Mutant | Change | Red |
|---|---|---|
| TB1 | the tiles beside the pointer's do not grow | T1 |
| TB2 | a tile grows downwards from its upper edge | T1 |
| TB3 | a tile does not shrink again | T2 |
| TB4 | the places that take a click follow the size that is drawn | T4 |
| TB5 | full size at once | T3 |
| TB6 | a click brings back every window | T4 |
| TB7 | Manual shows the hidden windows only | T5 |
| TB8 | the dock is drawn in Manual as in Sovereign | T5 |
| TB9 | a click in Manual only ever raises | T6 |

### 3.4 Limits

- The focus stays with a window that is hidden until another gets it, as before; in
  the bar it is then dimmed and has no line.
- More windows than fit have no tile. Alt+Tab still reaches them, and Super+R shows all.
- The start button has no menu. The checklist does not name one, and DDR-1147 has it as
  a later part.

## 4. P3: the mesh

### 4.1 The movement

DAY has three glows (DDR-716) that stand still. Each now goes around the place where it
stood: on a circle with a radius of 1/16 of the picture's width, once in 20 seconds. The
second is a third of the round behind the first, the third a third behind the second. So
they come closer and part again, and the colors between them change.

- Where they are follows from the clock (the time since the start modulo 20 seconds), not
  from the number of frames. The compositor has no sine: a table of a quarter round in
  four steps, with straight lines between them, is less than 2 % of the radius off.
- **A partial repaint shows the moment of the last whole frame** (2.2), as it does for
  the particles.
- The bands of DAWN and DUSK and the nebulas of NIGHT stay as they are. Manual has no
  backdrop.

### 4.2 What it may cost

A step is a whole frame. That is much work for a background, so it is limited twice:

- **A tenth of the time**: the next step comes after ten times what the last one took, and
  not before 50 ms.
- **No slow steps**: after three in a row of more than 250 ms the mesh stands still for the
  rest of the session, and `PRADYOS_MESH still ms=` says so. A step delays every key and
  click by its own length. Three, because one can be slow for a reason that passes.

There is no step while a window is moved or sized, a question is open or the on-screen
keyboard is shown.

### 4.3 Gate

`smoke-horizon` keeps its boot and gets a second one: four processors, 800 x 600, the
clock at 10:30, so DAY. `tools/ci/meshcheck.py` computes from the numbers in DDR-716 and
4.1 what the background has to be at 252 places, for each of 400 moments of a round, and
looks for the moment that the picture shows.

| Arm | Claim |
|---|---|
| Z1 | five pictures 5 seconds apart: each is one moment of the round, at every place within 6 of 255 |
| Z2 | from one to the next that moment goes on by a quarter of the round, 3 seconds more or less |
| Z3 | in a round there were at least 8 steps, and they took at most 15 % of the time: `PRADYOS_MESH steps= ms= of=` after each of the first eight rounds |
| Z4 | Manual: two pictures 5 seconds apart are the same, and in 22 seconds no round is counted |
| Z5 | back in Sovereign Z1 and Z2 hold for two pictures |

| Mutant | Change | Red |
|---|---|---|
| ME1 | the glows stand still | Z2 |
| ME2 | all three go in step | Z1 |
| ME3 | the place follows the number of steps | Z2 |
| ME4 | the next step comes at once | Z3 |
| ME5 | steps are made in Manual too | Z4 |

By day a picture is now another one a moment later. Two gates compare whole pictures,
`smoke-taskbar` and `smoke-gop` (M1, M3). The first has its clock at night already, the
second gets it.

At 1280 x 800 a frame took 187 ms under TCG here, too near to the 250 ms of 4.2 for a test
that also runs on slower machines. Hence the small picture.

Not gated: that it stops after slow steps. Whether they are slow depends on the machine
that runs the test.

## 5. P4: the switch

### 5.1 The movement

`animate_toggle` painted eleven frames however long that took: a blink on a fast machine,
about two seconds under TCG at 1280 x 800. The accent's pulse (DDR-709) is now a curve
over **400 ms by the clock**: each frame shows the value of its own moment, so a slow
machine paints fewer of them, and the last one is always the exact end. The line says
how it went: `PRADYOS_TOGGLE_ANIM_OK frames= ms= .`

### 5.2 Windows that fill the screen

The free area differs: Sovereign keeps the agents' cards free, Manual the menu bar and the
taskbar. A window that was maximized in one mode kept its size in the other and covered
the taskbar there, or left a strip empty. Now each one is fitted to the new mode's area,
as after a change of the outputs (DDR-1242 section 7). Its own size, to which it goes
back, stays what it was. Other windows are not touched.

The new size is asked for before the pulse, so that its frames show it as soon as the
program has painted it.

### 5.3 Gate

`smoke-mode` keeps its boot and gets a second one (four processors, 1280 x 800, NIGHT)
with `tools/ci/switchcheck.py`. BETA is maximized in Sovereign first: 1024 x 760.

| Arm | Claim |
|---|---|
| S1 | in both directions the pulse has at least two frames and takes 400 ms, and at most what two and a half of its frames cost on top: the one that was begun before the end, and the exact last one |
| S2 | in Manual BETA is asked for 1024 x 720 and says that it has that size, and the taskbar's free part is not covered |
| S3 | back in Sovereign it is 1024 x 760 again |
| S4 | ALPHA, which is not maximized, is never fitted, and stays where it was |
| S5 | the maximize box then gives BETA the size back that it had in the beginning |

| Mutant | Change | Red |
|---|---|---|
| SW1 | windows are not fitted | S2 |
| SW2 | they are fitted to the mode that is left | S2 |
| SW3 | the pulse takes 2 seconds instead of 400 ms | S1 |
| SW4 | every window is fitted | S4 |
| SW5 | the size to go back to is overwritten with the fitted one | S5 |

## 6. Not in this DDR

Search bar, greeting, quick launch and network graph of DDR-1147 §7: they are not in the
checklist's C6.1. Icons and wordmark are C6.2, which the operator reviews by eye.
