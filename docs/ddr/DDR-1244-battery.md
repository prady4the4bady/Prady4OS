# DDR-1244: the battery, and an interpreter for the firmware's AML

**Status:** P1 built, P2 design. **Checklist:** C4.5, "power management, suspend, battery".
**Builds on:** DDR-746 (ACPI tables), DDR-1243 (`SYS_POWER`).
QEMU (TCG) only, not verified on real hardware.

## 1. Why an interpreter

A PC has no standard register that says how full its battery is. The firmware
brings a small program for it, in a byte code (AML) in its ACPI tables: the
method `_BST` of the battery's device returns the state, `_BIF` or `_BIX` the
size. On nearly every notebook these methods read an embedded controller. So the
kernel needs an interpreter for AML and a driver for that controller.

It is written here, not taken over: ACPICA is several times larger than the rest
of the kernel's size budget, and only a part of AML is needed. What is not known
ends the one evaluation that needs it, not the kernel.

## 2. Parts

| Part | Content |
|---|---|
| P1 | the interpreter, the embedded controller, batteries and mains, `SYS_POWER`'s op 2, gate `smoke-battery` |
| P2 | `\_PTS` and `\_WAK` around a sleep, the battery on the desktop |

## 3. The interpreter (`kernel/acpi/aml.c`)

**Input** is the DSDT and every SSDT. Each table's checksum must be right.

**One thread** (`acpi`) does all evaluations, one after another. Others give it a
request and sleep until the answer. So AML never runs with a lock held or with
interrupts off, may sleep, and its mutexes never have to wait. Its own thread
also has its own kernel stack.

**Names** form a tree; an object is an integer (32 bits when the DSDT's revision
is below 2, else 64), string, buffer, package, reference, field, region, method,
device or mutex. Objects are counted and freed.

**Supported:** all of ACPI 6's arithmetic, logic, comparison, strings, buffers,
packages, references, `If`, `Else`, `While`, `Break`, `Continue`, `Return`,
fields (plain, index, bank, buffer fields), `Sleep`, `Stall`, `Timer`, `Acquire`,
`Release`, `Match`, `Mid`. `Notify` does nothing. **Not supported:** `Load`,
`LoadTable`, `Unload`, `DataTableRegion`, events that somebody must signal.

**Regions:** system memory, I/O ports, PCI configuration, embedded controller.
Others (SMBus, GPIO) are an error.

**It is the firmware's program, but with limits:**

- Memory that the memory map calls usable is the kernel's. A region that touches
  it is an error. The firmware's own data lies in areas marked as reserved.
- Some I/O ports are the kernel's as well: DMA, interrupt controllers, timer,
  clock chip and PCI's address and data port. An access to them is an error.
- A page of memory that a region needs is mapped once, uncached, and stays mapped
  (at most 256 pages), so no other CPU ever has an old mapping of it.
- An evaluation ends with an error after 200,000 operations, after 5 s, when it
  holds more than 256 KiB, when calls are nested deeper than 16, or expressions
  deeper than the stack allows (measured at each step, not counted; 4 KiB stay
  free, since interrupts use the same stack).
- Every length in the byte code is checked against the block that contains it,
  every index against its object.

**Compared with Intel's `acpiexec`** (version 20230628), 49 methods with about 150
results are the same with 32 and with 64 bits. One difference is on purpose: a store to
`DerefOf (Local0)` works here, as the specification says; Intel's program refuses it.

**Size:** compiled with `-Os` (26 KB; 45 KB without, as the rest of the kernel) and
without jump tables, whose addresses would not fit into the table for KASLR.

**At boot,** after the tables are loaded: `\_SB._INI`, then for each device whose
`_STA` says present or functioning its `_INI`; then, for each embedded
controller, `_REG(3, 1)`. `_OSI` says yes to the names of Windows up to
"Windows 2015", as other systems do, since firmware often leaves out what an
unknown system could not use.

The kernel's own search for `\_S3_` and `\_S5_` stays: power-off must work on a
machine whose AML this interpreter cannot read.

### 3.1 The relocation table was full

KASLR's table has a fixed place of 8,192 bytes (DDR-1179). Each absolute address in
the kernel needs an entry of one to three bytes. With this part the `LOCKDEP=1`
kernel's table no longer fits: with P2 it had 8,342 bytes. The place is not made
larger, since KASLR is not to be changed here.

Instead `kernel/main.c`, the file with the most entries (1,324), is compiled so that it
finds its data relative to its own position (`-fpie -fdirect-access-external-data`).
Only 27 of its entries stay. The table's format, its place, the loader and the
kernel's position are the same; the build still proves the table complete by linking
the kernel at a second address. For P2's kernel: 6,778 of 8,192 bytes with `LOCKDEP=1`,
6,467 without. The rest of the kernel could follow: in a trial with all of its files,
504 of 5,411 entries of the common kind were left.

(Jan 2: IPv6 with lwIP's checks on needs this too, so it is now done there, by DDR-1239
section 12a. The numbers above are those of the time.)

## 4. The embedded controller (`kernel/acpi/ec.c`)

Found as the device `PNP0C09`; `_CRS` gives its two ports. A read is: wait until
the input buffer is empty, command 0x80, wait, address, wait until the output
buffer is full, read. A write is the same with 0x81. Each wait is at most 500 ms,
in steps that sleep; then the access is an error. Bytes that lie around from
before are read away first. No burst mode, no events.

If the controller's `_GLK` is not zero, or a field asks for it, the global lock
that the firmware shares with the system is taken around the access.

## 5. Batteries and mains (`kernel/acpi/battery.c`)

Devices `PNP0C0A` (at most 4) and `ACPI0003` (mains). `SYS_POWER` gets:

| Op | Call | Result |
|---|---|---|
| 2 `POWER_BATTERY` | `(n, struct battery_info *, size)` | 0; `-ENODEV`: there is no battery device `n`; `-EIO`: the firmware's method failed |

```c
struct battery_info {
    unsigned int present;       /* 0: the bay is empty */
    unsigned int mains;         /* 1: plugged in, 0: not, 2: unknown */
    unsigned int state;         /* bits: 1 discharging, 2 charging, 4 critical */
    unsigned int percent;       /* 0 to 100, 255: unknown */
    unsigned int minutes;       /* until empty or full, ~0: unknown */
    unsigned int unit;          /* 0: mW and mWh, 1: mA and mAh */
    unsigned int rate, left, full, design;      /* ~0: unknown */
    unsigned int millivolt;
};
```

Anyone may ask, as for op 0. An answer is kept for one second, so that a program
that asks in a loop cannot keep the controller busy.

A battery without a `_STA` cannot be taken out: it is there.

`percent` is `left` of the last full charge, or of the design capacity when that
is not known. The firmware's value 0xFFFFFFFF means "unknown" and stays that.

**During a suspend** (DDR-1243 section 10.1) the thread `acpi` must not stand still
in the middle of an access: its driver entry says -1 while it works.

## 6. Gate `smoke-battery`

QEMU has no battery. But it adds a table that one gives it (`-acpitable`), and
AML reads ports. So the gate brings its own table, `tools/ci/battery.asl`, with
an embedded controller whose data port is that of a serial port (0x2E8) and whose
status port is the line status of the same serial port (0x2ED). Bit 0 means "a byte
is there" in both, and bit 1 is zero as long as no byte is lost. The other end of
the line is the checker: it gets the address and answers with the value. So the
values come from outside the machine, over the same path as on a notebook.
The command bytes 0x80 and 0x81 go to a port that ignores them; the checker reads
them in QEMU's trace and compares their number with the reads and writes that
arrived. **What this cannot show:** what a real controller does with time.

The compiled table is in the tree as hex text, since the CI machines have no ASL
compiler. A test program asks; the checker changes the controller's values.

| Arm | Checks |
|---|---|
| B0 | an ordinary boot, QEMU's own tables: loaded without an error, `-ENODEV`, and `\_S3_` in the tree is what DDR-892 found |
| B1 | the values of a battery that is being used: all fields |
| B2 | the mains is plugged in: the same call now says charging, and `minutes` until full |
| B3 | the battery is taken out: `present=0`; it is put in again |
| B4 | the controller does not answer: `-EIO` in less than 5 s, and the machine lives; it answers again, after a late answer to an old question: values. The commands in the trace fit the reads and writes, and a written value arrives as it was |
| B5 | a method that never ends: `-EIO`, and the next call works |
| B6 | a method that writes to the kernel's memory: `-EIO`, the memory is unchanged |
| B7 | a method that calls itself without end, one with a buffer of 1 GiB and one with a wrong length: `-EIO` each |
| B8 | the self-check: a method compares 154 results of the small calculations with Intel's, and the battery "rate" and "left" are the numbers of right and wrong ones |
| B9 | a program without rights gets the same values; wrong sizes and pointers are refused |

**On the build machine,** as part of the same gate: the interpreter is compiled for
the host with the address and undefined-behaviour sanitizers. The results of the gate's
table with 32 and with 64 bits are compared with Intel's (`tools/ci/battery.ref`, made by
`battcheck.py ref`). Then it gets the same table in 5,000 versions for each width with
random bytes changed or the end cut off. It may refuse them. It may not touch memory that
it does not own, it has to come to an end, and all its memory has to be free again.
Six planted errors (a read behind a length, a block, a number, a buffer field; a use
after free; a leak) were each found within 3,000 versions.

## 7. Mutants

| Mutant | Change | Red on |
|---|---|---|
| BA1 | `left` and `full` exchanged | B1 |
| BA2 | an answer is kept for ever | B2 |
| BA3 | `_STA` is not asked | B3 |
| BA4 | the wait for the controller has no end | B4 |
| BA5 | operations are not counted, and time is not looked at | B5 |
| BA6 | a region in usable memory is allowed | B6 |
| BA7 | neither the call depth nor the stack is limited | B7 |
| BA8 | a field that crosses a byte loses its upper bits | host test |
| BA9 | `While` ends after its first round | host test |
| BA10 | a block's length is not checked against the block around it | host test |
| BA11 | the size of `struct battery_info` is not checked | B9 |
| BA12 | only the DSDT is loaded | B1 |
| BA13 | an old answer is not read away | B4 |
| BA14 | the commands for read and write are exchanged | B4 (trace) |
| BA15 | `mk_bytes` does not look at the size before it adds 1 | host test |
| BA16 | `store_node` does not hold the old object and does not look whether it was replaced | host test, first hostile table |
| BA17 | an access to a field is not counted | host test, second |
| BA18 | the old check for a region at the end of the address space | host test, third |

## 8. Limits

- Events: a change is seen when somebody asks. No SCI, no `_Qxx` methods. Some
  firmware updates its values only in those.
- No action when the battery is nearly empty; that is for a program.
- `Load` is not there: a table that is loaded by AML is not seen.
- Everything about real embedded controllers is not verified.

## 9. P2: the firmware's part in a sleep, and the battery on the desktop

### 9.1 `\_PTS` and `\_WAK`

A notebook's firmware may have something to do before a sleep and after it. ACPI
gives it two methods. `power_sleep` (DDR-1243) runs them on the thread `acpi`:

| When | Method |
|---|---|
| after the files are written, before the threads are held | `\_PTS(3)` |
| after the threads run again, also when the sleep did not happen | `\_WAK(3)` |

A method that is not there is no error. One that fails is reported on the console,
and the sleep goes on, as in other systems: a machine that refuses to sleep because of
an error in its firmware would be worse. From `\_PTS` to the end of `\_WAK`, nothing
else is evaluated: a question about the battery waits until then.

### 9.2 An answer without waiting

An answer from the controller can take seconds when the controller is broken. The
desktop must not stand still for that. So `SYS_POWER` gets one more operation:

| Op | Call | Result |
|---|---|---|
| 3 `POWER_BATTERY_SEEN` | as op 2 | the last answer that is known, at once; `-EAGAIN`: none yet. When it is older than one second, the thread `acpi` is told to get a new one |

### 9.3 The desktop

The compositor asks every 2 s and shows the first battery that is present, in both
of its layouts, at the right end of the first screen's top line: a symbol whose
filled part is as wide as the battery is full, and the number. The filled part is
red at 10 % or less while the battery is being used. A bolt-like bar on the left says
that the mains is there. No battery: nothing is drawn. Unknown values: the empty
symbol.

### 9.4 Arms and mutants

| Arm | Checks |
|---|---|
| B10 | a sleep of 2 s: the checker's controller gets the note of `\_PTS(3)` before QEMU says that the machine sleeps, and that of `\_WAK(3)` after it woke up, each once; the battery's values come again afterwards |
| B11 | the desktop: screenshot, the symbol's filled part and the mains bar are exact at 87 % with mains |
| B12 | the same at 8 % without mains: another width, red, no bar |
| B13 | the controller goes silent: each of the compositor's questions is answered in less than 400 ms (one unanswered read takes 500), and the symbol becomes empty |

| Mutant | Change | Red on |
|---|---|---|
| BB1 | `\_PTS` is not run | B10 |
| BB2 | `\_WAK` is run before the sleep | B10 |
| BB3 | the compositor uses op 2 | B13 |
| BB4 | an old answer does not ask for a new one | B12 |
| BB5 | the filled part is computed from 90 instead of 100 | B11 |
| BB6 | the colour does not depend on the value | B12 |

## 10. A buffer whose size wraps round (found by the fuzzer of DDR-1264)

`Buffer (Ones) { 1, 2, ... }` in a table of revision 2 has a size of 2^64 - 1. `mk_bytes` asks for
one byte more than the size, for the zero behind a string. The sum wraps to 0, the limit on the size
sees 0, and a block for nothing comes back. Then the bytes behind the size are copied into it: a
table can write up to its own length over the kernel's heap.

The host fuzzer found it after 2 minutes, by changing 8 bytes of the test table. The changes of the
host test here had not met it: they set single bytes, and this takes the opcode `Ones` or eight of
them.

Change: `mk_bytes` refuses a size of `BYTES_MAX` or more before it adds anything. The table then ends
where a buffer of 2 GiB ends it today: loading stops at that place with `-ENOMEM`, and the names
before it stay.

Gate: `smoke-battery`, host part: a table of revision 2 with this buffer ends with `load=-12`, and the
sanitizers say nothing. On the code before the change they report a write of 9 bytes past the block.
Mutant BA15.

## 11. Three more, found by reading on 2027-01-02

Each was shown on the host before the change, with `tools/ci/hostile.asl`. Nobody but the firmware
can use them.

1. **Use after free in `store_node`.** It remembers the object that a name has, then converts the new
   value, then writes to the remembered object. The conversion may read a field, a field of a PCI
   device calls `_ADR`, and that method may replace the object of the very same name. The remembered
   one is free then. The sanitizer: `heap-use-after-free` in `store_node`.
   Change: the object is held during the conversion. If the name has another one afterwards, the
   store is an error (`-EINVAL`).
2. **An evaluation without an end.** Section 3 promises 200,000 operations or 5 s. Accesses to fields
   were not counted. An index field whose data is an index field takes 8 accesses for each of its
   own, and the stack allows many levels: `NEST` needs 8^9. The thread would be busy for hours, and
   whoever asks for the battery would wait as long, without an end by SIGKILL.
   Change: each access is an operation, and the time is checked at each.
3. **A region at the end of the address space.** The check for a sum that wraps round compared with the
   wrong number: base `0xFFFFFFFFFFFFFFFC` passed. For PCI configuration space the next check adds the
   size too, wraps as well, and the access goes to the 4 bytes in front of the device's page. Memory and
   I/O ports are checked again behind it. Change: the sum is checked before it is made.

Gate: `smoke-battery`, host part, one process for each: `-22`, `-110`, `-34`. Mutants BA16 to BA18.

## 12. With more than 1 GiB of memory (2027-01-02)

The firmware's tables lie above 1 GiB there, and the interpreter's loader passed over each of them:
no battery, and no `\_S5_` method either. DDR-1278 maps the tables when they are read, and since
then `acpi_dsdt` and `acpi_table` go through it. The loader asks how many tables there are
(`acpi_tables`) and passes over one that cannot be read instead of ending there.

Gate: `smoke-battery`'s first boot with a battery has 2048 MB, the one without keeps 128 MB. Mutant
BA19: the loader refuses tables above 1 GiB, as before (B1, and `errors=0 s3=1 ec=1 batteries=3`).
