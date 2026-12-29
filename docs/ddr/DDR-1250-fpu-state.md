# DDR-1250: The FPU state is right on every processor and at every start

Status: built; the CI results are in the pull requests. Not a checklist item: a repair of DDR-872 (`XSAVE`), found on 2026-12-26 by the gate of DDR-1249 (guests), the first boot here with `-cpu max` and more than one processor.

## 1. The defects

**D1. A machine with `XSAVE` and more than one processor panics.** `sched_init` sets `CR4.OSXSAVE` and `XCR0` on the boot processor. Both are registers of one processor. `smp_ap_entry` sets up SSE, SMEP, SMAP, machine checks, NX and `SYSCALL` for the others, but not these. The first switch to a program on another processor runs `XRSTOR`, which is `#UD` there.

- Artefact: `smoke-guest`, second boot (`-cpu max`, four processors): `#UD invalid opcode`, `RIP=0xFFFFFFFF80029B63`, which is the `xrstor` in `fpu_restore` of that kernel; then `[apfreeze]` and disk timeouts.
- [Likely] It hits practically every PC with two or more cores made since about 2011: `XSAVE` came with AVX or earlier. No gate had both `XSAVE` and several processors; DDR-872 checked `XSAVE` with one.

**D2. With `XSAVE`, a program starts with all SSE exceptions unmasked.** The state for a new thread is all zeroes, and DDR-872 says that `XSTATE_BV = 0` gives every register its initial value. That is not so for `MXCSR`: the standard form of `XRSTOR` loads it from memory whatever `XSTATE_BV` says. So `MXCSR` is 0 instead of 0x1F80, and the first inexact result (1.0 / 3.0) kills the program with `#XM`.

**D3. `fork` and thread creation copy old registers.** They copy the parent's saved area. That area is written when the parent is switched out; what the parent has done to the registers since then is missing. `MXCSR` and the x87 control word are kept across calls by the ABI, so a program that sets its rounding mode and forks gets a child with the old one.

**D4. `execve` hands the old program's registers to the new one.** Nothing resets them. The new program starts with the old rounding mode and exception masks and can read what the old one had in its vector registers.

## 2. The repair (`kernel/proc/sched.c`, `kernel/syscall/sys_exec.c`)

1. `sched_ap_enter`, which each other processor runs, sets the same `CR4` bit and the same `XCR0` as the boot processor chose. It does so after its wait for `sched_init`: the other processors come up before it, although the comment at `g_xsave_on` said the opposite. (A first version did it in `smp_ap_entry`, too early, and the gate was red with the same panic.)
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

**Mutants:** FP1 the other processors do not do this (the first boot panics); FP2 `XCR0` without AVX on the other processors (`#GP` on another processor, before F2 can print); FP3 start state all zeroes (F1, F3); FP4 `fork` without the save (F4); FP5 thread creation without the save (F4); FP6 `execve` without the reset (F5).

## 4. Limits

- **D5** a signal handler runs with the interrupted code's vector registers and `sigreturn` does not put them back (`signal_deliver` saves the general registers only). A handler that uses SSE can change the results of the code it interrupted. Repaired in section 5.
- All processors are taken to be alike, as everywhere in the kernel. One that lacks a feature of the boot processor stops with `#GP` at `XSETBV`, which the kernel reports.
- AVX-512 state is saved by the same instructions, but QEMU without KVM does not have it: not gated.
- QEMU (TCG) only, not verified on real hardware.

## 5. Amendment 1: signal handlers (D5)

Status: design before code; built on 2026-12-26, gate green locally.

**The defect.** [Certain] from the code. `signal_deliver` saves the general registers in `sig_saved` and starts the handler. The vector registers, `MXCSR` and the x87 state stay as they are, and `sigreturn` restores only the general registers. A signal can arrive between any two instructions of a program, so a handler that uses SSE, which every C function with a floating-point number or a copied structure may do, changes the numbers of the code it interrupted. The handler in turn starts with the rounding mode of whatever it interrupted.

**The repair.**

- A thread with a handler has one page for the interrupted state (`sig_fpu`). `sigaction` allocates it with the first handler and returns `-ENOMEM` if it cannot. `fork` and thread creation, which copy the handlers, allocate one too and fail as they do for want of other memory. It is freed with the thread. One is enough: a handler is not interrupted by another (`sig_active`).
- Before the handler: save the registers there, load the start state. After it: `sigreturn` loads them back.
- The saved state stays in the kernel. A program cannot change it, so nothing has to be checked when it is loaded. (Linux keeps it on the program's stack, where a handler may read and change it. No program here does.)
- `execve` ends a handler (`sig_active = 0`) and drops the handlers. The page stays for the next one.

**Gate, arm F6** in both boots of `smoke-fpu-state`: a program loads its own values and is signalled, eight times by itself and eight times by a child while it only counts. The handler checks that it has the start state, loads other values, and returns. The program's values must still be there. The line counts all three.

**Mutants:** FP7 `sigreturn` does not load the state back (F6); FP8 the handler starts without the start state (F6, `clean`). All eight were red locally on Dec 26, built on `4abff295`.

**Limit:** a handler cannot see or change the interrupted vector registers.

## 6. Amendment 2: the 64-bit forms (review of #267)

**The defect.** `fpu_save` and `fpu_restore` use `xsave`, `xrstor`, `fxsave` and `fxrstor`. In 64-bit mode these forms keep the x87 instruction and data pointers as 32 bits and a selector. Programs run above 512 GiB, so after a thread switch (since DDR-872), a `fork` or a signal (since this record) the pointers of an x87 error name the wrong place. Only a program that looks at the pointers sees it, usually a handler or debugger that reports an x87 error; numbers and control words are right.

**The repair.** `xsave64`, `xrstor64`, `fxsave64`, `fxrstor64` in the same places. The areas have the same size and layout.

**Gate, arm F7.** QEMU does not have the pointers: its `do_xsave_fpu` writes zeros there ("we don't write actual data, just zeros"), so no boot in CI can show the difference. The build machine's processor does have them. The four instructions therefore move into `kernel/proc/fpu_ops.h`, and `tools/ci/fpuptr.c` includes that header and runs on the build machine at the start of `smoke-fpu-state`:

- it divides by zero with the exception switched on and pending, because some processors keep the pointers only then;
- it saves with the kernel's instruction, clears the unit, loads with the kernel's instruction, and reads both pointers back with one of its own;
- both must be the addresses that were used, and both addresses must be above 4 GiB, or the test proves nothing and fails.

This is the only arm that runs on a real processor, and only the four instructions do, not the kernel around them.

**Mutants:** FQ1 `fxsave`, FQ2 `fxrstor`, FQ3 `xsave`, FQ4 `xrstor` in the old form (F7).

**Limit:** the arm needs an x86-64 build machine with `XSAVE`. Without one it fails and says so.
