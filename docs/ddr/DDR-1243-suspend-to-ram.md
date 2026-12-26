# DDR-1243: suspend to RAM and power information

**Status:** design. **Checklist:** C4.5, "power management, suspend, battery".
**Builds on:** DDR-746 (power off), DDR-892 (S3 found, entry refused).
QEMU (TCG) only, not verified on real hardware.

## 1. What is there

The kernel finds `\_S3_` in the DSDT and refuses to sleep, because there is no
way back: after S3 the firmware jumps to a real-mode address, and every CPU
register, interrupt controller and device has lost its state. Memory is kept.
`arch/x86_64/ap_boot.asm` already takes a CPU from real mode to the kernel's
page tables. The battery has no design at all (section 7).

## 2. Parts

| Part | Content |
|---|---|
| P1 | CPUs, clocks, interrupt controllers, PCI, keyboard, serial line, virtio disk, network, display, pointer and random source; `SYS_POWER`; gate `smoke-suspend` |
| P2 | NVMe, xHCI and USB devices, HD Audio, AHCI, e1000e |
| Battery | its own DDR: it needs an interpreter for the firmware's AML |

A machine with a driver that cannot start again does not sleep: `-ENODEV`, and
`SYS_POWER` names the driver. So P1 alone never loses a device.

## 3. Going to sleep

`power_sleep(seconds)`, in the thread that asks:

1. One sleep at a time (`-EBUSY`). Everything is written to the disks first
   (`vfs_sync_all`): a flat battery must not cost data.
2. The thread moves to the boot CPU, where the firmware will continue.
3. **Hold.** `g_sched_only` names the thread. From then on each CPU picks only
   its idle thread, and the boot CPU only this one. Interrupts stay on. No
   thread is in the middle of a driver's locked section, because those run with
   interrupts off. Wait until every other CPU runs its idle thread.
4. **Drain.** Every driver says whether its device still owns memory. Wait for
   at most 5 s. A thread that waits for a finished request stays as it is; it
   continues after the wake.
5. If 3 or 4 does not finish: let everything run, wait 100 ms, try again, three
   times in all; then `-EBUSY`.
6. Interrupts off. Each other CPU gets a job that saves its registers and stops.
7. Each driver stops its device (a reset), so that nothing writes to memory
   while the firmware runs. The kernel saves the PCI configuration, the PIC
   masks, the I/O APIC table and the keyboard controller's mode.
8. The boot CPU saves its registers, puts the trampoline at 0x8000 and its
   address into the FACS, sets the alarm of the clock chip, clears old wake
   events, writes back its caches and sets `SLP_EN`.

A machine that does not go down (a wake event was there already) continues at
the same place as one that woke up. The devices were reset either way.

## 4. Waking up

1. The trampoline enters long mode on a separate stack. The saved GDT, IDT, task
   register, control registers and MSRs come back (EFER, STAR, LSTAR, SFMASK,
   FS, GS and kernel GS base, PAT, SPEC_CTRL where there is one, the machine
   check banks), then the saved stack.
2. PCI configuration first (the firmware restores only the ECAM window), then
   PIC, PIT, I/O APIC, local APIC and its timer, serial line, keyboard.
3. **The clock.** The TSC may have started again at 0, or may have gone on. The
   monotonic clock continues at the value it had before the sleep; the real-time
   clock moves by what the clock chip says. A thread's running slice starts
   anew, or it would be charged for the sleep. One-shot timers are set again.
4. Interrupts on. The other CPUs are started one after the other and return
   from their job.
5. Each driver starts its device with the memory it has: rings emptied, receive
   buffers handed over again, interrupt vectors set. The display makes its host
   resources again and sends the whole picture without waiting for a program.
6. The hold ends.

## 5. `SYS_POWER` (159)

| op | meaning |
|---|---|
| 0 | `struct power_info`: can it sleep, which driver prevents it, how often it slept, how long the last time, what woke it (alarm, power button, other) |
| 1 | sleep; argument: seconds until the alarm, 0 to 86,399, 0 = no alarm |

Op 1 is for sovereign programs only, like `SYS_POWEROFF`; others get `-EPERM`.
The desktop sleeps on the key `z` (next to `p` and `b`). The time is not
counted by `CLOCK_MONOTONIC`, as on other systems.

## 6. Gate `smoke-suspend`

Four CPUs, virtio disk, network, display and tablet. The checker listens to
QEMU's `SUSPEND` and `WAKEUP` events: without them a "sleep" is not one.

| Arm | Checks |
|---|---|
| S1 | sleeps of 3 s: QEMU saw it, r=0, woken by the alarm; the monotonic clock did not count them, the real-time clock did (2 to 6 s) |
| S2 | the caller's registers, SSE registers and thread pointer are unchanged |
| S3 | a file written before is there; one written after is there and `fsync` returns 0 |
| S4 | four threads, one on each CPU, count on after the wake |
| S5 | a thread that sleeps 500 ms across the suspend wakes on time (measured on the monotonic clock); a sleep of 50 ms after the wake is one |
| S6 | a UDP echo over the network answers after the wake |
| S7 | the picture is the same before and after, pixel for pixel, with no program drawing |
| S8 | the pointer moves and a key arrives (as the right letter) after the wake |
| S9 | ten sleeps in a row while four threads read and write files: every byte right, no error |
| S10 | not sovereign: `-EPERM`; 86,400 s and an unknown op: `-EINVAL` |
| S11 | no alarm: QEMU's wake request wakes it, reported as "other" |
| S12 | with an NVMe disk attached: `-ENODEV`, named, and the system goes on (until P2) |

## 7. Mutants

| Mutant | Change | Red |
|---|---|---|
| PW1 | the monotonic clock is not continued | S1 |
| PW2 | the real-time clock is not moved | S1 |
| PW3 | FS base not restored | S2 |
| PW4 | SSE registers not restored | S2 |
| PW5 | the other CPUs are not started again | S4 |
| PW6 | one-shot timers are not set again | S5 |
| PW7 | the network's receive buffers are not handed over again | S6 |
| PW8 | the display does not send the picture | S7 |
| PW9 | the keyboard controller's mode is not restored | S8 |
| PW10 | step 4 (drain) does not wait for the disk | S9 |
| PW11 | no check of the caller | S10 |
| PW12 | a driver that cannot start again does not prevent the sleep | S12 |

## 8. Limits

- Not verified on real hardware. There, the chipset's own set-up through
  `\_PTS` and `\_WAK` is missing, which needs the AML interpreter of the
  battery's DDR. The kernel says so when the firmware has these methods.
- Memory keys and the vault's state stay in memory while the machine sleeps.
- UEFI firmware: the same path, not in the gate.
- No sleep by itself after a time without input: a program's decision, later.
- Not gated: a machine that does not go down, one-CPU machines without an APIC.
