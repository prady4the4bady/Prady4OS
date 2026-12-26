# DDR-1250: The FPU state is right on every processor and at every start

Status: design. Not a checklist item: a repair of DDR-872 (`XSAVE`), found on 2026-12-26 by the gate of DDR-1249 (guests), the first boot here with `-cpu max` and more than one processor.

## 1. The defects

**D1. A machine with `XSAVE` and more than one processor panics.** `sched_init` sets `CR4.OSXSAVE` and `XCR0` on the boot processor. Both are registers of one processor. `smp_ap_entry` sets up SSE, SMEP, SMAP, machine checks, NX and `SYSCALL` for the others, but not these. The first switch to a program on another processor runs `XRSTOR`, which is `#UD` there.

- Artefact: `smoke-guest`, second boot (`-cpu max`, four processors): `#UD invalid opcode`, `RIP=0xFFFFFFFF80029B63`, which is the `xrstor` in `fpu_restore` of that kernel; then `[apfreeze]` and disk timeouts.
- [Likely] It hits practically every PC with two or more cores made since about 2011: `XSAVE` came with AVX or earlier. No gate had both `XSAVE` and several processors; DDR-872 checked `XSAVE` with one.

**D2. With `XSAVE`, a program starts with all SSE exceptions unmasked.** The state for a new thread is all zeroes, and DDR-872 says that `XSTATE_BV = 0` gives every register its initial value. That is not so for `MXCSR`: the standard form of `XRSTOR` loads it from memory whatever `XSTATE_BV` says. So `MXCSR` is 0 instead of 0x1F80, and the first inexact result (1.0 / 3.0) kills the program with `#XM`.

**D3. `fork` and thread creation copy old registers.** They copy the parent's saved area. That area is written when the parent is switched out; what the parent has done to the registers since then is missing. `MXCSR` and the x87 control word are kept across calls by the ABI, so a program that sets its rounding mode and forks gets a child with the old one.

**D4. `execve` hands the old program's registers to the new one.** Nothing resets them. The new program starts with the old rounding mode and exception masks and can read what the old one had in its vector registers.

## 2. The repair (`kernel/proc/sched.c`, `kernel/apic/smp.c`)

1. `sched_fpu_ap()`, called on each other processor right after `cpu_enable_sse()`: the same `CR4` bit and the same `XCR0` as the boot processor chose. Nothing to do without `XSAVE`.
2. The start state is written down, not captured: all zeroes, control word 0x37F, `MXCSR` 0x1F80. The first 512 bytes mean the same to `FXRSTOR` and `XRSTOR`, so one state serves both. (Without `XSAVE` it was a copy of the boot processor's registers, with whatever the firmware had left in them.)
3. `fork` and thread creation save the caller's registers first, then copy.
4. `execve` loads the start state when it can no longer fail.

## 3. Gate `smoke-fpu-state`

`user/fpustate.c`, a test program in the probe pack. Two boots: `-cpu max` with four processors, and the default processor (no `XSAVE`) with one.

| Arm | Checks |
|---|---|
| F1 | a new program has `MXCSR` 0x1F80, control word 0x37F, and empty vector registers |
| F2 | eight processes, each with its own values in `YMM` registers (`XMM` without AVX), are pinned from processor to processor and preempted; every value stays. First boot: four processors |
| F3 | 1.0 / 3.0 in SSE does not end the program |
| F4 | a child of `fork` has the registers and `MXCSR` that its parent had at the call, and so has a new thread |
| F5 | a program started by `execve` finds the start state, not its predecessor's |

**Mutants:** FP1 no `sched_fpu_ap()` (the first boot panics); FP2 `XCR0` without AVX on the other processors (F2); FP3 start state all zeroes (F1, F3); FP4 `fork` without the save (F4); FP5 thread creation without the save (F4); FP6 `execve` without the reset (F5).

## 4. Limits

- **D5, known and not repaired here:** a signal handler runs with the interrupted code's vector registers and `sigreturn` does not put them back (`signal_deliver` saves the general registers only). A handler that uses SSE can change the results of the code it interrupted. It needs its own design (where the saved state lives), which comes next as an amendment.
- All processors are taken to be alike, as everywhere in the kernel. One that lacks a feature of the boot processor stops with `#GP` at `XSETBV`, which the kernel reports.
- AVX-512 state is saved by the same instructions, but QEMU without KVM does not have it: not gated.
- QEMU (TCG) only, not verified on real hardware.
