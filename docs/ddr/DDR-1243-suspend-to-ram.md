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
| P2 | NVMe, AHCI, HD Audio, e1000e (section 9) |
| P3 | xHCI and USB devices |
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
2. The chipset first, through the old ports 0xCF8 and 0xCFC (section 4.1), then
   PCI configuration, PIC, PIT, I/O APIC, local APIC and its timer, serial line,
   keyboard.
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

### 4.1 What the firmware does not do

Measured with SeaBIOS as shipped with QEMU 8.2.2: after a wake it gives the CPU
back at once. The window for PCI configuration (ECAM) is off, so every read
gives 0 and no device starts. The ports of ACPI (PMBASE) are gone as well: they
read as all ones, so a second "sleep" would return at once, and the wake reason
could not be read. The kernel therefore saves and restores, for the Q35 chipset:

| Device | Registers |
|---|---|
| host bridge (0:0.0, 8086:29C0) | 0x60, 0x64: ECAM; the half with the switch last |
| ICH9 (0:31.0, 8086:2918) | 0x40 PMBASE, 0x44 ACPI_CNTL, 0x60 and 0x68 interrupt lines, 0xF0 RCBA |

Another chipset is left alone. If configuration space does not answer after the
wake, the kernel says so and `SYS_POWER` returns `-EIO`. If the port for the
sleep reads all ones, the machine is reported as not able to sleep.

`acpi.c` read the second control port (PM1b_CNT) from offset 66 of the FADT,
which is the middle of PM1a_CNT; it is 68. QEMU has no second port.

### 4.2 Where the firmware starts the other CPUs

SeaBIOS starts all other CPUs at 0x10000, at boot and again on every wake. It puts
a far jump there and then the eight bytes that were there before. Its code waits in
between until a counter has the number of CPUs. On a wake that does not hold: CPUs
arrive after the old bytes are back, and run them. (Why is not measured. The counter
is in the area that the firmware makes read-only after the boot, so it may still have
the boot's number.)

Measured with QEMU's execution log: after one wake CPU 2 ran the jump, CPUs 1 and 3
ran what the boot loader had left there. That is the last 32 KiB that it read of the
kernel, since 0x10000 is its buffer. Zeros did no harm, and the end of the area read
is zeros while the kernel is smaller than 57 chunks. With remains of an older and
larger kernel in the image file the machine reset itself, hung, or a CPU did not
start again. The first mutants showed that, whatever they changed.

So the kernel writes `cli; 1: hlt; jmp 1b` to 0x10000 before it sleeps. A late CPU
stops there, and the kernel's own start of that CPU begins with an INIT, which ends
the halt. The page belongs to nobody: memory below 1 MiB is not given out.

Another firmware may use another place. That cannot be known in advance.

### 4.3 A start signal that is lost (added 2027-01-02)

Found when the test ran with 2 GiB of memory on a busy host: after the ninth sleep the
kernel said `a CPU did not start again`. The memory had nothing to do with it. The
registers of the three other CPUs said that they stood halted on the page of section 4.2.

On a wake SeaBIOS sends its own INIT and STARTUP to all CPUs and does not wait for
them. When a CPU's turn on the host comes late, the kernel's INIT arrives before the CPU
took the firmware's STARTUP. QEMU keeps a STARTUP across an INIT (`do_cpu_init`). So
the CPU takes the INIT, then the old STARTUP, and halts at 0x10000. The kernel's two
STARTUPs find a CPU that does not wait for one, and are ignored (`apic_sipi`). Shown by
keeping the CPUs' threads off the host's processors for 100 ms after each wake: the
fifth wake failed that way.

So the kernel does not trust one signal:

1. INIT, 20 ms, then the mark `g_came` is 0, then STARTUP.
2. The CPU that starts turns the mark from 0 to 1 and goes on. If it cannot, it halts.
3. No 1 within 200 ms: the kernel turns the mark from 0 to 2. If it cannot, the CPU
   has just come. Otherwise it begins again with the INIT, up to 50 times.

The mark is what makes another INIT safe: it never hits a CPU that already runs the
kernel, and a CPU that was only slow does not come twice. A CPU that took the mark has
10 s instead of one to be back.

At a start of the machine SeaBIOS waits for the CPUs, so there the signal stays single.

### 4.4 The wake address with more than 1 GiB of memory (added 2027-01-02)

The kernel writes its wake address into a table of the firmware, the FACS. Firmware puts
it at the top of the memory, and the kernel maps only the first 1 GiB at its physical
address. This section's first version refused a FACS above that, so a machine with more
memory said `no suspend: firmware`.

DDR-1278 maps the firmware's other tables, for reading only. The FACS gets a place of its
own in the address space, one page that may be written and not executed. Nothing else is
mapped there.

`smoke-highmem` (2048 and 6144 MB) also wants `[acpi] S3 ready: FACS and PM1 events found`.
The first boot of `smoke-suspend`, with its twelve sleeps, has 2048 MB. The boots of the
later parts (sections 9 and 10) keep 128 MB, so both places stay tested.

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
| S6 | a TCP connection opened before the sleep still carries data after it |
| S7 | the picture is the same before and after, pixel for pixel, with no program drawing |
| S8 | the pointer moves and a key arrives (as the right letter) after the wake |
| S9 | ten sleeps in a row while four threads read and write files: every byte right, no error; the kernel counts as many sleeps as QEMU |
| S10 | not sovereign: `-EPERM`; 86,400 s and an unknown op: `-EINVAL` |
| S11 | no alarm: QEMU's wake request wakes it, reported as "power button": QEMU sets that bit |
| S13 | before the first sleep the kernel puts code at 0x10000 that counts and halts; after the last one the checker reads the count from outside: 0 |
| S14 | at the sixth sleep the kernel itself sends each CPU the firmware's STARTUP between its INIT and its own, and waits until the CPU has halted there: all three come, each at the second try at the earliest |
| S12 | with an NVMe disk attached: `-ENODEV`, named, and the system goes on (until P2) |

## 7. Mutants

| Mutant | Change | Red |
|---|---|---|
| PW1 | the monotonic clock is not continued | S1 |
| PW2 | the real-time clock is not moved | S1 |
| PW3 | LSTAR not restored | S1: no system call works any more, so no line after the wake |
| PW4 | SSE registers not restored | S2 |
| PW5 | the other CPUs are not started again | S1 (`r=-5`), S4 |
| PW6 | the timer of the local APIC is not started again | S5 |
| PW7 | the network's receive buffers are not handed over again | S6 |
| PW8 | the display does not send the picture | S7 |
| PW9 | the keyboard controller's mode is not restored | S8 |
| PW10 | step 4 (drain) does not wait for the disk | S9 |
| PW11 | no check of the caller | S10 |
| PW12 | a driver that cannot start again does not prevent the sleep | S12 |
| PW13 | the ICH9's registers are not restored | S9 (count), S11 |
| PW14 | nothing is written to 0x10000 | S13 (count; 7 in 12 sleeps when seen) |
| PW15 | one try only | S14 (no line), S9 |
| PW16 | a FACS above 1 GiB is refused, as before | `smoke-highmem` (no `S3 ready`) |
| PW17 | the FACS is mapped for reading only | `smoke-suspend`, first boot: page fault at the first sleep |

S13 first filled the area with 0xFF, an invalid instruction. PW14 passed that: the
firmware's handler for it returns to the same place, for ever, and the kernel's INIT
ends it.

PW3 was "FS base not restored" at first. That is no defect that a program can see:
the scheduler loads the FS base whenever it switches to a user thread, and the
caller waits, and so is switched to, before it returns.

## 8. Limits

- Only the Q35 chipset's registers are restored (section 4.1). On other hardware
  the firmware must do it, as ACPI asks.
- The lease of the network address does not run while the machine sleeps.
- Not verified on real hardware. There, the chipset's own set-up through
  `\_PTS` and `\_WAK` is missing, which needs the AML interpreter of the
  battery's DDR. The kernel says so when the firmware has these methods.
- Memory keys and the vault's state stay in memory while the machine sleeps.
- UEFI firmware: the same path, not in the gate.
- No sleep by itself after a time without input: a program's decision, later.
- Not gated: that a CPU which comes after the mark was taken back stops (section 4.3).
- Not gated: a machine that does not go down, one-CPU machines without an APIC.

## 9. P2: disks, sound, the Intel network card

### 9.1 What each driver does

| Driver | Idle when | Stop | Start |
|---|---|---|---|
| `nvme` | no command is with the disk, except those given up as late | shutdown notification (at most 1 s): the disk writes its cache; controller off | queues emptied, controller on, I/O queues made again, MSI-X entry set; late slots are free again |
| `ahci` | no command runs | `FLUSH CACHE EXT` and `STANDBY IMMEDIATE`, then each port's engine off | AHCI mode on, a link reset where the disk does not show up, command list and FIS address, engine on |
| `hda` | the mixer has played everything that programs wrote | stream and codec rings off, controller in reset | controller, rings, stream and the same codec set up again |
| `e1000e` | every frame has been sent | receiver and transmitter off | rings emptied and set again, link up |

While the machine is held, programs write no new sound, so the mixer runs dry
after at most its buffer. Nothing that was written is lost; there is a gap.

### 9.2 AHCI had no lock

`issue()` builds each command in the port's slot 0. Two threads on two CPUs could
build there at the same time: one of them would read or write what the other
asked for. Found by reading, for "no command runs" has no meaning without a
lock. Now a lock with interrupts off covers a command, as long as the driver polls.

### 9.3 Gate

`smoke-suspend` gets two more boots. Its last boot, where a driver prevents the
sleep, now has a USB controller instead of the NVMe disk.

Boot with an NVMe disk, a SATA disk and an e1000e (`QEMU_PROBES=susdisk`, a kernel
thread): two threads for each disk write, read back and compare, each in its own
place, during five sleeps.

| Arm | Checks |
|---|---|
| D1 | NVMe: every read right, no error; after the last wake each request ends by interrupt |
| D2 | SATA: the same, without interrupts |
| D3 | e1000e: an ARP request is answered after each wake |

Boot with a sound card (`QEMU_PROBES=suspend`): one program plays 2 s of a known
pattern, another sends the machine to sleep in the middle of it.

| Arm | Checks |
|---|---|
| D4 | the player's calls return 0, the sleep happened while it played |
| D5 | the WAV file has every frame once, in order (`tools/ci/wavcheck.py`; silence is left out, as before) |

### 9.4 Mutants

| Mutant | Change | Red |
|---|---|---|
| PD1 | NVMe's I/O queues are not made again | D1 |
| PD2 | NVMe's MSI-X entry is not set again | D1 (`hand`) |
| PD3 | NVMe says "idle" while commands run | D1 |
| PD4 | the SATA port's addresses are not set again | D2 |
| PD5 | AHCI without its lock | D2 (`bad`) |
| PD6 | e1000e's rings are not set again | D3 |
| PD7 | the mixer is not asked whether it is done | D5 |
| PD8 | the codec is not set up again | D5 |

### 9.5 Limits

- The write-out of the disks' own caches is not gated: QEMU keeps no cache that a
  sleep would lose.
- A program that plays all the time delays the sleep by the length of its buffer.

## 10. P3: USB

### 10.1 What happens

- **Idle:** the scan at boot is over, the thread `usb` waits for work, no command is
  in flight, and every step that a disk's reader started has its answer. If `usb` has
  work, waiting does not help: it is one of the threads that stand still. A driver then
  says so (-1), the others go on for a moment, and the sleep is tried again, for at most
  five seconds in all.
- **Stop:** the controller is halted. Keys and buttons that are held are released, since
  nobody can say later whether they still are.
- **Start:** the controller is reset and set up as at boot, in the same memory. Then every
  device that is known is set up again in its old entry, those nearest to a root port
  first: port reset, a new slot, address, descriptors, endpoints, boot protocol. The
  thread that asked for the sleep does this, because `usb` is held; the answers wake
  that one until it is done.

The controller's own "save state" is not used: QEMU does not have it.

### 10.2 The same device?

Someone can pull a stick out while the machine sleeps and put another one in. Writing
the old one's blocks to it would destroy its files. So each device keeps a checksum of
its device and configuration descriptors, and a disk also of its serial number. When
the checksum differs, or the device does not answer, it is lost, as if it had been
pulled out while the machine ran: its disk answers `-EIO` for ever, and what is behind a
lost hub is lost too. The thread that was reading a lost disk gives it up, not the wake:
that thread may stand still in the middle of a transfer. For the same reason the answers
that are compared go to a page of their own, not to the device's.

A disk that says "medium may have changed" (28h) after the wake is dropped by the rule
that exists (DDR-1235 S11). A stick whose port lost its power in the sleep may say
that; QEMU's never do, so on a real machine sticks may have to be plugged in again. Two sticks of one model without serial numbers cannot be
told apart; that is a limit.

### 10.3 A command that was cut

A reader's thread is held between two steps of a command. After the wake the disk does
not know the first step any more and answers the second with a stall. The reader then
resets the disk and sends the command again (DDR-1235 S10); its data still lies in
memory. Nothing new is needed.

### 10.4 Gate

`smoke-suspend`, one more boot: two sticks, and a keyboard and a mouse behind a hub.
Probe `sususb` (a kernel thread) for the sticks, then `user/suspendtest.c`.

| Arm | Checks |
|---|---|
| U1 | two threads for each stick write, read back and compare during five sleeps: no error, nothing wrong |
| U2 | a stick is exchanged for another of the same model and size in the next sleep: reads and writes give `-EIO`, the new stick's image is unchanged, the other stick still works |
| U3 | a key that is held when the last sleep begins is let go |
| U4 | after the wake a key arrives, over USB |
| U5 | after the wake the mouse moves the pointer |

Of the drivers, only the firmware's framebuffer still prevents the sleep. The kernel says
at boot whether it can sleep (`[power] suspend possible`, or `[power] no suspend:` and
the reason), and `smoke-gop` checks that its boot says `gop` (arm P). S12 now uses a
firmware without S3 (QEMU's `disable_s3`): `-ENODEV`, reason "firmware".

### 10.5 Mutants

| Mutant | Change | Red |
|---|---|---|
| PU1 | devices are not set up again | U1 |
| PU2 | the checksum is not compared | U2 |
| PU3 | held keys are not released | U3 |
| PU4 | the report endpoints' rings are not started afresh | U4 |
| PU5 | the answers wake `usb` instead of the caller | U1 |
| PU6 | the controller's MSI-X entry is not set again | U1 |
| PU7 | the serial number is not in the checksum | U2 |
| PU8 | the firmware's framebuffer does not prevent the sleep | arm P of `smoke-gop` |

### 10.6 Not gated

- Power for a hub's ports: QEMU's hub always has it.
- "Idle" with a step in flight: a lost step is repeated after ten seconds (10.3), so
  the data is right either way.

