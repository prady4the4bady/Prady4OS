# DDR-1264: Fuzzing (C9.2)

Status: design of part 1; parts 2 to 4 in outline. Date: 2026-12-29. Checklist: C9.2. Order of the
owner: #45, comment 6201619419, test and harden phase, items 2, 3 and 6.

## 1. What exists

- `smoke-syscallfuzz` (DDR-758): 3,000 calls with wrong numbers, or with one wild pointer in every argument of
  13 calls. It knows numbers up to 80; there are 164 now. No call ever gets as far as a second check.
- `smoke-net-fuzz`: 512 random frames. Nearly all fail at the first checksum.
- Mutated images for SFS and FAT32 in host tests, each written for one defect.

None of them knows whether an input reached new code. The item asks for that.

## 2. Parts

| Part | What |
|---|---|
| P1 | the engine, coverage in the kernel, system calls |
| P2 | parsers as programs on the host: ELF loader, SFS, FAT32, ext4 with its journal, partition tables, USB descriptors, ACPI byte code |
| P3 | the network stack inside the kernel, with well-formed packets as the start |
| P4 | long runs until nothing new is reached, with the hours, what was found, and what was not reached |

## 3. Part 1: system calls

### 3.1 Two halves

The parts are those of syzkaller. No code is taken from it.

- **The engine** (`tools/fuzz/`, C, runs on the host) knows the calls, makes and changes programs, keeps the ones
  that reached something new, restarts the machine after a crash, and repeats and shortens what crashed.
- **The executor** (`user/fuzzexec.c`, a test program) does what it is told and decides nothing.

They share memory: QEMU's RAM is a file (`memory-backend-file,share=on`), so the engine maps the machine's
memory and finds the common area by its mark. No driver, no copying, no waiting for a device. A machine that has
crashed can still be read, and the last program of each processor stands in the area.

### 3.2 The kernel for it: `SAN=fuzz`

`SAN=addr` with `-fsanitize-coverage=trace-pc` added: a call at the start of every basic block. Measured: 138 KB
more code, about 20 KB too much for the 1,900,544 B. Left without coverage are therefore the files that no
program reaches: start code (`smp`, `numa`, `pcie`, `fwcfg`, `probepack`, `install`), self-tests, ACPI (`aml`,
`acpi`, `acpi_os`, `ec`), drivers whose device the fuzzer's machine does not have (`ahci`, `e1000e`, `usb_*`), and
ciphers, whose path does not depend on what they are given. The parsers among them belong to part 2.

- The call does something only if the running thread is being measured and it is not in an interrupt. It writes
  the pair (this block, the one before) into the thread's list if the pair is new in this program; a bitmap of
  32 KiB per executor knows that.
- `SYS_FUZZ` (191) exists only in this kernel. `GET` copies the next program out of the shared area and `PUT`
  the result in, so no process of the fuzzer has that area in its memory, where a program could write to it.
  `ON` starts the measuring of the calling thread and gives it the authority that the program asks for, `RET`
  notes what a call returned, `OFF` ends it. `DOOR`, `AFTER_FREE`, `STUCK` and `KEEP` are mistakes on purpose for
  the gate (3.6). In every other kernel the number gives -ENOSYS.
- Never shipped, like the other three.

### 3.3 A program

Up to 16 calls. A call is a number and six arguments; an argument is a value, the result of an earlier call, a
word that an earlier call wrote into memory (a pipe's ends), or an address in the program's data. Data up to
4 KiB. The same thing as text, one call a line, is what is kept in the repository and printed for a crash.

`tools/fuzz/calls.txt` describes every call: `open(path, flags[...], mode) -> fd`. Kinds: number with a range or
a list, flags, length of another argument, path, address of a structure with fields, `fd`, `pid`, `socket` and so
on. The engine makes a value of the right kind most of the time and a wrong one sometimes. A gate checks that
every number in `kernel/syscall/syscall.h` is either described or in the list of left-out calls with a reason.

Left out: power off, restart, sleep, install (they end the machine or its disks as they should), and `SYS_FUZZ`.

### 3.4 Running it

- Four executors, so programs also meet each other. One processor for each QEMU and several QEMUs side by side
  give the most programs a second; four processors in one QEMU are used for a part of the long runs, because only
  there two calls really run at the same time.
- No other program is started, not even init. Init, the shell and the idle executors wait by yielding, and each
  such thread holds back a new process for up to a tick. Measured with one processor, a program with one call run
  64 times: 73 ms each with the desktop and the demos, 11 ms with nothing else, an idle executor that sleeps, a
  reaper that sleeps (this kernel only) and the idle loop of DDR-1261. Orphans go to the reaper.
- Each program runs in a child in a process namespace of its own, killed after 300 ms and with everything it
  started. Three kinds of child: root, user 1000, an agent. A fourth, with the sovereign's right, comes from its
  own list and is only for calls that nobody else may make.
- A program that reached something new is run three times more. What it reaches each time is kept; the program is
  then shortened call by call as long as it still does. The next 50 programs are changes of this one.
- Changes: insert a call, remove one, change an argument, join two programs, change bytes of the data, repeat one
  call up to fifteen times with a change each. The operation number that makes a line of `calls.txt` one variant of
  a call is never changed, or a harmless line turns into another one.
- Two pseudo calls, `store` and `load`, let a program write and read its own memory between two calls: a mapped
  page that nobody touches tests nothing.

### 3.5 What counts as a finding

- a panic, a line that no gate may see (`GLOBAL_FORBIDDEN`, with `[san] BUG`), a processor that stops;
- a child that is still there ten seconds after it was killed;
- memory: a program that leaves the machine with fewer free pages every time. It runs alone on the machine: 32
  times that do not count (they fill caches), 32 times that must lose at least one page, and 128 times that must
  lose at least 64. One ended process whose memory is not back yet is about 30 pages, so fewer runs gave false
  findings. A program that runs until its 300 ms are over is not checked: 192 runs of it would take a minute.

The engine then starts a fresh machine and runs the last eight programs of each executor, each alone and the newest
first, then all together, then shortens.
The result is a text program, or, if it does not come again, the four programs and the log.

### 3.6 Gate `smoke-fuzz`

| Arm | What |
|---|---|
| Z1 | a door behind six comparisons, one after the other, is found by its coverage within 20000 programs |
| Z2 | a use after free behind it is found, repeated on a fresh machine and shortened to the calls that are needed |
| Z3 | a child that cannot be killed is reported |
| Z4 | a call that keeps a page each time is reported, and `getpid` is not |
| Z5 | the programs kept in the repository run without a finding and reach at least as many blocks as written there |
| Z6 | every system call is described or left out with a reason |

Mutants: FZ1, new coverage does not keep a program (Z1); FZ2, coverage is not recorded (Z1, Z5); FZ3, a crash is
not repeated (Z2); FZ4, it is not shortened (Z2); FZ5, no limit for a killed child (Z3); FZ6, free pages are not
compared (Z4); FZ7, the kept programs stop after their first call (Z5); FZ8, a call without a description (Z6).

The search in the gate uses `tools/fuzz/gate.txt`, a few calls without files, and always the same first number for
its random choices. Four executors still meet in a different order each time. With seven different first numbers the
door opened after 3036 to 6716 programs.

Each of the six comparisons is of four bits. A door with four comparisons of eight bits stayed shut in all
three runs of 8000 programs. Before that it could not be opened by coverage at all: the compiler had made one
comparison of the four. The value is now read through `volatile`.

The gate does not look for new defects: random programs in a gate would make an unrelated change red. New ones
are found by the long runs of part 4. What they find gets a repair, a program in the repository, and a gate arm.

### 3.7 Limits

- QEMU without KVM is slow; the number of programs a second is written down with the hours.
- A defect that needs two processors at an exact moment is found by luck and may not come again. `SAN=race` is
  the tool for those.
- Coverage counts blocks reached, not values tried. Reaching a line proves nothing about it.

## 4. Part 2: parsers on the host

The kernel's own source files, compiled unchanged for the build host by gcc with address and undefined-behaviour
checks, coverage and reports of every comparison. No emulator: thousands of inputs a second instead of tens.

### 4.1 Targets

| Target | Kernel files | Input | What is run |
|---|---|---|---|
| `sfs`, `ext4`, `fat32` | the driver | a small valid volume with some bytes changed | mount, list, open, read, then changes (create, write, rename, link, truncate, remove, free space), unmount, mount again |
| `pdrive` | the driver | no disk | the same calls, as far as it has them; it may not hold more than its limit of 1 MiB |
| `part` | `blk_part.c`, `usb_vol.c` | the first sectors of a disk | the partition table |
| `elf` | `elf.c` | a program file with some bytes changed | `elf_build_image`, with an interpreter and without |
| `usb` | `usb_desc.c`, `usb_hub.c`, `usb_scsi.c` | the device's answers | every parser of an answer |
| `aml` | `aml.c` | byte code | load, then run every method |

### 4.2 Stand-ins

`tools/fuzz/host/` holds a disk in memory, page and heap allocators, and empty locks. Memory comes filled with
0xA5, because the kernel's allocators do not clear it either. Each page and each heap block is an allocation of its
own, so one byte too far is seen. The disk refuses an access outside itself, as the real drivers do.

An input may also name one allocation and one disk access that fail.

### 4.3 Input and changes

An input is a list of changed places on the base image, the calls to make, and the two failures. A disk image is far
too large to change blindly, so the engine changes only sectors that the driver has read with this input.

**Checksums and fixed values.** Each comparison reports its two sides. When they differ and one side stands in a
sector that was read (either byte order, or as two halves in one inode), the engine may put the other side there.
That repairs a checksum after a change and finds a magic number, for every format, without knowing it. A checksum
that the driver compares byte by byte would need code of its own; none of the targets does that.

### 4.4 What counts as a finding

- a report by the address or undefined-behaviour checks;
- more than 100,000 disk accesses for one call (until Jan 2, 2027 for one input: section 7);
- one call that runs more blocks of code than the target's limit (100 million; `toy` 1, `aml` 2,000). Blocks are
  counted, not seconds: the same input gives the same answer on every machine and under every load. An input whose
  calls together run four times that many just ends. Twenty seconds of processor time stop a loop inside the C
  library, which has no blocks that are counted;
- memory that is still allocated after unmount;
- after unmount, a volume that mounted before and no longer does, if no access failed and nothing was reported.

A finding is repeated in a fresh process, shortened (changed places and calls that are not needed go), and written
down with the report.

### 4.5 Gate `smoke-fuzz-host`

| Arm | What |
|---|---|
| Y1 | the engine finds a write past a buffer behind a fixed value and a checksum, in a small parser made for this |
| Y2 | it finds an endless loop there |
| Y3 | it finds memory that is not given back there |
| Y4 | each finding is repeated in a fresh process and shortened to the changes that are needed |
| Y5 | the kept inputs of every target run without a finding, and reach at least as many places as written there |

Mutants: FH1, no replacing of compared values (Y1 to Y4: nothing behind the door is found); FH2, an input over its
limit ends without a report (Y2); FH3, allocations are not
counted (Y3); FH4, a finding is not shortened (Y4); FH5, the kept inputs are not run for one target (Y5); FH6, the
stand-in page allocator gives twice the size (Y1).

### 4.6 Limits

- The stand-ins are not the kernel: no second processor, no interrupts, no address translation. A wrong use of a
  lock is not seen here.
- x86-64 only.

## 5. Part 3: network

The first idea was to let the programs of part 1 send packets inside the emulated kernel. That runs about ten
programs a second. The network stack needs no emulator: it is a ninth target of part 2, `net`.

### 5.1 What is run

lwIP as the kernel builds it (`third_party/lwip-port/lwipopts.h`), the port layer `lwip_port.c` and the firewall
`fw.c`, all compiled by gcc with the same checks and coverage. Stand-ins take the place of the network card (what
is sent is kept and looked at), the clock, the random source and the other processor.

Two changes in `lwip_port.c` make that possible, neither changes what the kernel does: its own `pushfq`/`cli`
lines become the `arch_irq_*` words that the rest of the kernel uses, and the first half of `net_init` (everything
before the boot tests) becomes `net_start`.

**Every input starts from the same state.** The stack keeps its state in global variables. The variables of these
files are linked into sections of their own, copied before the first input and put back before each one; the heap
is emptied. Then `net_start` runs.

**lwIP's pools** keep the kernel's limits (DDR-1271), from the same list, but `netpool.c` makes every entry a heap block
of its own. In the kernel the entries lie side by side, and a write one byte too far would go into the neighbour
without being noticed.

### 5.2 An input

The base image is a row of packets, 1,536 bytes each: what a router, a name server and a web server send to this
machine. As everywhere, the engine changes bytes in it. The calls say what happens:

| Call | What |
|---|---|
| packet | one packet arrives from the wire |
| pieces | it arrives in fragments, in another order, with one missing or two that overlap |
| many | it arrives up to 64 times, each time from another port |
| time | 10 ms to 2 minutes pass |
| connect, write, read, close, end | what a program does with a connection; the numbers it may use are those the system call lets through |
| ask, answer, give up | a name is looked up |
| rules | the firewall gets new rules, taken from the image |

**Fields that depend on others hold the difference from the right value.** A checksum, a length, the TCP sequence
numbers, the number of a name query: the target works out the right one from the packet and from what the stack
has sent, and adds what stands in the image. Zero means right, so a changed packet is a valid one in everything
that was not changed, and a wrong checksum is one changed byte. Comparison tracing cannot do this here: an
internet checksum is a sum that is compared with zero.

By default an input begins with an address from the DHCP server and the router's hardware address, both from
packets of the image, so these can be changed too.

### 5.3 What counts as a finding

What 4.4 says, and:

- an assertion of lwIP. The kernel prints it and goes on; here it ends the run (but see 5.5);
- more connections than `MEMP_NUM_TCP_PCB`, or more than 1 MiB of memory held;
- a frame to the card that is longer than 1,514 bytes or shorter than its header;
- `read` or `write` that say they moved more bytes than were asked for;
- memory left after every connection is ended, the interface is removed and the longest timer for fragments has run.
  It is named after the function that asked for it, not after the allocator, so that two leaks stay two findings.

A refused request for memory (4.3) is counted from the end of `net_start` to the last call: a start without memory is
a different question. gcc's check for null pointers is off for lwIP's own files: lwIP takes the address of the first
field of a pointer and compares it with 0 afterwards (`icmp6.c`), which reads nothing. A real access through a null
pointer still ends the run.

### 5.4 Gate and mutants

`net` is a ninth target of arm Y5 in `smoke-fuzz-host`. FN1, the echo server keeps the data that it has sent back (memory
left); FN2, a frame of 1,515 bytes or more is taken (`net_rxq_push` and `pradyos_netif_rx` without their upper
limit); FN3, the firewall reads a TCP header that is not there (`need` is 4). For FN3 the firewall gets each frame in
memory of just its length; in the kernel it stands in a buffer of 1,514 bytes. Each must turn `Y5 net` red on an
input in the kept set.

### 5.5 What the first searches missed

The published holes of lwIP 2.2.1 (DDR-1272) were in the stack that was searched, and more than 500,000 inputs found none of
them. Two reasons:

- **lwIP's assertions were not compiled in**, in the kernel and here: `LWIP_NOASSERT 0` turns them off. "An assertion of
  lwIP" in 5.3 was a check that could not fail. Since DDR-1272 they are on.
- **The search does not place packets by the window.** The worst hole needs full pieces that lie one behind the other
  from the second byte to the end of the window, the last of them first and one byte too long, and then the first byte.

So there is one call more, `window`: a piece for an open connection whose place and length are counted from its receive
window. And one check more after every call: no connection has a receive window above `TCP_WND`.

To see that this works, the trimming of a piece behind the window is taken out again (mutant FN4). An input written by
hand then ends with "a receive window over TCP_WND". It is in the kept set, so FN4 must turn `Y5 net` red. It also shows
that the hole was open for an ordinary connection of a program, not only for the listener in the boot test.

**The search alone still does not find it.** With the hole put back and the hand-written input left out, three searches of
240, 300 and 600 seconds found nothing (the last one: 147,360 inputs, 4,075 places). The kept input guards against this
hole coming back. It is no proof that the search would find the next one of its kind.

### 5.6 Limits

- One processor and no interrupts: the locking of DDR-987, 988 and 1239 is not tested here.
- The card is a stand-in; the driver's trust in the device is not tested.
- The random source always gives the same numbers, so that an input can be repeated. Whether an attacker could
  guess them is not a question this test answers.

## 6. Part 4: the long run

Until 24 hours in a row bring no new block, on each of the targets. Written down: hours, programs, blocks reached
of those in the kernel and per file, every finding with its repair, and the largest files that stay unreached,
with the reason.

The targets of parts 2 and 3 take turns on one processor, 20 minutes each, and each turn starts from everything the
earlier ones kept. A turn without a new step adds its time to that target's count; a new step sets the count back to
zero. "24 hours in a row" therefore means 24 hours of searching, not of waiting.

Searches before that, after the repairs of section 7:

| Target | Seconds | Inputs | Places | Findings |
|---|---|---|---|---|
| `net` | 6,001 | 1,104,780 | 4,468 | 0 |
| `aml` | 700 | 22,860 | 1,136 | 0 |
| `ext4` | 716 | 211,080 | 1,168 | 0 |
| `sfs` | 700 | 291,300 | 916 | 0 |
| `fat32` | 700 | 87,660 | 673 | 0 |
| `elf` | 700 | 1,063,860 | 369 | 0 |
| `usb` | 700 | 9,297,360 | 133 | 0 |
| `pdrive` | 700 | 3,537,600 | 113 | 0 |
| `part` | 700 | 454,560 | 84 | 1, a fault of the test itself (below) |

## 7. What it has found

| | Found by | Defect | Repair |
|---|---|---|---|
| 1 | first search over all calls, after 1658 programs | one long write to the console stops the processor | DDR-1265, gate `smoke-conwrite` |
| 2 | second search over all calls | `epoll_create` and `dup2` free one object twice: two calls stop the machine | DDR-1266, gate `smoke-poll` |
| 3 | second search over all calls | `mmap`, `munmap`, `fork`, `mprotect`, `wait4` and `execve` keep the processor for up to seconds | DDR-1267, gate `smoke-longcall` |
| 4 | reading the calls of 3 | four waits that SIGKILL does not end | DDR-1269, gate `smoke-killwait` |
| 5 | `ext4` | counters of a damaged volume: endless loops, accesses outside the group | DDR-1268, arms X1 to X5 of `smoke-fs-ext4` |
| 6 | `sfs` | counters of a damaged volume: the superblock is overwritten, endless loops | DDR-1270, arms V1 to V7 of `smoke-sfs-btree` |
| 7 | `aml` | a buffer whose size wraps round: a write past its memory | DDR-1244 section 10, host part of `smoke-battery` |
| 8 | `pdrive` | the limit counts the bytes asked for, not the memory taken | DDR-890 Amendment 1, `smoke-fs` |
| 9 | `net` | connections from outside without limit; a timer that gets no memory once never runs again | DDR-1271, lines L1 to L4 of `smoke-net-fuzz` |

Without a finding so far: `elf` (2,420,040 inputs), `usb` (9,973,020), `part` (469,620).

**Not a defect: one report of `part`.** A partition table with its entries at sector 2^63 - 1 ended in a read outside the disk's memory. The fault was in the
test's disk, whose check of the range wrapped round. With that repaired the same input gives no finding.

**Not a defect: FAT32 "more than its time".** Two inputs of 113,160 ran for a second. The volume's directory pointed
at itself. The driver stops at 65,536 entries, the largest directory that FAT allows, so each lookup costs what it
costs in such a directory: 16.4 million blocks, about a tenth of a second. An input with many lookups added them up.
The limit was one second for the whole input and depended on how busy the machine was. It is now for one call, in
blocks. The longest call of all kept inputs: `ext4` 30.4 million, `aml` 21.7 million, `fat32` 16.4 million.

**Not a defect: three reports of `fat32`.** Two named the time and came from the old clock, which counted seconds of the machine. The third (Jan 2, 2027,
seed 5012) named the disk: the root directory's only cluster pointed at itself. The driver gives such a directory up after 4,096 sectors, as it gives up
one of more than 65,536 entries, so each call ended; but the input had twelve calls, and the test added the accesses of all of them. It counts for each
call now. Checked with a driver that was made to read one sector for ever: reported, as before.
