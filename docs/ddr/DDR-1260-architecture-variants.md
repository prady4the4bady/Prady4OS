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

## 6. Limits

QEMU (TCG) only, not verified on real hardware. TCG emulates instructions, not the timing, the errata or the speculative behaviour of a family.

- aarch64: QEMU's `virt` machine with a Cortex-A72 only; one processor until P4; no KASLR; its kernel does not run in the higher half.
