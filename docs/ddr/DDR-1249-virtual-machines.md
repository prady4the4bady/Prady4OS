# DDR-1249: Virtual machines

Status: design. Checklist: C5.2, "hypervisor support (VT-x, AMD-V), checkpoint and restore", exit gate "guest-boot". Branch `c52-guest`, on top of DDR-1248.

## 1. What is needed and what exists

- [Certain] Nothing in the tree uses VT-x or AMD-V. DDR-837 ("agent checkpoint") saves an agent's notes; it has nothing to do with guests.
- "Checkpoint and restore" stands in the same checklist line as the hypervisor, so it is read here as: **a guest can be saved to a file and go on later**. Saving ordinary processes would be a different and larger item, and nothing in V1 asks for it.

**What can be tested, and where:**

| Processor feature | QEMU without KVM (CI and here) | Bochs 2.7 |
|---|---|---|
| AMD-V with nested paging | yes (`-cpu qemu64,+npt`) | yes |
| VT-x | **no**: QEMU does not emulate it without KVM, and `/dev/kvm` does not exist here | yes, with EPT |

So AMD-V gets a gate in CI. VT-x can only be run under Bochs. Installing Bochs in CI is a workflow change, which is the operator's, so VT-x is tried by hand and labelled "not gated".

## 2. Parts

1. **P1:** guests on AMD-V, `SYS_VM`, gate `smoke-guest`.
2. **P2:** checkpoint and restore, and `VMM`, a program that runs a guest from a disk image.
3. **P3:** VT-x behind the same calls.

## 3. Shape

- **The kernel does only what needs ring 0**: switching to the guest, its memory, its processor state. Everything a guest sees as a device is the monitor's, an ordinary program. That is the split KVM has, for the same reason: a mistake in a device model is then not a mistake in the kernel.
- **One virtual processor per guest.** Several would need a local APIC model and shared-state rules that nothing in V1 needs.
- **A guest's memory belongs to the guest, not to the monitor.** The monitor copies in and out with calls. Lending the monitor's own pages would tie nested tables to swap, copy-on-write, `munmap` and `fork`, each a way to leave a guest with a page that belongs to someone else.
- **Pages are given at first touch**, zeroed, and paid for by the monitor's resource group. A guest never sees old contents.
- A guest belongs to one process. `fork` does not pass it on; with the last thread of the process it is destroyed.

### 3.1 Who may

Only root with an unconfined profile (`cred_is_root()`, `mac_may(MAC_ROOT)`), everything else gets `-EPERM`. This widens nothing for any program that exists. Opening it to others is a question for later, with the operator.

### 3.2 `SYS_VM` (161): `(op, handle, ptr, len)`

| Op | Meaning |
|---|---|
| `INFO` | which kind (1 AMD-V, 2 VT-x), limits; `-ENODEV` without support |
| `CREATE` | `len` = memory in MiB, 1 to 128; returns a handle |
| `DESTROY` | gives everything back; `-EBUSY` while it runs |
| `GET`, `SET` | the whole processor state, `struct vm_state` |
| `READ`, `WRITE` | copy between guest memory and the caller |
| `RUN` | run until something happens, `struct vm_run` |

Four guests at most in the whole system. A handle is slot plus generation, and is valid only for the process that made it (`-EBADF` otherwise), as for sound streams.

**`RUN` ends with:** `IO` (port, size, direction, value), `HLT`, `TIME` (the caller's time limit), `MEM` (an address outside the guest's memory), `SHUTDOWN` (triple fault), `FAIL` with a code (state the processor refuses, or something not supported). A signal ends it with `-EINTR`.

- The answer to an `IN` is given with the next `RUN`. Until then the guest's instruction pointer stays on the `IN`, so a guest saved at that moment is complete: it asks again.
- The caller may pass one interrupt vector. The processor delivers it when the guest allows interrupts. `RUN` says whether it is still waiting; a second one is refused with `-EBUSY` until then.

## 4. The switch (AMD-V)

For every entry, with interrupts off:

1. `EFER.SVME` on, `VM_HSAVE_PA` set. **Both are taken back after the exit**, so nothing of it is left when the machine sleeps, a processor is parked, or no guest runs.
2. The thread's own FPU state is saved, the guest's loaded. If the kernel uses `XSAVE`, `XCR0` is cut down to x87 and SSE first: otherwise a guest that sets `CR4.OSXSAVE` could read the upper halves of another program's AVX registers.
3. `clgi`, `sti`, `vmsave` host, `vmload` guest, `vmrun`, `vmsave` guest, `vmload` host, `cli`, `stgi`. No C code runs between the two host lines: the kernel finds its processor data through `%gs`.
4. The other way round.

**The host keeps the machine.** Interrupts, NMI, SMI, INIT and machine checks end the guest's turn. After each exit the loop opens a short window with interrupts on, so ticks and rescheduling happen as always; then it looks at signals and the time limit. A guest that spins with its interrupts off costs what a program that spins costs.

**Address-space number 1, and the TLB is flushed at each entry.** That is slower than it could be. It is right after a move to another processor, after another guest, and after a guest's memory was given back, without bookkeeping that could be wrong.

## 5. What a guest cannot do

| Guest | Handling |
|---|---|
| any port | all intercepted, goes to the monitor; string forms end with `FAIL` in V1 |
| any MSR | all intercepted. `EFER` (only `SCE`, `LME`, `NXE`), `FS/GS/KERNEL_GS` base, `STAR` and its family, `SYSENTER`, `PAT`, `TSC` and `APIC_BASE` (reads: no APIC) work on the guest's own values. Everything else is `#GP` in the guest |
| `CPUID` | only features that work in a guest are shown; the hypervisor bit is set |
| `VMRUN`, `VMLOAD`, `VMSAVE`, `STGI`, `CLGI`, `SKINIT`, `INVLPGA`, `VMMCALL`, `MONITOR`, `MWAIT`, `RDTSCP`, `XSETBV`, `RDPMC` | `#UD` in the guest (`RDPMC`: `#GP`) |
| `INVD`, `WBINVD` | skipped |
| `#DB`, `#AC` | intercepted and given back to the guest. Without that a guest can keep the processor inside its microcode for ever (CVE-2015-5307, CVE-2015-8104) |
| `RSM` | `#UD` |
| task switch | `FAIL` |
| nested page fault inside its memory | a zeroed page |

**State from the monitor is not trusted either.** `SET` copies it, masks `MXCSR` to the bits the processor has (loading others faults in the kernel), keeps `SVME` set and the intercepts out of reach. The rest is checked by `VMRUN` itself, which refuses bad combinations.

**Instruction length.** Real processors since family 10h report where the next instruction starts, and that is used when present. QEMU does not. Then the length is that of the instruction without prefixes (`CPUID`, `RDMSR`, `WRMSR`, `INVD`, `WBINVD` 2, `HLT` 1). A guest that writes a prefix before one of them goes wrong on QEMU only. Port exits always report it.

**An exit in the middle of an interrupt's delivery** (the guest's stack page did not exist yet, for example) is remembered by the processor in `EXITINTINFO`, and has to be put back with the next entry, or that interrupt is lost. Software interrupts are not put back: the guest's instruction pointer still stands on the instruction.

### 5.1 Machines that do not confine a guest without paging

Found on the first boot of the gate (2026-12-26). QEMU 8.2.2 without KVM uses the nested tables only while the *guest* has paging on (`get_physical_address` in `target/i386/tcg/sysemu/excp_helper.c`: with the guest's `CR0.PG` clear it goes to "No translation needed"). A guest in real mode then reads, writes and runs the **host's** physical memory. The first guest here ran PRADYOS's own boot sector, which was still at 0x7C00, instead of its own code. The manual says otherwise (nested paging translates every guest address), so this is the emulator's defect.

A guest that can write the kernel's memory is not acceptable on any machine, so the kernel asks the machine once, before the first guest:

- A guest of two pages starts in real mode at address P. Host page P holds `HLT`; the nested table maps P to another page, which holds `OUT`. Both only end the turn, so the test is harmless whichever runs. `OUT` means that the nested tables were used.
- If they were not, `INFO` says `paged = 1`, `RUN` refuses a guest whose `CR0.PG` is clear, and the selective `CR0` intercept is on: a guest that changes any `CR0` bit except `TS` and `MP` ends with `FAIL` (code 0x65). So it can never leave paging. A monitor starts its guest with paging on, through `SET`.

Two smaller things. QEMU delivers an interrupt whose class equals the guest's `CR8`; the manual wants it to be higher. The gate uses a class below, where both agree. And QEMU 8.2.2 stops with a failed assertion (`tcg_handle_interrupt` without its lock) when a guest itself lowers `CR8` below an interrupt that waits. The gate lets the monitor lower it, with `GET` and `SET`, which also shows that a waiting interrupt survives them; the guest's own way is not gated.

VT-x without "unrestricted guest" has the same rule for another reason, so P3 can report it in the same way.

**Consequence for the gate:** in CI the guest starts with paging on. The start in real mode is **not gated**; it is tried by hand under Bochs, whose AMD processor models have nested paging.

## 6. Gate `smoke-guest`

`user/guesttest.c` is the monitor and `user/guest.asm` the guest, a start in real mode that goes on to 64-bit mode with its own page tables, or a start in 64-bit mode with the monitor's (section 5.1), then its own interrupt table and a ring 3. Three boots: AMD-V with one processor; `-cpu max` with four, where `XSAVE` is on and the monitor moves between processors; a processor without AMD-V.

| Arm | Checks |
|---|---|
| V1 | kind and limits; an ordinary user gets `-EPERM` for each call; another process's handle is `-EBADF`; bad sizes, pointers and ops |
| V2 | the guest starts, its serial output is exactly the expected text, ring 3 and `SYSCALL` work. In QEMU a start in real mode is refused |
| V3 | 50 timer interrupts, each seen once and in order, first woken from `HLT`, and none while the guest has interrupts off. The first one arrives on a stack page that does not exist yet (section 5) |
| V4 | the guest writes a pattern over 16 MiB; every page read back by the monitor is right; memory never touched reads as zero, also when the machine's pages held something else before |
| V5 | an address after the guest's memory ends the turn with exactly that address |
| V6 | an endless loop with interrupts off: `TIME` close to the limit, and another process got its share meanwhile |
| V7 | guest FPU registers survive exits; the monitor's own are untouched, with `XSAVE` also the upper halves, and the guest cannot read them |
| V8 | unknown MSRs `#GP`, `VMRUN` and the others `#UD`, `EFER` shows no `SVME`, `CPUID` hides what section 5 says |
| V9 | a triple fault is `SHUTDOWN`; a state the processor refuses is `FAIL`; reserved `MXCSR` bits are harmless |
| V10 | a process killed in the middle of `RUN` dies at once, and all its guest's pages come back |
| V11 | without AMD-V every call is `-ENODEV` |
| V12 | on a machine as in section 5.1 a guest cannot change `CR0` |

**Mutants**, each on its own arm: GV1 no permission check (V1); GV2 owner not compared (V1); GV3 `EXITINTINFO` dropped (V3); GV4 interrupt delivered without looking at the guest's flag (V3); GV5 the guest's pages not zeroed (V4); GV6 nested fault outside the memory gets a page (V5); GV7 no window after an exit (V6); GV8 host FPU state not restored (V7); GV9 `XCR0` left alone (V7, second boot); GV10 an unknown MSR reads as 0 instead of `#GP` (V8); GV11 `VMRUN` family let through to skip (V8); GV12 `MXCSR` not masked (V9: the kernel faults); GV13 pages not given back at exit (V10); GV14 the signal check left out (V10); GV15 the test's answer turned round to "confined" (V2); GV16 no `CR0` intercept (V12).

## 7. Limits

- The start in real mode is not gated (section 5.1).
- The gate's second boot (`XSAVE`, four processors) needs DDR-1250: without it the kernel panics on every such machine, guests or not. That boot found it.
- One processor per guest, no nested guests, no string port instructions, no devices in the guest's memory space, no PCI.
- An ordinary operating system needs a firmware, an interrupt controller, a timer and a disk that it knows. Those are device models for the monitor. V1 has a serial port, a timer interrupt and a halt; what runs is a guest written for it.
- **Not a defence against a hostile guest on real hardware.** Speculation attacks across the guest border (Spectre type 2, L1TF, MDS and their successors) need microcode-dependent steps at each switch that cannot be tested here. Until then guests are for code one would run as root anyway.
- QEMU (TCG) only, not verified on real hardware.
