# DDR-1262: Kernel sanitizers (C9.1)

Status: design of part 1; parts 2 and 3 in outline. Date: 2026-12-29. Checklist: C9.1. Order of the
owner: #45, comment 6201619419, test and harden phase, item 1.

## 1. What exists, and what the item asks for

`smoke-pmm-poison`, `smoke-kasan-uaf` (DDR-1158) and the heap's canary fill freed memory with a
pattern. They notice a use after free only when somebody trips over the pattern later. Nothing checks
a single access. The item asks for four things, all gated: address checks (KASAN), undefined
behaviour (UBSAN), race detection (KCSAN) and checks for memory that was never written.

## 2. What fits

The boot loader reads at most 1,900,544 B, and that stays. The kernel's own 148 files are compiled
with `-O0` today. Measured on `84812bfa` (text, read-only data and data of these objects; everything
else in `kernel.bin` is another 836 KB):

| Flags | Bytes | Fits |
|---|---|---|
| today, `-O0` | 1,018,627 | yes |
| `-Os` | 646,926 | yes |
| `-Os`, address checks as calls | 884,233 | yes |
| the same with checks on global variables | 1,201,544 | no |
| the same with checks on stack variables | 985,523 | yes, but see 3.6 |
| `-Os`, undefined behaviour, trap form | 790,599 | yes |
| `-Os`, undefined behaviour, reporting form | 1,413,930 | no |
| `-Os`, race detection as calls | 931,450 | yes |
| `-Os`, Clang's check for unwritten memory | 2,388,277 | no |

So there are three test kernels, never shipped: `SAN=addr` (address and unwritten memory together),
`SAN=ub`, `SAN=race`. With `SAN` empty nothing changes; `kernel.bin` stays byte for byte the same.

The three are built with `-Os`, the shipped kernel with `-O0`. A defect that shows only without
optimization is not found by them. The other gates run the shipped kernel.

## 3. Part 1: `SAN=addr`

### 3.1 The idea

Clang puts a call before every load and store (`__asan_load8_noabort(address)` and so on). It fixes
the name of the function, not what it does. `kernel/san/san.c` answers with two bits per byte of
memory:

- **may**: the byte belongs to somebody. Clear for free pages, free heap objects, and the space
  between two heap objects.
- **written**: something was stored there since it was allocated.

A load needs both, a store needs the first and sets the second. The second bit replaces Clang's own
check, which does not fit. `kmalloc` and `pmm_alloc_page` do not clear memory, and a field that
somebody forgot to set is a defect this kernel has had before.

Two bits per byte are a quarter of the memory: 128 MiB of the 512 MiB test machine, taken from the
top of the largest region before the page allocator starts.

### 3.2 Who sets the bits

| Event | may | written |
|---|---|---|
| page allocated | set | cleared |
| page freed (the last owner) | cleared | – |
| heap object allocated | set for the size asked for, not for the class | cleared |
| heap object freed | cleared; the object waits in a queue of 512 before it can be used again | – |
| page table page, kernel stack, FPU area | – | set: the processor and assembly write there unseen |
| page mapped into a program | checked | **checked**, then set: a program must not get an older owner's bytes |
| disk read, buffer a virtio device or the e1000e filled | – | set, as far as the device says it wrote |
| `memcpy`, `memmove` | both sides checked | copied with the bytes |
| `memset`, `copyin` | checked | set |
| `copyout`, disk write, buffer handed to a virtio device or the e1000e | checked | **checked**: unwritten bytes must not leave the kernel |

Copying unwritten bytes is not an error. A structure with a gap between two fields is copied all the
time. Using them, or letting them out, is.

The heap adds 16 bytes to every request in this build, so that there is always a gap.

The file systems call a driver's `read` and `write` themselves, not `blk_read`. So the list of disks
puts its own two functions in front of every driver when it registers.

lwIP is compiled with the checks too: it is the code that reads what strangers send. Its addresses are
found relative to the code, as `kernel/main.c`'s are (DDR-1244 3.1), because the KASLR table has no
room for the calls. The size of that table does not change.

### 3.3 What is not checked in an access

- Addresses outside the memory the page allocator manages: the kernel's image (global variables), device
  registers, and the first pages.
- Files that work on memory while it is free, or inside the check itself: `pmm.c`, `kheap.c`,
  `string.c`, `san.c`. They are compiled without the calls.

### 3.4 A report

One line, `[san] BUG kind=<k> write=<0|1> size=<n> addr=<a> ip=<i> by=<caller> .`, with `ip` and `by`
as in `kernel.elf`.
Kinds: `gap` (heap, outside the object), `freed`, `page` (a page nobody owns), `unwritten`, `leak` (unwritten bytes
leave the kernel). The kernel goes on. One line per place, at most 64.

### 3.5 Gate `smoke-san-addr`

Builds `SAN=addr`, boots with four processors and as many test programs as fit, restores the default
kernel and compares its hash, as `smoke-rcu` does. `[san] BUG` is on the list of lines that no gate may
see (80 now), so every other gate can be run on the checking kernel too: `make SAN=addr smoke-vfs`.
`build/san.flag` holds which kind was built last, so asking for the other kind builds it. Wanted: the ends of the
test programs, and the lines of a self-test that makes each mistake on purpose and takes the report
back:

| Arm | Mistake |
|---|---|
| S1 | load one byte behind a heap object |
| S2 | store one byte behind a heap object |
| S3 | load from a freed heap object, after another allocation of the same size |
| S4 | load from a freed page |
| S5 | use of a field that was never set, in a heap object |
| S6 | the same in a page |
| S7 | `memcpy` that reads past an object |
| S8 | `memcpy` of an object with an unwritten field is no error; using the copy's field is |
| S9 | `copyout` of unwritten bytes |
| S12 | mapping a page into a program that nobody wrote |
| S10 | nothing wrong: a thousand objects of all sizes allocated, filled, read and freed; no report |

Each arm wants exactly one report of the right kind at the right address. The mutants are the checks
taken out one by one. A line at the end of the run says how many accesses were checked; the gate wants
at least a million, so that a kernel built without the calls cannot pass.

### 3.6 Limits

- **Variables on the stack** are not covered. Their checks need a map of shadow memory at a fixed address. The
  stack protector sees a buffer that runs over its frame, and part 2 sees an index past an array.
  A stack is always "written": an unset local variable is not found here (`-Wall -Wextra` finds some).
- **Global variables** are not covered: it does not fit. Part 2 sees an index past an array.
- A bug is found only where the boot goes.
- A pointer that is wrong by enough to land in another live object is not noticed.
- No arm makes a disk write, a virtio buffer or the e1000e send unwritten bytes on purpose. They call the
  same function as `copyout` (S9).
- The test programs of the gate run at the same time. Three of them compare the free memory of the whole
  machine before and after (`PRADYOS_THREAD_C2`, `PRADYOS_SHM_C`, `PRADYOS_VFS_I6`); together they see each
  other's pages and say `ok=0`. The gate does not ask for these lines. Their own gates do.
- `actiondag`, `exp` and `ipc` are not in the gate: they fill the agents' queue for each other.
- A network buffer that is used again counts as written from its last use.

### 3.7 What the first boots found

| Found | Where | Consequence | Repair |
|---|---|---|---|
| Six bytes that were never written, in a question for routers | lwIP, `nd6_send_rs`, on the loopback interface, which has no hardware address | none: the packet stays in the machine | the port does not ask on that interface |
| Fields of a header read before the check that the packet is long enough | lwIP: `ip4_input`, `ip6_input`, `etharp_input` | none: the check right after drops the packet. But what is read is what an older packet left there | the port puts eight zero bytes behind every received frame |
| Tree nodes read from a block behind the end of the disk | SOVEREIGN FS on a full volume; seen with the disks in the wrong order, by hand | the volume is lost | DDR-1263, on its own branch |
| The check of the KASLR table always fails in an optimized kernel | `kreloc_selfcheck`: the table is zero in the source, the build writes it in later, and Clang uses the zero | none today: the shipped kernel is not optimized | the compiler is told that it does not know |

The first came with every boot, the second with one boot in four (the kernel's own test with random
packets). To find all of that kind at once, a kernel for the laboratory sent itself packets with
correct lengths and checksums and random contents (ARP, IPv4, IPv6 with extension headers, ICMP, UDP,
TCP, neighbour discovery). 100,000 of them showed seven places, all of this one kind; after the repair
1,000,000 showed none. No access outside an object or to freed memory was found in lwIP.

No page was given to a program with bytes in it that nobody had written.

### 3.8 One test program threw away the data of another

`smoke-san-addr` was red once: `RGROUPTEST FAIL: read 0`. A program had written 64 KiB to a file, synced it without
an error and then read "end of file" from it. A boot with prints in the page cache showed how. The gate runs its test
programs at the same time. The operation `DISCARD` of `SYS_PCACHE_PROBE`, with which a test makes sure that it reads
from the disk, dropped the unwritten data of every file on the mount. The file system test used it between the group
test's write and its `fsync`, so 60 of the 64 KiB were gone and the size went back to 4096.

`DISCARD` now writes the other files back first and loses only what the named file has not written. Every caller names
the file it looks at, so no test loses an arm. If a write-back fails, the operation returns the error and drops
nothing. Only a sovereign program can call it and only test programs do: the shipped system was not affected.

This is **not gated** by an arm of its own: it needs two programs inside one write-back window. It was found because
the gate runs them together, and it would make that gate red again by chance.

## 4. Part 2: `SAN=ub`

### 4.1 Two forms

Clang offers each check as a call or as an invalid instruction (`ud1`) whose operand is the kind. A call
returns and the boot goes on, so one boot shows every place. A trap ends the boot. Measured on
`178d66a9`, the kernel's own files with `-Os`:

| Form | Bytes | Fits |
|---|---|---|
| all traps | 791,242 | yes |
| all calls | 1,414,797 | no |
| null and object size as traps, the rest as calls | 1,358,203 | no |
| null, object size and alignment as traps, the rest as calls | 933,643 | yes |

19,592 of the 24,724 calls are null, alignment and object size, one or more for each use of a pointer.
So these three are traps. Division by zero and "this line is never reached" are traps too, because
after them there is nothing to go on with. Calls: overflow of signed add, subtract, multiply, negate
and divide, shifts, array indexes, pointer arithmetic, and a truth value that is neither 0 nor 1.

Left out: `function` (kCFI has that check in the shipped kernel) and unsigned wrap (not undefined, and
used on purpose).

### 4.2 A report

- **A call** puts the kind and the caller's address into a table of 64 places, each place once, without
  a lock. The heartbeat prints new entries as `[san] BUG kind=<k> ip=<link-time address> .`. It is not
  printed at once, because the place may be inside the console's own lock.
- **A trap** goes to the handler that kCFI uses. It prints the same line before the panic. `-Os` lets
  several checks of one function share a trap, so the address names the function, not the line.
- `[san] BUG` is in `GLOBAL_FORBIDDEN` since part 1.

The handlers' own file is compiled without the checks.

### 4.3 Gate `smoke-san-ub`

The same boot as `smoke-san-addr`: four processors and the same test programs. Before it, the self-test
does each thing once, on purpose:

| Arm | What | Form |
|---|---|---|
| B1 to B4 | the largest number plus 1, the smallest minus 1, the largest times 2, minus the smallest | call |
| B5 | a shift by 32 of a 32-bit value | call |
| B6 | index 4 of an array of 4 | call |
| B7 | a pointer plus so much that it wraps | call |
| B8 | a truth value of 2 | call |
| B9 | the same with values that are allowed | nothing |
| T1 | a load through a null pointer (page 0 is mapped in this kernel, so nothing else notices) | trap |
| T2 | a load of 4 bytes at an odd address | trap |
| T3 | a load behind the end of a variable whose size is known | trap |
| T4 | division by zero: the check, not the processor's own fault | trap |
| T5 | a line that is never reached | trap |

Each arm wants its own kind and exactly one report. Then the default kernel must come back with its
hash.

Arm B10: the self-test records one more place, marked as wanted, and the heartbeat prints it as
`[san] B10 printed later .`. Without it a kernel that records and never prints would be green.

Mutants: SU1 to SU8, one kind of call does not record (B1 to B8); SU9, the same place is recorded each
time (B1 runs its line twice and wants one report); SU10, built without the checks (all arms); SU11,
the heartbeat does not print (B10); SU12, an overflow planted in the timer (`[san] BUG`); SU13, the trap
handler does not know the instruction (T1 to T5).

### 4.4 Limits

- The first trap ends the boot, so several defects of those kinds come out one boot after the other.
- A test kernel with `-Os`; the shipped one has `-O0`. The compiler may use a defect in one and not in
  the other.
- What no test program does is not checked.
- Clang does not check an address that is used through a pointer to `volatile`, so device registers and
  shared words read that way are not covered (found when T1 and T2 did not trap in their first form).
- The checks of lwIP's own files are the same, but none of its faults is planted.

### 4.5 What the first boots found

Because the first trap ends a boot, a survey came first: the same kernel with these three checks as
calls in an eighth (one file group: a sixteenth or less) of the files and left out in the rest, so that
it fits. Every file of the kernel was covered, four processors and all test programs each time. Then
the strict kernel on five machines: one processor; four with all test programs; three with every
feature QEMU has; and two with either the graphics, input, sound and NVMe devices or USB, Intel network
and SATA. Two places, both repaired:

| Place | What | Effect today |
|---|---|---|
| `acpi_table` | the entries of the XSDT start 36 bytes into a table, so its 8-byte addresses are never aligned; they were read as aligned ones | none on x86-64, which allows it |
| `aether_set_mem_limit` | the boot's self-test calls it before there is a thread; it read a field of a thread at address 0, which this kernel has mapped, and refused because that memory happened to be zero | the refusal depended on what the firmware left there |

No overflow, shift, index or pointer arithmetic was reported anywhere.

## 5. Part 3: `SAN=race`

### 5.1 The idea

A data race: two processors, or a processor and an interrupt on it, use the same bytes at the same time, one
of them writes, and the source does not say that this is meant. The method is that of Linux's KCSAN. Clang
puts a call before every load and store (`-fsanitize=thread`; its runtime is not used). One call in some
thousands writes the address into a small table, reads the value, waits some ten microseconds and reads it
again. Every other call looks into the table first.

- **The value changed during the wait:** somebody wrote although this access did not expect it. That is
  reported, with both places if the other one is a normal access that saw the entry, and with one place if it
  is not (an atomic operation, assembler, a device, the processor's page walk).
- **The value did not change:** nothing is reported, even if another access met the entry. Writing the value
  that is there already does no harm in the machine code, and there would be many of them.

What the source marks as meant is not watched: operations of `__atomic_*` are left alone by the compiler
(`-tsan-instrument-atomics=0`), and an access through `volatile` does not start a wait but looks into the
table (`-tsan-distinguish-volatile=1`). So a normal read is reported if an atomic or volatile write changes
its value.

Nothing has to be told about locks: a race that a lock prevents cannot happen during the wait.

### 5.2 Details

- The table has 64 entries of one word: write or read, length, address. An address chooses its place by its
  page, and three neighbours are tried. An access longer than 16 bytes (`memcpy`, `memset`) looks through all.
- A place that starts a wait is chosen by counting down from a random number. The counters are chosen by the
  stack's address and not by the processor, because the first instructions of a processor run before it knows
  its number.
- Interrupts stay as they are. A wait with interrupts on also finds races with this processor's own ones.
- Reports go into the table of part 2, each pair of places once, and the heartbeat prints them:
  `[san] BUG kind=race ip=<place> with=<place or 0> .`

### 5.3 What a report means for the gate

The waits are random, so a boot can find a race that the boot before it missed. A red gate is then not noise:
it names a real race. To keep that from hitting an unrelated change, the kernel runs for hours with random
places on several machines before the gate comes in, until nothing new appears, and the time is recorded here.

A race that is found is repaired in one of two ways: with the lock that was missing, or, where reading a value
that may be old is right, as an atomic operation without ordering, with a comment that says why it is right.
No list of exceptions.

### 5.4 Gate `smoke-san-race`

The same boot as the other two. The self-test runs in a thread after the scheduler has started, with a partner
on another processor. It makes the wait certain and long for one address (`race_force`).

| Arm | What | Wanted |
|---|---|---|
| R1 | a read while the partner writes | a report with both places |
| R2 | a write while the partner writes something else | a report with both places |
| R3 | a read while the partner changes it with an atomic operation | a report with one place |
| R4 | a read while the partner copies over it with `memcpy` | a report with both places |
| R5 | a read while the partner writes through `volatile` | a report with both places |
| R6 | a read while the timer interrupt of this processor writes | a report with both places |
| R7 | R1 with both under one spinlock | nothing |
| R8 | R1 with both atomic | nothing |
| R9 | the partner writes the value that is there | nothing |
| R10 | the partner writes the four bytes next to it | nothing |
| R11 | enough waits happened by themselves in this boot | the number is above a limit |

R7 to R10 also want that the partner did its part during the wait (R7: that it waited for the lock).

Mutants: SR1, normal accesses do not look into the table (R1's second place); SR2, a wait does not compare
the value (R1); SR3, `memcpy` looks at its first bytes only (R4); SR4, `volatile` accesses do not look (R5);
SR5, a report without a changed value counts (R9); SR6, the value is compared with the bytes beside it
(R10); SR7, no wait starts by itself (R11); SR8, built without the calls (R1); SR9, a race planted in the
timer (`[san] BUG`); SR10, no lock in R7 (R7).

### 5.5 Limits

- A race is found only if both sides run within the same microseconds in some boot. "Nothing found" is not
  "no races".
- A normal write that an atomic read meets is not reported: the reader does not change the value. A write of up
  to eight aligned bytes is one instruction here.
- Wrong order of memory operations is not found, only access at the same time.
- The files of the sanitizer itself are not checked.

### 5.6 What the first boots found

The first boot reported twenty pairs of places, nearly all in the scheduler. Ordinary kernels tolerate most of
them; one was a defect:

- **`sched_tick` read `g_vr_last_tick` twice.** Every processor's tick runs that code. If another processor
  stored a newer value between the two reads, the difference became about 2^64, and with it the average that
  decides how far behind a thread may be placed. Fair placement was then off until the average had decayed.
  The value is now exchanged in one step and the difference used only if it is positive. This is read from the
  code; the bad average itself was not observed in a boot.
- **The fairness counters** (`dbg_vruntime`, the floor, the tick average) were changed by several processors
  with plain additions and could lose one. They are atomic now, the floor can only rise, and a processor's
  clock interrupt can no longer charge the same time twice (`sched_charge_elapsed` turns interrupts off between
  reading the start time and setting it).
- **A thread's state** is read without a lock in 44 places where an old value is fine or is checked again under
  the lock. They go through `th_state()` now, an atomic read with acquire order.
- **The time slice** is set by `yield()` with interrupts on, and counted down by the tick of the same
  processor. Harmless; both are marked as meant now.
- Counters for statistics (steals, placements, free pages) and hints about another processor's queue: atomic
  reads and additions without order, `kernel/include/shared.h`.

Two more came from other machines and from the gate's first run in the queue:

- **The virtio queues** (`virtq_pop_used`, `virtq_publish`): the device writes its index while the kernel reads it.
  Only the compiler was kept from changing the order of index and entry. On x86-64 the processor keeps that order
  itself. ARM and RISC-V processors may not: the kernel could have read an entry before the device had written it.
  The indexes are now read with acquire and written with release order. Such a mix-up was not observed; QEMU's
  translator does not show it.
- **The pipe's four questions** (is there a writer, a reader, data, room) are asked without the pipe's lock. An old
  answer is fine, because whoever asks looks again or goes through the locked call. They are atomic reads now.
  "No writer is left" is read with acquire order, because "and there is no data" after it means the end of the file.

One mistake in the test itself was found on the way: R10's partner overwrote its own "done" word.

The relocations of the kernel with the calls take 9,710 bytes and the reserved table has 8,192. This test
kernel alone is therefore compiled position-relative with hidden symbols (`kernel/san/local.h`); the shipped
kernel is not.

Clang calls `__tsan_read8(address)` and so on. As in Linux's KCSAN: now and then an access sets a
watchpoint, waits, and looks whether another processor touched the same bytes or the value changed.
Needs all atomic operations as functions too. Races that are meant have to be written as atomics.
Details before its code.

## Amendment 1: where the bits lie (2027-01-02)

The bits came from the end of the *highest* memory region below 1 GiB. Under UEFI that is a small rest, too small for
them, and the checker stayed off: with 512 MB every arm said `ok=0 kind=none`. They come from the end of the
**largest** region now. With BIOS that is the same region as before. Memory above it stays unused.

Since DDR-1278 they also stay under the lowest table that CR3 points to, if one lies in that region.

Seen by hand: with UEFI, 512 MB and two processors all arms S1 to S12 are right and the boot to PRISM finds nothing.
Not gated: `smoke-san-addr` starts with BIOS. With more than 1 GiB and UEFI it needs the loader of DDR-1279.
