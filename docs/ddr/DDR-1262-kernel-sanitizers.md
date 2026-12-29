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
| page given to a program, page table page, kernel stack, FPU area | – | set: programs, the processor and assembly write there unseen |
| disk read, received packet, virtio ring | checked | set: a device writes there |
| `memcpy`, `memmove` | both sides checked | copied with the bytes |
| `memset`, `copyin` | checked | set |
| `copyout`, disk write, sent packet | checked | **checked**: unwritten bytes must not leave the kernel |

Copying unwritten bytes is not an error. A structure with a gap between two fields is copied all the
time. Using them, or letting them out, is.

The heap adds 16 bytes to every request in this build, so that there is always a gap.

### 3.3 What is not checked in an access

- Addresses outside the memory the page allocator manages: the kernel's image (global variables), device
  registers, and the first pages.
- Files that work on memory while it is free, or inside the check itself: `pmm.c`, `kheap.c`,
  `string.c`, `san.c`. They are compiled without the calls.

### 3.4 A report

One line, `[san] BUG kind=<k> write=<0|1> size=<n> addr=<a> ip=<i> .`, with `ip` as in `kernel.elf`.
Kinds: `gap` (heap, outside the object), `freed`, `page` (a page nobody owns), `unwritten`, `leak` (unwritten bytes
leave the kernel). The kernel goes on. One line per place, at most 64.

### 3.5 Gate `smoke-san-addr`

Builds `SAN=addr`, boots with four processors and as many test programs as fit, restores the default
kernel and compares its hash, as `smoke-rcu` does. Forbidden: `[san] BUG`. Wanted: the ends of the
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
