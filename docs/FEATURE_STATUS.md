# PRADYOS — Feature status (measured 2026-10-14, DDR-1166)

**How this was produced.** Every status below was checked against the tree at
`repo-audit-ddr1166` (stacked on the USB piece-5 tip `fdb5097`). A feature is
**gated** only if a `smoke-*` target with that name exists in the `Makefile`
AND is assigned in `tools/ci/gate_shards.txt`. `make ci-shard-check` reads
**188 gates, 10 shards, 6 excluded**. `kernel.bin` = `d8d48f39c25e0ff9`, 1,483,146 B,
warning-clean at `-Werror` after a clean rebuild.

**Added 2026-11-12 (DDR-1201, DDR-1200; CodeRabbit on #123): a second way to be gated.** A gate that rebuilds the kernel with a test flag cannot run in a shard, because every shard asserts that `kernel.bin` did not change while its gates ran. Such a gate counts as **gated** when its `smoke-*` target exists in the `Makefile`, it is in `.github/workflows/ci.yml`'s `flag-gates` matrix, and `tools/ci/shard_check.sh` excludes it from the shards with that reason. Three gates use this path: `smoke-zanchor`, `smoke-rcu` and `smoke-lockdep` (DDR-1209).

**Re-measured 2026-10-15 on the combined tree `d201c2c`** (after #43, #44, #46,
#47 merged without a combined-tree run): `make ci-shard-check` reads **193 gates,
10 shards, 6 excluded**; `kernel.bin` = `7d429743e211a591`, **1,503,626 B**
(69,238 B headroom), warning-clean at `-Werror`; `tools/ci/hygiene_check.sh`
ALL TEN PASSED; `smoke-shell` rc=0 locally. Statuses below are unchanged except
where marked.

Status words:

* **gated**: built, and asserted by a CI-registered gate.
* **partial**: part of the stated scope is built and gated; the rest is listed.
* **ungated**: built, with no gate asserting it.
* **not started**: no code.
* **deferred**: recorded operator deferral; do not pull forward.

Gates that exist only on `dev/phase1-seyp3n` (PR #29, not yet in
`dev/phase1`) are marked `(seyp3n)`.

## Boot, CPU, memory

| Feature | Status | Gate(s) | Use case |
|---|---|---|---|
| BIOS MBR + stage2 boot | gated | `smoke` (every gate boots this) | Boot on legacy firmware and in QEMU |
| UEFI loader | gated | `smoke-uefi` | Boot on modern firmware |
| UEFI GOP framebuffer | gated | `smoke-gop` | Display on UEFI machines without a GPU driver |
| Mouse pointer without a GPU driver | gated | `smoke-gop` (M1 to M4) | DDR-1252; painted by the compositor |
| Hybrid ISO (BIOS + UEFI) | gated | `smoke-iso-x86`, `smoke-iso-userspace` | Bootable release media; live OS on SFS root |
| Install to disk | gated | `smoke-install` | Install from the live ISO and boot the installed disk |
| Buddy PMM, poison | gated | `smoke-pmm-poison` | Physical memory; catches use-after-free |
| More than 1 GiB of memory | gated | `smoke-highmem` | BIOS only: starts with 2 and 6 GiB, but uses the first 1 GiB (DDR-1278). UEFI with more than 1 GiB does not start yet (DDR-1279) |
| NUMA topology / alloc / steal | gated | `smoke-numa`, `smoke-numa-alloc`, `smoke-numa-steal` | Node-local memory and scheduling |
| COW fork, shared-PTE accounting | gated | `smoke-cowfork`, `smoke-sharedpte` | Cheap fork |
| Demand-paged user stack | gated | `smoke-stack-demand` | Stacks grow on use; guard page kills overflow |
| Swap: swap entries, an encrypted disk swap store (AEAD per page), clock reclaim under memory pressure (DDR-1190 A1 and A2, C2.1 P1a #174, P1b #175) | gated (emulated-verified; not verified on real hardware) | `smoke-swapent`, `smoke-mempressure` A–M | A failing swap device is not gated (A2.18); no mutant shows arm C (at-rest scan), D or K red |
| Page cache with dirty-page write-back, `fsync` (126), `sync` (127) (DDR-1190 A3, C2.1 P2 #177) | gated (emulated-verified; not verified on real hardware) | `smoke-pagecache` | Writes are deferred on every filesystem (A3.17); a write the buffer cannot take (over 64 KiB, table full, a partial last page) goes through. ext4 is read-only. No VFS open-file references (A3.16, accepted; C2.2) |
| Working-set control: a per-process soft resident limit, `SYS_MEM_SOFTLIMIT` (129), reclaimed first; fork entry snapshot (DDR-1190 A4, DDR-1212, C2.1 P3 #181) | gated (emulated-verified; not verified on real hardware) | `smoke-mempressure` G, G0, J, FS | Own process only (another process's limit waits for C2.2 capabilities); counts mmap-arena pages only; repayment (A4.10) and A4.11 are not gated |
| Memory locking: `mlock`/`munlock` (130, 131) on whole pages of one private mmap area; locked pages are never evicted; 16 pages per process; shared areas refused (DDR-1190 A5, C2.1 P4a #183) | gated (emulated-verified; not verified on real hardware) | `smoke-mempressure` H0, H, H1, H2, H5, H4, H3 | No `mlockall`, `MCL_FUTURE` or `mlock2`; fork does not copy the lock; agents' `-EPERM` and the prefault's error path are not gated |
| Kernel W^X + CR0.WP | gated | `smoke-wxkernel` | Kernel text is not writable, even from ring 0 |
| SMEP / SMAP | gated | `smoke-smep`, `smoke-smap` | Kernel cannot execute or read user pages by accident |
| Spectre/Meltdown mitigations, exposure line | gated | `smoke-mitigations`, `smoke-cpuexposure` | States whether this CPU is exposed |
| Machine check (#MC) | gated | `smoke-mce` | A hardware fault reports instead of triple-faulting |
| KASAN UAF regression | gated (seyp3n) | `smoke-kasan-uaf` | Freed memory read is caught |
| Kernel sanitizer, addresses and unwritten memory | gated | `smoke-san-addr` | A test kernel (`SAN=addr`, never shipped) checks every load and store of the kernel and lwIP, and every byte given to a program, a disk or the network, on heap objects and pages (DDR-1262 part 1). Not stack or global variables. QEMU only, not verified on real hardware |
| Kernel sanitizer, undefined behaviour | gated | `smoke-san-ub` | A test kernel (`SAN=ub`, never shipped) checks arithmetic, shifts, indexes, pointers and addresses while the test programs run; accesses through pointers to `volatile` are not covered (DDR-1262 part 2) |
| Kernel sanitizer, races between processors | gated | `smoke-san-race` | A test kernel (`SAN=race`, never shipped) samples memory accesses and reports a value that another processor or an interrupt changes at the same moment; finds only what meets in a boot, and not wrong memory order (DDR-1262 part 3). QEMU only |
| Fuzzer for system calls, steered by the code it reaches | built; gate not yet run in CI | `smoke-fuzz` | A test kernel (`SAN=fuzz`, never shipped) runs random programs of system calls and keeps those that reach new code (DDR-1264 part 1). It found three of the nine defects listed in DDR-1264 section 7. One emulated machine, about ten programs a second. QEMU only |
| Fuzzer for what comes from outside: SFS, ext4, FAT32, partition table, PRADYOS Drive, ELF, USB descriptors, AML, network packets | built; gate not yet run in CI | `smoke-fuzz-host` | The kernel's own source files, built as programs for the build machine, with checks for addresses and undefined behaviour (DDR-1264 parts 2 and 3). Not covered: locking, interrupts, devices. Long runs are open (part 4). It says what was tested and for how long, not that there are no defects |
| CPU model matrix | partial | `smoke-chipset` (4 QEMU models) | Runtime CPUID dispatch exists for ERMS (memcpy/memset) and NX/SMEP/SMAP/MCE; no per-microarchitecture code paths beyond that. Log path fixed in DDR-1166 §3. |
| KASLR (kernel image, 510 slots of 2 MiB) | gated | `smoke-kaslr`; build-time `kreloc.py --verify` and `--slide-check` | The kernel address varies between boots (DDR-1179, C1.7): about 9 bits, and two boots can draw the same slot; a TSC-sourced slot is labelled `weak`. QEMU only, not verified on real hardware |
| x86-64 processor families: ten QEMU models with four processors each; UMIP where the processor has it | gated (locally; not yet in CI) | `smoke-cpu-family` | DDR-1260 P1 |
| aarch64: shared kernel, disks, SOVEREIGN FS, FAT32 and PRISM on QEMU's `virt` machine, one processor, no network or display | gated (locally; not yet in CI) | `smoke-aarch64` | DDR-1260 P3–P5 |
| riscv64: the same as aarch64 | gated (locally; not yet in CI) | `smoke-riscv64` | DDR-1260 P6 |

## Scheduler, SMP, IPC

| Feature | Status | Gate(s) | Use case |
|---|---|---|---|
| SMP bring-up, per-CPU runqueues, stealing, resched IPI | gated | `smoke-smp`, `smoke-smpsched`, `smoke-smppreempt`, `smoke-percpu-sched`, `smoke-resched`, `smoke-rqstress`, `smoke-rqstress-liveness`, `smoke-crosswake` | Multicore scheduling |
| TCB freed-while-queued fix | gated | `smoke-rqfree` | Reaper cannot free a queued thread |
| Tick sweep ends when the current thread is off the ring (#115, DDR-1201) | gated in a test build with the window held open (emulated-verified; not verified on real hardware) | `smoke-zanchor` A, B | A timer tick cannot loop forever on a thread that is exiting |
| Kernel RCU grace periods: IF-off read sections, tick-counter grace periods; first user, the timer-tick timed-wake sweep (DDR-1200, C1.4 P5a and P5b) | gated in a test build (emulated-verified; not verified on real hardware) | `smoke-rcu` RA, RB, RC, RD, RE, RF | Kernel code can read shared structures without a lock and free them only when no reader can still see them. The timer tick now times out waits without taking the scheduler lock, and a thread's memory is freed only after a grace period |
| Clocks and sleep: `CLOCK_MONOTONIC` and `CLOCK_REALTIME` on the TSC through the vDSO, `SYS_CLOCK_GETTIME` (120), `SYS_NANOSLEEP` (121) (C1.5 P1, DDR-1188) | gated (emulated-verified; not verified on real hardware) | `smoke-schedclass` A, B, B2, B3 | Time that never goes back; a sleep that never ends early and can be interrupted |
| One-shot LAPIC timers: a sleep can end between ticks, also beside a busy ordinary thread, and while threads start on the same CPU (C1.5 P2, DDR-1188 A3, A11 and A12, #251) | gated (emulated-verified; not verified on real hardware) | `smoke-schedclass` C, C3, C4, C5, M | Sub-tick wake-ups, with a per-thread budget |
| A thread that an interrupt makes ready runs at once on an idle processor, processor 0 included (DDR-1261) | gated (emulated-verified; not verified on real hardware) | `smoke-idlewake` |
| `SYS_THREAD_CREATE` and `SYS_FORK` wait, for at most 1 s, while 128 or more ended threads are not freed yet (DDR-1238). Not gated: that a `SIGKILL` ends the wait | gated (emulated-verified; not verified on real hardware) | `smoke-schedclass` C6 | A loop that starts threads cannot fill the kernel's table of large blocks |
| `SCHED_FIFO` and `SCHED_RR`, the 19-of-20-tick RT throttle, `RES_SCHED` refusals, one-level `kmutex` priority inheritance (C1.5 P3, DDR-1188 A4). Not gated: a successful `RES_SCHED` grant and its spread to threads (Amendment 4) | gated (emulated-verified; not verified on real hardware) | `smoke-schedclass` D, E, F, G, H, HA, N, P | Real-time threads ahead of the fair class, without starving it |
| `SCHED_DEADLINE`: EDF with a constant-bandwidth server, admission at 0.90 per CPU, pinned threads (C1.5 P4, DDR-1188 A5) | gated (emulated-verified; not verified on real hardware) | `smoke-schedclass` I, J, Q | Periodic work with a guaranteed budget |
| Pressure stall information `some`, per CPU and for virtio-blk reads, `SYS_PSI` (124) (C1.5 P5, DDR-1188 A6); system-wide memory, `SYS_PSI` `res` 2 (C1.5, DDR-1188 A8, #185) | gated (emulated-verified; not verified on real hardware) | `smoke-schedclass` K, K0, O; `smoke-mempressure` Y, Y0 | Tell whether a CPU, the disk or memory is the bottleneck |
| Tickless idle on the APs: an idle AP stops its tick, a sleeper on it still wakes at its deadline, and RCU treats it as quiescent; the BSP never stops (C1.5 P6, DDR-1188 A7). Not gated: the 1 s bound as a backstop and the "CPU frequency" CPUID report (Amendment 7) | gated (emulated-verified; not verified on real hardware) | `smoke-schedclass` L, L1, L2 | An idle AP takes no timer interrupts; a sleeper on it still wakes between ticks |
| Lock-order checking for kernel spinlocks: deadlock detection (DDR-1209, C1.4, #152). The shipped kernel checks nothing; the checking build is `LOCKDEP=1`. The checker freezes at about 240 s, and locks taken after that are not checked | gated in a test build (emulated-verified; not verified on real hardware) | `smoke-lockdep` LA, LB, LC, LD, LE | A lock-order inversion is reported the first time the second order runs, whether the two paths ever met or not. Two locks of one annotated class taken in opposite orders are counted as same-class nesting (D5). The first such event per class prints a `[lockdep] nest` report, and none is reported as an inversion. The gate also runs the thread probe under the checker and requires no inversion in the real kernel |
| `mprotect` cannot add write to a frame another process maps (#112, DDR-1202) | gated (emulated-verified; not verified on real hardware) | `smoke-mprotect` F, G, H | One process cannot change another's private memory, or the shared vDSO page |
| The running thread is read in one instruction, so a kernel thread that is moved to another CPU never gets another one's record (DDR-1188 A13) | gated (emulated-verified; not verified on real hardware) | `smoke-schedclass` C7 | Kernel threads can move between CPUs at any point |
| OPEN-2 double dispatch (DDR-1139) | gated (fix confirmed) | `[schedcheck]` in GLOBAL_FORBIDDEN | One thread on one CPU at a time |
| Capability IPC, ring-3 door | gated | `smoke-sendipc` | Agent-to-agent messages |
| Signals (4), SIGKILL from blocked waits and inside the thread's own handler (#249, DDR-1227) | gated | `smoke-syssignal`, `smoke-kill`, `smoke-killblock`, `smoke-sigpipe`, `smoke-sigsem` G, H | Stop a runaway process |
| POSIX signal semantics: mask, SA_SIGINFO, SIGCHLD, EINTR, SA_RESTART, syscall-exit delivery | gated (emulated-verified; not verified on real hardware) | `smoke-sigsem` | Programs can block, inspect and safely restart around signals |
| `sigprocmask`, `SA_SIGINFO`, `SIGCHLD`, `SA_RESTART` | not started | none | DDR-1090: no EINTR, no mask |
| `CLONE_VM` threads, TLS, thread groups (DDR-1181) | gated (emulated-verified; not verified on real hardware) | `smoke-thread` A, B, C, F | Several threads of one program share memory; #76 `3358b35` |
| `pthr.h`, a native pthreads subset on `psync.h` (DDR-1197) | gated (emulated-verified; not verified on real hardware) | `smoke-thread` PA, PJ, PR, PD, PG, PK, PO | Create, join, detach and reap, guard page, keys, once; freestanding programs only; #111 `2a508d5`. Not gated: a fork during create, a self-detach |
| Cross-CPU TLB coherence for threads, CPU pinning (DDR-1177, DDR-1186) | gated, QEMU only (not verified on real hardware) | `smoke-thread` P, D, E, M, G | `mprotect`/`munmap` on one CPU is seen by a thread on another; #91 `f0e1bb6` |
| User mutex, semaphore, condition variable, barrier on futex (`psync.h`, DDR-1193) | gated (emulated-verified; not verified on real hardware) | `smoke-thread` SA, SW, SB, SC, SH, SD | Threads in one program can lock, signal and meet at barriers; #101 `9306963`. SA catches a non-atomic acquire only probabilistically; no timed waits yet |
| futex: WAIT/WAKE, private and shared keys, timeout, signal wake, CLEARTID wake (DDR-1181 A1) | gated (emulated-verified; not verified on real hardware) | `smoke-thread` FA-FJ | Threads can sleep on a memory word instead of spinning; #81 `cc99745`. Limit: a default-terminate signal other than SIGKILL, with no handler, does not end a FUTEX_WAIT (DDR-1181 A1.3) |

## Syscalls, files, storage

| Feature | Status | Gate(s) | Use case |
|---|---|---|---|
| POSIX core (read/write/open/fork/exec/wait/mmap/pipe/epoll/poll/mprotect/ftruncate/rename/unlink) | gated | `smoke-sys*`, `smoke-poll`, `smoke-pipe-race`, `smoke-mprotect`, `smoke-ftruncate`, `smoke-rename*`, `smoke-execve-argv` | User programs |
| File-backed `MAP_PRIVATE` mmap | gated | `smoke-sysmmap` | Map a file read-only/private |
| io_uring (read/write, aligned ring) | partial | `smoke-sysiouring` | Batched I/O; no FSYNC/OPENAT/eventfd/chaining, index fields inert |
| FAT32 r/w | gated | `smoke-fs`, `smoke-fs-rw`, `smoke-fat32-multicluster`, `smoke-fat32` | Boot volume, user binaries. A disk that fails and a damaged volume give an error, never wrong data (DDR-1236). Long names are read and written; names beyond ASCII can be read, opened and deleted, not created (DDR-1236 section 7) |
| SFS (B+tree, dirs, unlink, GC, persistence, LZ4, journal) | gated | `smoke-sfs-*`, `smoke-fs-sfs-rw`, `smoke-mkfs-sfs`, `smoke-vfs` D5S | Native filesystem and root; a directory cannot be moved into itself (#246, DDR-1226) |
| SFS large files (past four extents) | gated | `smoke-vfs-bigwrite`, `smoke-fs-sfs-rw` | #214, DDR-1217 P1; the on-disk free tree (P2) waits for the operator |
| TRIM on SFS (`SYS_FSTRIM`, virtio-blk discard) | gated | `smoke-trim`, `smoke-fs-sfs-rw` | #238, DDR-1219 P1; gives freed space back to the disk |
| virtio-blk I/O scheduler: when a disk is full of requests, a freed slot wakes the waiting reader with the highest priority, equals in order of arrival, and one that has watched four grants before any other | gated | `smoke-blkslot` I0 to I2 | #244, DDR-1219 P2; acts only when all 8 request slots of a disk are taken, and a new request can still take the slot before the woken reader does; NVMe and AHCI have no waiting list |
| Boot leaves other people's disks alone | gated | `smoke-ownerdisk`, `smoke-dmount` | #242, DDR-1224: without the test-disk marker, disks PRADYOS did not install to are not mounted or written, and the root is a RAM disk (a launcher that passes the marker as `1` lets the boot self-tests write); #241, DDR-1223: the boot's ext4 mount and `/persist` reuse a disk's live mount (a plain `vfs_mount` still makes a new context). AHCI disks and an installed disk beside others are not gated |
| ext4 read / write (journaled) | partial | `smoke-fs-ext4` (read), `smoke-fs-ext4w` (write) | Read and write Linux disks; DDR-1218 §12.4 is open, BIGALLOC volumes stay read-only |
| virtio-blk multi-queue, MSI-X, integrity | gated | `smoke-blkmq`, `smoke-blk-integrity`, `smoke-msixap` | Disk I/O |
| virtio-blk: a timed-out request keeps its memory with the device (per-slot bounce buffers; a timed-out slot is held until its late completion) (DDR-1208) | gated (emulated-verified; not verified on real hardware) | `smoke-vblklate` Q, B | A caller may free its buffer after `-EIO`; a late completion cannot write into reused memory |
| AHCI, NVMe (poll mode) | gated | `smoke-ahci`, `smoke-nvme` | Real SATA / NVMe disks; NVMe completion IRQ deferred |
| Partitions (MBR) | gated | `smoke-part` | Installed-disk layout |

## Devices

| Feature | Status | Gate(s) | Use case |
|---|---|---|---|
| virtio-net + lwIP, TCP/UDP loopback, DHCP + DNS | gated | `smoke-net*`, `smoke-dhcpdns` | Networking |
| e1000e | gated | `smoke-e1000e` | Intel NIC |
| PS/2 keyboard + modifiers, virtio-input mouse | gated | `smoke-input`, `smoke-modkeys`, `smoke-mouse` | Keyboard and pointer |
| USB xHCI: controller, slot, address, config, continuous HID boot keyboard | gated | `smoke-xhci`, `smoke-usbkbd` | A USB keyboard types into the same rings as PS/2 (NSI 46/96). DDR-1235 P2: driven by its own interrupt (MSI-X), or by the boot CPU's clock tick when the controller has none |
| USB descriptors: one checked parser; a device that breaks a rule is refused | gated | `smoke-usbdesc` | DDR-1235 P1. Bad devices are scripted (`usb_fake.py`); no real device was tried |
| USB: up to 16 devices on the controller's own ports, set up by a kernel thread; a device that stalls, lies or stays silent stops only itself | gated | `smoke-usbdev` | DDR-1235 P2. The devices are scripted (`usb_fake.py`); no real device was tried |
| USB mouse (boot protocol): moves the same pointer as the tablet, one pixel for each count | gated | `smoke-usbmouse` | DDR-1235 P3. QEMU's mouse and scripted ones; no real device was tried. The compositor was not run with it |
| USB hubs: devices behind up to five of them; a hub that fails stops only its own tree | gated | `smoke-usbhub` | DDR-1235 P4. QEMU's full-speed hub and scripted ones. QEMU reads only the route: what the driver tells the controller about hubs and translators is checked on the build host, in `usb_hub_test.c` |
| USB sticks and disks as block devices: up to four, with their own numbers, never an install target | gated | `smoke-usbstorage` | DDR-1235 P5. QEMU's sticks at three speeds and scripted ones with faults; no real device was tried. Files on them: next row |
| Files on a USB stick: `/usb0` to `/usb3`, FAT32, read only, no programs; found through MBR, GPT or the whole disk | gated | `smoke-usbfat` | DDR-1235 P6. For sovereign programs, like `/fat`. QEMU's sticks and scripted ones; no real device was tried. No FAT16 (most sticks below 512 MB), no hot plug |
| RNG (virtio-rng) | gated | `smoke-rng` | Key material |
| ACPI poweroff / reboot | gated | `smoke-poweroff`, `smoke-reboot` | Shutdown |
| Audio (HDA) | deferred | none | — |
| IPv6, TLS, TAP | not started | none | DDR-1104 |

## Userspace

| Feature | Status | Gate(s) | Use case |
|---|---|---|---|
| musl libc programs | gated | `smoke-user`, `smoke-smpuser` | Ported C programs |
| init + service manager | gated | `smoke-init` | Start/supervise services |
| PRISM shell (pipes, redirection, quoting, erase, jobs, `wait`, `source`, `audit`) | gated | `smoke-shell` | Interactive shell |
| User-space ASLR: stack top, mmap base and `ET_DYN` image base drawn per exec (DDR-1189 A1 and A2, C1.6 P1 #154, P2 #156) | gated (emulated-verified; not verified on real hardware) | `smoke-dynlink` A, B, C2 | 16 bits for the stack top and 18 each for the mmap base and the PIE base (DDR-1189 L3), fewer than Linux. `ET_EXEC` images stay at their link addresses. The gate runs with virtio-rng; without a hardware source the TSC path runs, which is weak and not called secure |
| FPU, SSE and AVX state per thread, on every processor, defined at program start, `fork`, thread creation and `execve`, and kept over a signal handler (DDR-872, DDR-1250) | gated (emulated-verified; not verified on real hardware) | `smoke-fpu-state` F1 to F6, `smoke-fpu` | With `XSAVE` on four processors and without on one. AVX-512 is not gated |
| Virtual machines with AMD-V (`SYS_VM`, DDR-1249 P1, C5.2): nested page tables of its own, no device, no host MSR, no I/O port; the memory counts for the owner | gated (emulated-verified; not verified on real hardware) | `smoke-guest` V1 to V12 | QEMU 8.2.2 lets a guest without paging reach the host's memory, so on a machine that does this such guests are refused, and the start in real mode is not gated. Guests on two processors truly at once are not gated. No Intel VT-x |

| `VMM.ELF`: runs a guest with a serial port, a timer and an exit port; saves it to a file and goes on after a reboot (DDR-1249 P2, C5.2) | gated (emulated-verified; not verified on real hardware) | `smoke-vmm` W1 to W7 | A file that is damaged, cut short, out of order or from a processor with more features is refused. On FAT a crash during the last step can leave only the complete `.TMP` file |
| Static PIE: `ET_DYN` without `PT_INTERP`, `R_X86_64_RELATIVE` applied by the loader after a writable-target check, `AT_PHDR`/`AT_ENTRY` for `ET_DYN` (DDR-1189 A2, C1.6 P2, #156) | gated (emulated-verified; not verified on real hardware) | `smoke-dynlink` C1–C5 | `PT_GNU_RELRO` is not enforced; a musl `rcrt1` static PIE is untested; the entry check, the shared-page rule and the other P2-2 refusals are not gated |
| Kernel half of dynamic linking: `PT_INTERP` loaded by the kernel (`AT_BASE`, no kernel relocation), L1 W^X across time in `mmap`/`mprotect`, `MAP_FIXED` over the caller's own private areas (DDR-1189 A3, C1.6 P3a, #158); the write history per page (`PTE_SW_EVERW`) and `x_ok` from a whole-area replacement (DDR-1189 A4, #162) | gated (emulated-verified; not verified on real hardware) | `smoke-dynlink` F0–F6, M0–M7, D0a–D0c, D0r, F7, F8a–F8c, M8, M8p, M8r, M8w, M8n | Only a freestanding test interpreter (`/LIB/LDTEST.SO`) is exercised; musl `ld.so` is P3b. `x_ok` stays per area: a partial read-only replacement does not set it. An interpreter path that is relative or unterminated, a non-`ET_DYN` interpreter, a second `PT_INTERP` and an `ET_EXEC` with `PT_INTERP` ending above `USER_PIE_TOP` (an `ET_EXEC` without one may end at `USER_IMAGE_TOP`) are refused but not gated |
| Shared libraries: musl's own `ld.so`/`libc.so` loads a dynamically linked program and its `DT_NEEDED` libraries; a `DT_TEXTREL` library is refused (DDR-1189 A5, C1.6 P3b, #166) | gated (emulated-verified; not verified on real hardware) | `smoke-dynlink` arms D, E, G, F9 | [45450942178](https://github.com/prady4the4bady/Prady4OS/actions/runs/45450942178) |
| Shared text pages: one kernel cache of immutable frames per file, shared by the interpreter mapping, `mmap` and `MAP_FIXED` replacement under the A3 `x_ok` condition (DDR-1189 A6 and A6.8, C1.6 P4, #216) | gated (emulated-verified; not verified on real hardware) | `smoke-dynlink` arms H1–H5 | [50446382843](https://github.com/prady4the4bady/Prady4OS/actions/runs/50446382843) |

## Desktop (compositor)

| Feature | Status | Gate(s) | Use case |
|---|---|---|---|
| Framebuffer compositor, surfaces, focus, z-order | gated | `smoke-compositor`, `smoke-surface`, `smoke-focus`, `smoke-wmorder` | Windows |
| Close / maximize / minimize / per-window restore | gated | `smoke-wmclose`, `smoke-wmmax`, `smoke-wmmin`, `smoke-perrestore`, `smoke-surfclose` | Window management |
| Resize from any edge, drag | gated | `smoke-resizeall`, `smoke-drag` | Window management |
| Sovereign / Manual mode toggle (Super+M, kernel mode) | gated | `smoke-mode`, `smoke-superkey` | Switch who drives the machine ; maximized windows are fitted to the new mode |
| Four ambiances + Regalia/Consort palettes | gated | `smoke-ambiance` | Visual theme |
| Horizon bands, moving DAY mesh | gated | `smoke-horizon` (Z1 to Z5) | DDR-1251 P3 |
| Alt+Tab, Ctrl+Alt+T terminal window | gated | `smoke-alttab`, `smoke-ctrlaltt` | Switching, terminal |
| Agents are never root: no keyboard, screen, logs or other windows without a capability | gated | `smoke-agent-root` | DDR-1254 P1 |
| An agent types approved text into the focused window | gated (locally; not yet in CI) | `smoke-agent-type` | DDR-1254 P3 |
| An agent with `shell=yes` gets a shell in a sandbox; no other way for an agent to start a program | gated (locally; not yet in CI) | `smoke-agent-shell` | DDR-1254 P4 |
| An agent with `tune=yes` proposes a time slice, write-back age or reclaim mark; fixed bounds, a human approves | gated (locally; not yet in CI) | `smoke-agent-tune` | DDR-1254 P5 |
| An agent, its children and the agents it starts share one account (calls, time, bytes, memory, 16 processes), end together, and can signal only each other (DDR-1258 P1) | gated (locally; not yet in CI) | `smoke-agent-family` | DDR-1258 P1 |
| An agent changes, replaces and removes only files that agents made (DDR-1258 P2) | gated (locally; not yet in CI) | `smoke-agent-files` | DDR-1258 P2 |
| Domain agents ask a model, refuse answers that do not fit, and pass a note on to the next agent of their kind, also after a restart | gated (locally; not yet in CI; the model is a script) | `smoke-agent-lineage`, `smoke-agentmem` | DDR-1256 P1 |
| An inventor agent predicts what a small program gives, the kernel runs it, and only a true prediction becomes a claim (F#69) | gated (locally; not yet in CI; the model is a script) | `smoke-agent-invent` | DDR-1256 P2 |
| A claim is run again and judged by another model, and kept as a fact only after a human's yes (F#72) | gated (locally; not yet in CI; the models are a script) | `smoke-agent-verify` | DDR-1256 P3 |
| A contest looks for the cheapest program for a number: the kernel gives the costs, copies are thrown out, a human approves each generation (F#70) | gated (locally; not yet in CI; the model is a script) | `smoke-agent-contest` | DDR-1256 P4 |
| An agent that failed gets a better goal from another model; a human approves the trial; it is kept only if it works (F#67) | gated (locally; not yet in CI; the models are a script) | `smoke-agent-heal` | DDR-1256 P5 |
| An agent sums up what the system does and proposes work for an idle slot; a human decides; without a change no model is asked (F#71) | gated (locally; not yet in CI; the model is a script) | `smoke-agent-world` | DDR-1256 P6 |
| An agent turns a request into a design record, a C stub and a gate script, kept as text after one approval of exactly these bytes (F#66) | gated (locally; not yet in CI; the model is a script) | `smoke-agent-design` | DDR-1256 P7 |
| A window takes wishes in plain words; a model picks from a fixed list, the daemon asks before it does anything (F#73) | gated (locally; not yet in CI; the model is a script) | `smoke-agent-control` | DDR-1256 P8 |
| An agent with `ui=read` lists the open windows (no pixels) | gated | `smoke-agent-ui` | DDR-1254 P2 |
| Live agent panel (4 pips, graphs of processor, memory, actions) | gated | `smoke-agentpanel` (G1 to G8), `smoke-agentmetrics` | DDR-1251 P1; memory is only what an agent maps itself |
| Taskbar with the open windows, tiles grow under the pointer | gated | `smoke-taskbar` (T1 to T7) | DDR-1251 P2 |

## AETHER agent layer (kernel)

| Feature | Status | Gate(s) | Use case |
|---|---|---|---|
| Action queue, policy, DAG, forced-pending types | gated | `smoke-aether-queue`, `smoke-queue-race`, `smoke-actiondag`, `smoke-actiondel` | Agent proposes, operator approves |
| All 8 Section 3C action types end to end | gated | `smoke-action*`, `smoke-coderewrite`, `smoke-runexp`, `smoke-sendipc` | Agent actions with audit |
| Agent executes its approved write (reads it back) | gated | `smoke-aether` | Agent does the work it was approved for |
| Audit chain, tamper detection, cursor drain | gated | `smoke-auditchain`, `smoke-auditchain-tamper`, `smoke-shell` (audit) | Tamper-evident record |
| Signed audit head (ML-DSA-44, per-install key) | gated | `smoke-ledger`, `smoke-install` | Off-box verification |
| Durable on-disk audit log | not started | none | DDR-1221 on branch `c23-auditlog-p1`, not merged |
| Signed goals (AGS, Ed25519) | gated | `smoke-ags` | Goal integrity |
| Capabilities incl. CAP_OCR/SCENE/NET_BROWSE at submission | gated | `smoke-domcap`, `smoke-invariants` | Least privilege |
| Egress allowlist, privacy mode (connect + I/O), egress audit | gated | `smoke-netallow`, `smoke-capnet`, `smoke-privacy-netfilter`, `smoke-egress-audit`, `smoke-sovereign-egress` | Agents reach only approved hosts |
| Kill switch (SYS_KILL_AGENT, SIGKILL from blocked waits) | gated | `smoke-kill`, `smoke-killblock` | Stop a runaway agent |
| Per-agent rate limit (60 syscalls/100 ticks) | gated (as a side arm) | `smoke-aether-sec` | Cheap budget |
| Per-task budgets (time/token/byte) | gated (time, bytes, actions; tokens are not kernel-observable and are not claimed) — DDR-1170 | `smoke-taskbudget` | Block 3 |
| UI-state reading for agents | not started | none | Block 3 |
| Input injection by agents | not started | none | Block 3 |
| Sandboxed shell / browser for agents | not started | none | Block 3; browser is cloud-bridge adjacent |
| Rollback on rejection | gated (filesystem creates only; network/IPC not undone) | smoke-rollback | DDR-1171 |
| Adversarial gates (prompt injection, self-approval, budget, egress) | partial | `smoke-invariants` (S1,S2,S4,S5,S6,S8), egress gates | Self-approval refused by construction (`aether_decide` is operator-only); prompt-injection and budget-overrun gates not built |
| Local inference (Ollama on host via 10.0.2.2) | ungated in CI | `smoke-agent-live` (excluded: needs a live host) | Agents call a local model; CI runs test mode |
| Cloud inference | not built; waits for TLS and a key for the service (8077807294) | none | DDR-1257 section 2; privacy mode, allowlist, firewall and audit hold for it without new code |
| Quantum circuits: an interface and a simulator for up to 16 qubits; no quantum processor, no speedup (K4) | gated (locally; not yet in CI) | `smoke-qsim` | DDR-1257 P1 |
| An agent finds a skill on a server in the local network, tries it in the sandbox and keeps it only after a human's yes (F#74) | gated (locally; not yet in CI; model and server are scripts; GitHub needs TLS and is not reached) | `smoke-agent-skill` | DDR-1256 P9 |

## Host-side tooling (not part of the OS image)

| Feature | Status | Gate | Use case |
|---|---|---|---|
| `aether/` Python host layer (build provenance, audit JSONL, invariants) | tested | `pytest aether/tests` in CI | Dev-machine tooling. It is **not** a duplicate of `kernel/aether/`; see DDR-1166 §2 |
| Code graph MCP | tested | CI selftest | Navigation |
| Scan for secrets and key files; list of borrowed parts with their published holes (`docs/COMPONENTS.md`) | built; gate not yet run in CI | `smoke-supply`, and a check before each commit (DDR-1274) | No token or key in the tree, and no borrowed part that nobody wrote down. Holes are looked up by hand, not by the gate |
| Start numbers of TCP, source ports and name questions that an outsider cannot work out | built; gate not yet run in CI | `smoke-net-random` (DDR-1275) | Needs a random device, RDSEED or RDRAND to be strong; without one the kernel prints `aslr: weak entropy` |
| At most ten ICMP error answers in a second | built; gate not yet run in CI | `smoke-net-fuzz` L5 to L7 (DDR-1276) | Answers to a ping are not counted; SYN cookies (ADR-025 D6 item 5) are not built |
| VirtualBox runner | ungated | `tools/vbox_runner/run_vbox.sh` (exit 77 = skipped) | Manual hardware-like check |

## Deferred (operator list; do not pull forward)

Apple Silicon (not supported; what is missing: DDR-1260 section 9), Rust rewrites, cloud
bridge activation, CMake/Makefile hybrid, SFS on-disk free tree, NVMe completion
IRQ. (KASLR left this list when the operator put it in scope as C1.7; it is gated
since #170, DDR-1179.)
