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

## 4. Part 2: `SAN=ub` (outline)

Clang's checks in the trap form: an invalid instruction whose operand says what went wrong. The
handler for it exists (kCFI uses the same trap); it prints the kind and the place, and stops. The
first report ends the boot. That is enough for a gate that wants none. Includes alignment, the
defect that part 6 of DDR-1260 found on RISC-V. Details before its code.

## 5. Part 3: `SAN=race` (outline)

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
