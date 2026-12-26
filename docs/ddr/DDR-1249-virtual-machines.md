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

Three smaller things. QEMU never looks at the intercept for `RDTSCP`: its translation of the instruction asks only about the one for `RDTSC` (`helper_rdtsc`). A guest that uses it although `CPUID` does not offer it gets the time and the host's `TSC_AUX`, which PRADYOS leaves at zero, instead of `#UD`. That line of section 5 is **not gated**; the gate prints what happened. QEMU delivers an interrupt whose class equals the guest's `CR8`; the manual wants it to be higher. The gate uses a class below, where both agree. And QEMU 8.2.2 stops with a failed assertion (`tcg_handle_interrupt` without its lock) when a guest itself lowers `CR8` below an interrupt that waits. The gate lets the monitor lower it, with `GET` and `SET`, which also shows that a waiting interrupt survives them; the guest's own way is not gated.

**One more, found by part 2's gate (2026-12-26): with several processors, QEMU can switch CPU 0's nested paging on or off by itself.** `cpu_clear_ignne` (`target/i386/tcg/sysemu/fpu_helper.c`) clears a bit in the **first** processor's `hflags2` with a plain read, change and write. `FXRSTOR` and `XRSTOR` call it on whichever processor runs them, without a lock. The same word holds the flag "translate through the nested tables". If CPU 0 enters or leaves a guest between that read and that write, the old flag comes back: the guest runs without its nested tables, or the host runs with the guest's. Both end the guest with a triple fault here. In the first case the guest is using the host's memory, as above.

Measured with a guest restored 16 times per boot, four processors, the monitor pinned to one of them:

| Setting | Guests that ended with a fault |
|---|---|
| pinned to CPU 0 | 22 of 32 |
| pinned to CPU 2 | 0 of 48 |
| not pinned, all processors in one emulator thread | 0 of 16 |

Real processors keep such state to themselves, so the kernel is not changed for it. Boots of the guest gates with more than one processor use `QEMU_ONE_THREAD=1`: the scheduler still moves the monitor between processors, but two processors never run at the same instant. **Guests on two processors truly at once are therefore not gated.** On this emulator, with several processors and one thread for each, guests are neither reliable nor confined.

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

**Mutants**, each on its own arm: GV1 no permission check (V1); GV2 owner not compared (V1); GV3 `EXITINTINFO` dropped (V3); GV4 interrupt delivered without looking at the guest's flag (V3); GV5 the guest's pages not zeroed (V4; most other arms fail as well); GV6 nested fault outside the memory gets a page (V5); GV7 no window after an exit (V6); GV8 host FPU state not restored (V7); GV9 `XCR0` left alone (V7, second boot); GV10 an unknown MSR reads as 0 instead of `#GP` (V8); GV11 `VMRUN` family let through to skip (V8); GV12 `MXCSR` not masked (V9: the kernel faults); GV13 pages not given back at exit (V10); GV14 the signal check left out (V10); GV15 the test's answer turned round to "confined" (V1 `paged`; then every guest fails); GV16 no `CR0` intercept (V12).

All sixteen were red locally on Dec 26, built on `c2206514`, each on the arm above.

## 7. Limits

- The start in real mode is not gated (section 5.1).
- The gate's second boot (`XSAVE`, four processors) needs DDR-1250: without it the kernel panics on every such machine, guests or not. That boot found it.
- One processor per guest, no nested guests, no string port instructions, no devices in the guest's memory space, no PCI.
- An ordinary operating system needs a firmware, an interrupt controller, a timer and a disk that it knows. Those are device models for the monitor. V1 has a serial port, a timer interrupt and a halt; what runs is a guest written for it.
- **Not a defence against a hostile guest on real hardware.** Speculation attacks across the guest border (Spectre type 2, L1TF, MDS and their successors) need microcode-dependent steps at each switch that cannot be tested here. Until then guests are for code one would run as root anyway.
- QEMU (TCG) only, not verified on real hardware.

## 8. Part 2: `VMM.ELF`, checkpoint and restore

Status: built on branch `c52-vmm`; gate `smoke-vmm` below.

**No new system call.** A guest is its `struct vm_state`, its pages, and the state of its devices. The first comes from `GET`. `READ` returns how many of the pages it was asked for exist, so asked page by page it also says which ones need saving. The devices are the monitor's own.

### 8.1 The monitor

`VMM.ELF`, a shipped program on the disk, not in the kernel image. Root only, because `SYS_VM` is.

- `run /VMM.ELF <guest.elf> [MiB]` starts a guest, 32 MiB unless told otherwise.
- `run /VMM.ELF -r <file>` goes on with a saved one.
- **Ctrl-]** is the monitor's key: then `s` saves to the guest's name with the ending `.SAV` and stops, `q` stops without saving, Ctrl-] sends a Ctrl-]. Every other byte goes to the guest.
- The console has no way to ask whether input is there, so a second thread waits in `read` and hands bytes over. It ends with the process. A thread that is being killed must not take a byte from the console along, because that byte was typed for the next reader. So `read` on the console asks for signals **before** it takes a byte, a pending `SIGKILL` included.
- Its exit code is the guest's, or 125 for an error of its own.

**A guest is a static 64-bit ELF file**, not a disk image as section 2 said. A boot sector starts in real mode, which section 5.1 forbids in QEMU, and expects a firmware, which there is not. The monitor checks each segment (inside the memory, above 0x10000, file part inside the file, no overlap), loads it at its physical address and starts it in 64-bit mode at the entry point, interrupts off, with its memory mapped one to one below 0x10000, a flat code and data segment, and the memory size in `RDI`.

**Devices**, all by ports:

| Port | |
|---|---|
| 0x3F8 to 0x3FF | a serial port as far as a polling or interrupt-driven driver needs one: data, line status, "data ready" interrupt enable. Vector 33 when input arrives |
| 0x510, write 32 bits | a timer interrupt, vector 32, every so many ms, 1 to 60000; 0 stops it |
| 0x514, write 32 bits | the guest is done; the low 8 bits are its exit code |

Any other port reads as all ones and ignores writes, as on a PC. An address outside the memory, a triple fault or `FAIL` ends the guest with a line that says so.

At most one timer interrupt waits. If the guest was too slow for several, it gets one: time in a guest that was stopped is not made up. The same holds after a restore.

### 8.2 The file

A header (magic, version, memory size, `struct vm_state`, device state, number of pages), then for each page its address and its 4096 bytes in rising order, then the CRC-32 of everything before it. Pages of zeroes are left out.

- **Saving** writes `<name>.TMP`, calls `fsync`, and only then renames it. A full disk leaves the older file as it was. On FAT a rename removes the older name first, so a crash exactly between the two leaves only `<name>.TMP`, which is complete. A write refused by the rate limit (`-EAGAIN`) is tried again.
- **The guest is stopped first**, with a run that takes no more input. A port read that has no answer yet is saved as not executed (section 3.2), a waiting interrupt as waiting.
- **Restoring** reads everything into a new guest and checks it before the guest runs one instruction: magic, version, sizes, addresses (whole pages, rising, inside the memory), length and CRC. Otherwise nothing runs.
- The CRC finds damage, not malice. Who can write the file can write the guest. It is made with mode 0600.
- A file goes on under the same kind of processor. The guest's `CPUID` is the machine's, less what section 5 hides, so another model may lack something the guest found. The file holds the processor's vendor and feature words, and a restore refuses if one is missing now.

### 8.3 Gate `smoke-vmm`

`user/vmguest.c`, a small guest: it prints numbered ticks, answers each line typed with the same line in capitals and the number of lines so far, and keeps a pattern in 4 MiB of memory and in its `XMM` registers that it checks at every tick. Two boots with the same disk, driven through the console.

| Arm | Checks |
|---|---|
| W1 | the guest starts, ticks are numbered without a gap, a typed line comes back |
| W2 | Ctrl-] `s` saves; the file has the pages in use and not the whole memory |
| W3 | **after a reboot** the guest goes on: the next tick and line numbers, the pattern, the registers |
| W4 | a file with one changed byte, one cut short, one with a page outside the memory, and one from a processor with more features are each refused, and the guest prints nothing |
| W5 | ELF files with a segment outside the memory, or cut short, are refused; the guest's exit code reaches the shell |
| W6 | the shell works afterwards and gets every byte typed at it: the reader is gone, and so is the guest (four free) |
| W7 | saving over an older file with the disk full leaves the older one, and it still restores |

The second boot has four processors in one emulator thread (section 5.1, last part).

| Mutant | What it breaks | Red on |
|---|---|---|
| VM1 | device state not saved | W3, tick numbers |
| VM2 | the guest's FPU state left out of the file | W3, registers |
| VM3 | one page in use left out | W2, number of pages; W3, memory |
| VM4 | CRC not compared | W4, changed byte |
| VM5 | page address not checked | W4, order |
| VM6 | processor features not compared | W4, processor |
| VM7 | the segment check left out | W5: the monitor's own message is missing (the kernel still refuses the write) |
| VM8 | written straight to its name | W7 |
| VM9 | the monitor leaves with `thread_exit` only, so its reader stays | W5, exit code; W6 |

**Not gated:** the order in the console's `read` (8.1): losing a byte needs the kill to arrive between two of its lines. A waiting interrupt that a save would lose, and a port answer already taken from the console when Ctrl-] arrives.

### 8.4 Limits

- No disk and no network for guests, so what runs is written for these devices.
- One console, so one guest in front at a time.
- Not saved while running: the guest stands still from the key until the file is written.
