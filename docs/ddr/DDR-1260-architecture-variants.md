# DDR-1260: processor families and other architectures (C8.1)

**Status:** P1 and P2 built; P3 to P7 designed in outline, code follows part by part.
**Date:** 2026-12-28
**Refs:** ADR-034 (aarch64 and riscv64 boot slices), DDR-841 (`smoke-chipset`), DDR-999 (parity assessment), DDR-1250 (FPU state).
**Order:** #45, 6201467383: ARM and RISC-V "beyond boot is in scope as a built, QEMU-gated variant per chipset family (record limits)";
Apple Silicon "only to the extent it can be built and tested without the hardware". The list of variants is mine to choose.

## 1. Where we are, measured on `c74-adversary`

- x86-64 boots on four machine and processor pairs, one processor each, and the gate asks only whether the kernel starts.
- aarch64 and riscv64 print a greeting and stop: 278 lines, nothing shared with the kernel.
- DDR-999 called the rest a rewrite. **Tried with the compiler** (object code, not only a syntax check): of the 148 kernel sources outside
  `arch/`, 48 (14,905 lines) compile for aarch64 and riscv64 unchanged. With an aarch64 version of only four headers (`current_thread`,
  the interrupt flag in `spinlock.h`, `io.h`, the user-access window) it is 106 (36,909 lines). The other 42 hold a few processor
  instructions each, or belong to x86-64 alone (local APIC, task segment, AMD-V and VT-x guests, relocation).

So the ports can run **the same kernel sources**. A second kernel per architecture is not needed.

## 2. Parts

| Part | Content | Gate |
|---|---|---|
| P1 | x86-64 processor families: one list of used features, UMIP, ten families with four processors | `smoke-cpu-family` |
| P2 | the processor's operations behind one header; x86-64 kernel bit for bit the same | `ci-portable-check`, see 4 |
| P3 | aarch64: page tables with W^X, exceptions, timer, the shared page and heap allocators | `smoke-aarch64` |
| P4 | aarch64: the shared scheduler, system calls and a process in user mode | `smoke-aarch64` |
| P5 | aarch64: disk, the shared file system code, the PRISM shell | `smoke-aarch64` |
| P6 | riscv64: P3 to P5 with the same shared code | `smoke-riscv64` |
| P7 | Apple Silicon: what is and is not there | none, documented |

P3 to P7 get their own sections before their code. If a part turns out bigger than its value, its limit is recorded here instead.
The two existing gates keep their names and only grow, so `.github/workflows` does not change.

## 3. P1: x86-64 processor families

### 3.1 What the kernel does

- **One place decides** which features are used: `cpu_features_init()` in `cpu_mitigations.c` reads CPUID on every processor. It prints
  one line for the boot processor: `[cpu] family=<n> vendor=<name> has=<list> .` with the names `nx smep smap umip erms fsgsbase xsave rdrand rdseed la57`.
- **A processor that comes up later must have what the first one has.** The kernel uses the first one's set everywhere (`XSAVE` area size,
  SMAP's `stac`). If one has less, it says `[cpu] cpu <n> lacks <list>` and that processor is not used. Mixed systems are then slower, not wrong.
- **UMIP** (new): set in CR4 on every processor that has it. Without it any program can execute `SIDT` and `SGDT` and read a kernel
  address, which defeats KASLR. With it the program is stopped (#GP). KASLR itself is not touched.
- Processors without UMIP still leak that address. That stays a limit; the line says so by leaving `umip` out.

### 3.2 Gate `smoke-cpu-family`

Ten families, `-M q35`, four processors, the probe `cputest`:
`qemu64`, `Conroe`, `Haswell`, `Skylake-Server`, `SapphireRapids`, `Denverton`, `Opteron_G1`, `EPYC`, `EPYC-Genoa`, `max`.

- **F1:** the kernel's `has=` list, family and vendor are equal to what the emulator says about its own processor. The checker asks over QMP
  (`qom-get` on the running processor, after the emulator has removed what it cannot emulate), so the expectation does not come from the kernel.
- **F2:** four processors run (`cpus=4`).
- **F3:** `fpustate` (DDR-1250) finds the vector registers right on all four processors, eight processes of eight.
- **F4:** a child that executes `SIDT` on each processor: with `umip` it is stopped on all four, without it the instruction works on all four.

| Mutant | Change | Expected red |
|---|---|---|
| CF11 | UMIP is set on the first processor only | F4 on `SapphireRapids` |
| CF12 | UMIP is never set | F4 on `SapphireRapids` |
| CF13 | the list names SMAP without asking CPUID | F1 on `qemu64` |
| CF14 | the second processor claims to have less | F2 |

`smoke-chipset` stays as it is.

**Not gated:** a system whose processors differ (the emulator gives all the same; CF14 shows the check works). Real hardware.

## 4. P2: the processor behind one header

- `kernel/arch/<arch>/arch_ops.h` has the same macros for each architecture: interrupts off, on and for a moment, waiting, the cycle counter,
  barriers, the address space, the window for a program's memory, the running thread. The include path picks the file.
- **Macros with the old text.** The kernel is built without optimisation, so inline functions would change its bytes.
- **Proof for x86-64:** `kernel.bin` has the same SHA-256 before and after the part, in the default and the `LOCKDEP=1` build. No gate can
  say more than that. ADR-034's decision 2 kept the x86-64 tree untouched so that a red gate could not be the move's fault: with equal bytes it cannot be.
- **What a compiler does not see:** a file that compiles can still mean x86-64. Two places looked at the interrupt bit of a saved flags word
  (`sched.c`, `rcu.c`); they ask `ARCH_IRQ_WAS_ON` now. Files that read page-table entries are looked at one by one in P3 and P4.
- **So that it stays portable:** a list `tools/ci/portable_sources.txt` (114 files); `make ci-portable-check` compiles each entry for aarch64
  and riscv64 with `-Werror`. It is part of `kernel-aarch64` and `kernel-riscv64`, which CI builds already. The list cannot shrink unnoticed:
  the Makefile has the least number.

| Mutant | Change | Expected red |
|---|---|---|
| PP1 | `pipe.c` gets an x86-64 instruction | `kernel-aarch64`, `kernel-riscv64` |
| PP2 | one file is taken off the list | the same, on the number |

## 5. P3: aarch64 with its own page tables, faults, a timer and the shared allocators

### 5.1 One page-table code for three processors

`vmm.c`, `vmm_cow.c` and `swap.c` read and write entries in the x86-64 format, with eight software bits (copy on write, shared, being
unmapped, swapped out and so on). ARM's hardware wants another format (read-only is a set bit, two no-execute bits, an access flag).

- **The shared code keeps its format.** Every access to an entry goes through `PTE_GET`, `PTE_PUT`, `PTE_AND`, `PTE_OR` in `arch_pte.h`.
  On x86-64 they are the plain access of today, so its kernel stays byte for byte the same; on aarch64 they translate.
- **aarch64 has room for all of it in the entry:** bits 55 to 63 of an entry are ignored by an ARMv8.0 processor. No second copy, nothing
  that can disagree. A processor with FEAT_HPDS2 can give bits 59 to 62 a meaning, but only when `TCR_EL1` says so; it stays off.
- riscv64 has two such bits. It gets a second page beside each table in P6; the macros hide that too.
- A page a program may execute is never executable for the kernel (PXN), and no kernel page is executable for a program (UXN).
- ARMv8.0 does not note by itself that a page was used or written. A program's page starts as "not used" and as read-only for the first
  write; the fault handler sets the mark (`mmu_note`) and the program goes on. A write to a page that is really read-only gets the "used"
  mark first, and then the processor reports the violation. The kernel's own pages are always marked used and are writable at once.
- An entry that changes to another page, or from a block to a table, is empty in between, as the ARM manual demands
  ("break-before-make").

### 5.2 Addresses

The same layout as x86-64: memory one to one in the lowest 512 GiB, programs in the second, devices of the kernel in the upper half. Both
table registers point to the same root table, so the shared code's index works for both halves. Memory starts at 1 GiB on this machine:
the limits of the page allocator come from `arch_mem.h`, its size from the device tree that QEMU puts there. The kernel therefore starts
2 MiB on (it used to start 512 KiB on, where QEMU found no room for the tree and left it out). The kernel runs at its one-to-one address; no higher half and no KASLR on aarch64 (limit).

### 5.3 Faults and the timer

- A vector table for all sixteen cases. An unexpected fault prints the kind, `ESR`, `ELR`, `FAR` and stops.
- A test may announce one expected fault: address of the instruction and where to go on. Nothing else is survived.
- GICv2 and the virtual timer (interrupt 27), 100 per second, `g_ticks` as on x86-64.

### 5.4 Shared from this part on

`pmm.c`, `kheap.c`, `vmm.c`, `string.c`, `console.c`, `sha256.c`, and what they call in `numa.c` and `lock_stat.c`. What they need and what is not there yet (other processors, swap, NUMA) is
in `kernel/arch/aarch64/stubs.c`, and **each stub that is reached and has no meaning yet stops the kernel with its name**, so that no test passes on
an empty function. P4 replaces them.

### 5.5 Gate `smoke-aarch64` (the old lines stay)

| Arm | Line | What it shows |
|---|---|---|
| R1 | `[arm] R1 wx text=1 rodata=1 data=1 null=1 .` | a write to code, a write to constants, a jump into data and a read at 0 each fault, with the right kind and address |
| R2 | `[arm] R2 pages ok=1 .` | the page allocator hands out memory that is there, never twice, and gets all of it back |
| R3 | `[arm] R3 heap ok=1 .` | the kernel heap over all sizes, contents checked, no page lost at the end |
| R4 | `[arm] R4 map rw=1 marks=1 ro=1 nx=1 gone=1 bits=1 .` | the shared `vmm_map_in`, `vmm_protect_range` and unmap, tried by using the page; the first use marks it used, the first write marks it written; every software bit comes back as it was stored |
| R5 | `[arm] R5 timer ok=1 .` | 100 ticks last 1000 ms by the processor's counter, 5 % allowed. Up to five measurements: a machine that stands still for a moment spoils one, a wrong rate spoils all |
| R6 | `[arm] R6 sha256 ok=1 .` | the shared SHA-256 gives the published result for `abc` and for 1,000,000 times `a` |

| Mutant | Change | Expected red |
|---|---|---|
| AA1 | code pages stay writable | R1 `text=0` |
| AA2 | the no-execute bit is not translated | R1 `data=0` |
| AA3 | memory is taken to end 16 MiB later than it does | the kernel stops with a fault at the first address behind memory, before R1 |
| AA4 | `PTE_PUT` drops one software bit | R4 `bits=0` |
| AA5 | read-only is not translated | R1 `text=0 rodata=0` (a program's page stays protected by its missing "written" mark) |
| AA6 | `arch_tlb_page` tells the TLB nothing | R4 `ro=0 gone=0` |
| AA7 | the timer is set to 50 per second | R5 |
| AA8 | the first use of a page marks it written too | R4 `marks=0` |

## 6. P4: aarch64 with the shared scheduler, system calls and programs

Measured first: the 117 shared sources, `sys_exec.c` and `sys_proc.c` compile and link for aarch64 (545 KB of code) and miss about 150 names. About 90
of them are in five files that are nearly free of processor code: `sched.c`, `syscall.c`, `percpu.c`, `tlb.c`, `uaccess_copy`. The other 60 are
devices. So this part runs the real scheduler and the real system calls, not a smaller copy.

### 6.1 What goes behind a header

| Header | Content |
|---|---|
| `arch_regs.h` | `struct regs`, the registers of an interrupted program; `struct usnap`, what `fork` keeps; names for the program counter, stack, result, arguments and call number |
| `arch_thread.h` | the first stack frame of a thread and its check before a switch, the kernel stack a processor uses next, the thread pointer, the floating-point state |

`kernel.bin` for x86-64 must stay byte for byte the same (default and `LOCKDEP=1`). If one place cannot be written so, that place and the reason are recorded here.

### 6.2 Entry and exit on aarch64

- A program calls with `svc #0`: number in `x8`, arguments in `x0` to `x5`, result in `x0`. Every other register is kept.
- Every entry from a program stores all registers as `struct regs` at the top of the thread's kernel stack. `fork`, signals and the return path use
  that one frame. The way back looks at pending signals and at the time slice, as on x86-64.
- `SP_EL0` is the program's stack while it runs and the current thread while the kernel runs; `TPIDR_EL1` points to the processor's data.
- A fault of a program goes to the shared code: copy on write, swapped out, stack growth. Anything else ends the program with a line on the
  console, never the kernel. The kernel's copy to and from a program uses the instructions that check the program's own rights
  (`LDTR`, `STTR`), so a wrong address cannot reach the kernel's memory even where a check was forgotten.
- Before a program starts, the first time on this processor, timers and counters are opened for reading (`CNTKCTL_EL1`) and floating point is switched on for programs only
  (`CPACR_EL1`). The kernel itself uses none.

### 6.3 Not there on aarch64

One processor. `kernel/arch/aarch64/devices.c` answers for devices that are not there (ACPI, PCI, keyboard, network, guests) with the answer the shared
code expects from a machine without them, and stops the kernel by name where there is none. Power-off and restart stop it so. Sleeps end with the 100 Hz tick, not with a one-shot timer:
the shared code has that case already. Disks, files, `execve` and PRISM are P5.

### 6.4 Test program

`user/porttest.c`, linked into the ARM kernel, and into the RISC-V one with P6. The system call and the few instructions a program needs are in
`user/include/arch_user.h`. x86-64 has these checks in its own gates. S2 to S11 run twice; S12 compares after the first and after the second time.

Three arms could have passed on a wrong kernel, or failed by chance, as first written: S2 called `fork` with 0 as first argument, which is also the
child's result; S4's signal could come before the registers were loaded, now the loop says when it is ready; S9 measured one sleep, now it takes
up to five, because a CI machine can stop for a moment (too early is wrong in every one). S11 passed under AB10 at first: the compiler had cut its
arrays to two bytes each, so 500 calls needed no new page; it measures now how deep it was. S7 takes a page with nothing behind it, because `munmap` gives back whole areas only.

| Arm | Line | What it shows |
|---|---|---|
| S1 | `[port] S1 call ok=1 .` | all other registers survive a system call; an unknown number gives -ENOSYS |
| S2 | `[port] S2 fork ok=1 .` | a child gets its parent's memory and registers, a write by one is not seen by the other, the exit code arrives |
| S3 | `[port] S3 slice ok=1 .` | two programs that never call the kernel both go on |
| S4 | `[port] S4 signal ok=1 .` | a handler interrupts a computing loop, all registers are back afterwards; `SIGKILL` ends a loop |
| S5 | `[port] S5 fp ok=1 .` | two programs keep their own floating-point registers, control and status register included |
| S6 | `[port] S6 wall ok=1 .` | a program that reads kernel memory, writes its own code, jumps into its data, reads address 0 or executes a privileged instruction is ended, each one, and the kernel goes on |
| S7 | `[port] S7 pointer ok=1 .` | addresses of the kernel, unmapped ones, read-only ones and one that crosses into nothing give -EFAULT |
| S8 | `[port] S8 thread ok=1 .` | threads share memory, have their own thread pointer, and wake each other with a futex |
| S9 | `[port] S9 time ok=1 .` | a sleep of 100 ms takes at least that and less than 500 ms, by the kernel's clock and by the clock page |
| S10 | `[port] S10 pipe ok=1 .` | 100,000 bytes through a pipe between two processes, in order, both sides wait |
| S11 | `[port] S11 stack ok=1 .` | the stack grows on use; past its limit the program ends |
| S12 | `[port] S12 back ok=1 .` | after all of it as many pages are free as before a repetition of S2 to S11 |

| Mutant | Change | Expected red |
|---|---|---|
| AB1 | `x19` is not stored on entry | S1 |
| AB2 | the child's `x0` is not set to 0 | S2 |
| AB3 | a time slice does not end | S3 |
| AB4 | the signal's frame is restored without `x9` | S4 |
| AB5 | the floating-point registers are not stored at a switch | S5 |
| AB6 | the kernel's code can be read by programs | S6 |
| AB7 | the copy uses ordinary loads and the shared range check is skipped | S7 |
| AB8 | the thread pointer is not loaded at a switch | S8 |
| AB9 | the clock page gets a wrong rate | S9 |
| AB10 | a fault below the stack is not passed on | S11 |
| AB11 | an ended thread's kernel stack is not given back | S12 |

## 7. P5: disks, file systems and the shell on aarch64

### 7.1 What was found first

- The virtio disk driver, the SOVEREIGN FS, FAT32 and ext4 drivers and the VFS already compile for ARM and are linked into its kernel since P4.
  Missing is the machine around them: no firmware gives the devices their addresses, and there is no ACPI table that says where PCI is.
- `kernel/drivers/pcie/pcie.c` is not in the shared list for one reason: 7.2.
- The CI job that builds and boots the ports has clang, lld, make, python3 and QEMU, but no submodules, `mkfs.fat` or `mtools`. `.github/workflows`
  stays as it is, so the images come from tools of this repository, and `make` fetches musl itself (7.4).
- musl's `printf` calculates with `long double`. That has 128 bits on ARM and RISC-V and needs a helper library that the toolchain here does not have.

### 7.2 PCI, `kernel/arch/port/bus.c`

Everything in `kernel/arch/port/` is for both ports; P6 uses it unchanged.

- `acpi_find_table("MCFG")` answers with a table that names the machine's configuration window. So the shared scan runs as it is.
- After the scan, `bus_start()` asks each device on bus 0 how large its memory windows are, gives each an address in the machine's PCI window,
  aligned to its size, and writes the number of its interrupt line. A window that does not fit is left out and the device stays off.
- Interrupts come over the four shared lines, not as messages: RISC-V's QEMU machine has no message interrupts, so both ports go the same way.
  `pcie_msix_find` says "none" when `ARCH_MSI` is 0; the driver then takes the shared line, a path it has had since DDR-714.
- `pcie.c` joins the shared list; its three lines for the Q35 chipset's ports are for x86-64 only.

### 7.3 Start, `kernel/arch/port/disks.c`

A kernel thread mounts the first SOVEREIGN FS disk as root and a FAT32 disk as `/fat`, and starts `/INIT.ELF` and `/PRISM.ELF` **from the disk**.
Power-off and restart go to the firmware (PSCI). Who may call them does not change: only a sovereign process.

The kernel's arguments (device tree, `/chosen/bootargs`; QEMU's `-append`) say whether this start is a test. Without one of these words no test runs
and no process is sovereign:

- `porttest`: the arms S1 to S12 from the program inside the kernel, no disks;
- `disktest`: the disk thread measures T4 and starts the same program with the argument `disk` as a sovereign process. It reads the files of T2 and
  T3, and switches off or restarts when the shell, which may do neither, has made a file that asks for it.

**The idle thread (found by T4).** With the first version 200 reads took 678 ms in one start and 3,738 ms in another, with all 200 interrupts there.
An interrupt that makes a thread ready while the idle thread runs does not switch to it; the idle thread went back to sleep until its time slice was
over. `sched_idle_first()` does what the idle threads of the other processors do since rq-3: look for a ready thread after every interrupt. The reads
take 25 to 35 ms now. The first processor of x86-64 ends in the same plain loop; that is measured and repaired in a record of its own, because in this
one the x86-64 kernel stays byte-identical.

### 7.4 Programs

- `init.c` and `prism.c` are the same sources. Their system call instruction moves to `user/include/nsi.h`; for x86-64 it stays the same.
- `tools/build_musl.sh` takes the architecture. System call numbers are PRADYOS's own on every architecture. For the ports `vfprintf.c` and its three
  helpers are compiled with `double` in place of `long double`; `%Lf` would print a wrong number, and nothing uses it.
- `mkfs.sfs` took files up to 16 KiB, too small for a program. Above that size it now writes extents of 16 blocks, up to 256 KiB; a smaller file gives
  the same image as before, byte for byte.
- If `third_party/musl` is empty, `make` runs `git submodule update --init` for it. The commit is the one recorded in the repository.

### 7.5 Gate

`smoke-aarch64` keeps R1 to R6 and S1 to S12 and gets a second half, `tools/ci/portcheck.py`: it writes the two images, starts one QEMU, types on the
serial line and looks at the image afterwards with `sfs_readback`, which shares only the format's header with the kernel.

| Arm | Checks |
|---|---|
| T1 | asked from QEMU, not from the kernel: two disks, each window lies in the PCI window, and none overlaps another |
| T2 | a file of 200,000 bytes that the host put on the SOVEREIGN FS has the right SHA-256 in the kernel |
| T3 | the same for a file with a long name on FAT32 |
| T4 | reads end by interrupt: the line's handler ran, and 200 reads of one sector take less than 400 ms, in both boots (see 8.6) |
| T5 | PRISM starts from the disk and answers: `echo`, a pipe, `ls`, `cat` of the host's file |
| T6 | a file is written by the shell, renamed, another removed |
| T7 | `run` starts a program from the disk with an argument, and its exit code comes back |
| T8 | restart: the machine really starts again, and the file of T6 is there, the removed one is not |
| T9 | power-off ends QEMU; the host reads the file of T6 from the image |

### 7.6 Mutants

| Mutant | Change | Red arm |
|---|---|---|
| AD1 | every window gets the same address | T1 |
| AD2 | the window's size is taken as half | T1 |
| AD3 | the interrupt line's number is one too high | T4 |
| AD4 | the line is not acknowledged at the interrupt controller | T4 or an earlier one |
| AD5 | the FAT32 disk is mounted, but not under its name | T3 |
| AD6 | restart powers off | T8 |
| AD7 | power-off only stops the processor | T9 |
| AD8 | the idle thread only sleeps, as in the first version | T4 |

**Not gated:** clearing the caches for new code after `execve`, and the barriers between memory and a device. QEMU keeps caches coherent and memory in order, so a kernel without them passes too.

## 8. P6: riscv64 up to the shell

### 8.1 What both ports share

P3 to P5 were written for ARM. What does not depend on the processor moves to `kernel/arch/port/` and is compiled for both: the start (`start.c`), the
arms R1 to R6 (`selftest.c`), the answers of devices that are not there (`devices.c`), copy and fill (`mem.c`), and from `trap.c` the tick, the table
of interrupt handlers, the shared fault resolvers and the system call. An architecture's directory keeps its instructions, registers, tables and
controllers. `smoke-aarch64` keeps every line it wants.

### 8.2 Page tables

- Sv48: four levels of 512 entries, as x86-64. The shared code keeps entries in the x86-64 format (5.1). A present user page carries up to six
  marks of the shared code (copy on write, view, shared memory, written since, locked, not writable again), and a RISC-V entry has room for two. The
  bits 54 to 60 must be zero.
- So a table on RISC-V is a pair of pages: the one the processor reads, and beside it, at the same index, the entry in the shared format. Reading takes
  the second one and adds "used" and "written" from the first. A change writes both, with interrupts off. That is enough for one processor; a second
  one needs a lock here (8.7).
- An entry that points to a table must have no rights in it, a page must have some. The x86-64 format does not say which of the two an entry is, so a
  bit map says which pages are tables. An entry with "no execution" in the shared format is a page whatever the map says: `vmm.c` never sets that on a
  table. `vmm.c` gets and gives back its tables with `arch_table_alloc()` and `arch_table_free()`, which are
  `ptnode_alloc()` and `ptnode_free()` on the other two: x86-64 stays byte-identical.
- "Used" and "written": the processor may set them itself or fault and leave it to the kernel. Both are handled, and the gate boots both kinds: the
  first half `-cpu rv64,svadu=off`, the second half QEMU's default.

### 8.3 Traps

- A page fault on RISC-V tells the address and whether it was a read, a write or an instruction, not why. The kernel looks at the entry: no page, no
  right, a mark missing, or nothing wrong. The last one means that the processor still had an old translation; it is dropped and the instruction runs again.
- `sscratch` always holds this processor's `struct percpu`, so the entry code needs no assumption about where it came from. `tp` is the current thread
  in the kernel and the program's own in a program.
- The kernel may touch a program's memory only while a copy has opened it (`sstatus.SUM`), as with SMAP on x86-64. It never executes it.
- Timer and power through the firmware (SBI), the clock from the machine's own chip, interrupts through the PLIC.

### 8.4 Programs

`porttest.c`, `init.c` and `prism.c` stay as they are. New: a RISC-V part of `user/include/arch_user.h`, and `tools/build_musl.sh riscv64`.

### 8.5 Gate and mutants

`smoke-riscv64` gets the arms of `smoke-aarch64`: R1 to R6, S1 to S12, T1 to T9, by the same runner, the same program and the same `portcheck.py`, and one
more: **R7**, the kernel reads a program's page without having opened it, and that faults. (The Cortex-A72 has no such protection.)

| Mutant | Change | Red arm |
|---|---|---|
| AE1 | the page beside the table keeps only two of the marks | R4 `bits` |
| AE2 | the fault code never sets "used" and "written" | R4, if this processor leaves them to the kernel; else recorded as not gated |
| AE3 | a program's memory is always open to the kernel | R7 |
| AE4 | the tick is set for another counter speed than the device tree says | R5 |
| AE5 | a trap from a program leaves the program's `tp` in place | S1 or an earlier stop |
| AE6 | the thread switch does not keep `fcsr` | S5 |
| AE7 | programs run with the timer masked | S2 or S3: nothing takes the processor from a program |
| AE8 | an interrupt is not completed at the PLIC | T4 |
| AE9 | an old translation is not dropped when a page's rights shrink | R4 `ro` |
| AE10 | the virtio structures do not state their alignment | T4 |

### 8.6 What the work itself showed (added with the code)

- **Shared structures of a device.** The first boot could not set up a disk queue. `struct virtio_pci_common_cfg` and the rings are `packed`, which tells
  the compiler that they may lie at any address. On RISC-V it then reads a 16-bit register byte by byte (`lbu 0x18`, `lbu 0x19`), and the device must
  not be read like that (virtio 1.x, 4.1.3.1). x86-64 and ARM allow accesses at any address, so nothing was seen there. The structures state their real
  alignment now; no field moves, and x86-64 stays byte-identical. Mutant AE10 takes it back.
  I read the other `packed` structures of the drivers: request headers, network headers, input events, e1000e descriptors and an ACPI table. Each
  belongs to one side at a time, so how they are read does not matter.
- **The thread pointer.** A program sets `tp` itself and the entry code saves it with the other registers. So a thread switch has nothing to load for it on
  RISC-V: `arch_switch_tls()` is empty there and `arch_set_tls()` on the other two. musl's `__set_thread_area` for RISC-V is a new overlay file.
- **T4 could be passed by luck.** Repeated on the split code, AD8 was green. Its first boot needed 5 ms for the 200 reads: the emulator's disk answered before
  the thread that asked had gone to sleep, so there was nobody to wake. Its second boot needed 3,819 ms and said `ok=0`, which the gate did not read. Now the
  root disk answers at most 1000 times a second, and a line with `ok=0` in either boot makes the gate red.
- **AE7** was planned as "programs run with interrupts off". RISC-V has no such state: in a program, supervisor interrupts are always on. The mutant masks the
  timer on the way out to the program instead.
- The stack protector: clang has only the global guard for riscv64 and refuses the option that names it, so the build leaves it out there.

### 8.7 Not part of this

One processor. No network, display or sound on the ports. No KASLR, kernel at the address where it was linked. No instruction beyond RV64GC.

## 9. P7: Apple Silicon

PRADYOS does not run on Apple Silicon, and nothing here says how far it is from that beyond the list below. There is no such machine in reach and CI has none.
Our gates know QEMU's `virt` machine only. No code is added: code that nobody can boot would be a claim without evidence.

What the ARM port shows is that the shared kernel runs on an ARM processor. These parts of it are tied to the `virt` machine:

| Here (`virt`, Cortex-A72) | On Apple's machines, as the Asahi Linux project documents them |
|---|---|
| QEMU loads the kernel and gives it a device tree | iBoot starts it after an owner has allowed that on the machine; it gets Apple's own device tree, which is not the usual format [1]. The project's loader m1n1 takes an arm64 `Image` and a device tree as payloads [2]. Our kernel is an ELF file. |
| interrupts through a GICv2 | an interrupt controller of Apple's own, AIC [3] |
| the timer is one of the controller's interrupts | the timer does not go through AIC, it arrives as FIQ [3]. Our kernel has no handler for FIQ. |
| PL011 serial port | another address (M1: `0x35200000` [4]); the pages do not say which kind |
| disks: virtio over PCI | NVMe behind a coprocessor with firmware of its own, ANS [1] |
| one processor; power through PSCI | other processors are started by registers of Apple's own [5]. Whether PSCI exists, the pages do not say. |

Not answered by the pages I read: the exception level a kernel starts in, whether 4 KiB pages can be used throughout (our page tables have no other size), what the
IOMMUs need, and the register interfaces of the disk. A port starts with these questions and with a machine.

[1] https://asahilinux.org/docs/platform/introduction/ · [2] https://asahilinux.org/docs/sw/m1n1-user-guide/ · [3] https://asahilinux.org/docs/hw/soc/aic/ ·
[4] https://asahilinux.org/docs/hw/soc/memmap/ · [5] https://asahilinux.org/docs/hw/cpu/smp/ (all read on 2026-12-29)

## 10. Limits

QEMU (TCG) only, not verified on real hardware. TCG emulates instructions, not the timing, the errata or the speculative behaviour of a family.

- aarch64: QEMU's `virt` machine with a Cortex-A72 only; one processor; no KASLR; its kernel does not run in the higher half.
- riscv64: QEMU's `virt` machine with its `rv64` processor and OpenSBI only; one processor; no KASLR; its kernel does not run in the higher half.
- Apple Silicon: not supported and not tested (section 9).
