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

## 5. Limits

QEMU (TCG) only, not verified on real hardware. TCG emulates instructions, not the timing, the errata or the speculative behaviour of a family.
