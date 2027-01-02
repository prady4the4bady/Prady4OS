# DDR-1281: picture, mouse and network on a plain PC

Status: design, 2027-01-02. For C10.1 (v1 ISO). Emulators only, not verified on real hardware.

## 1. What was found

With DDR-1280 the ISO installs on a machine shaped like VirtualBox's default one and starts from its disk. A person in
front of that machine still cannot use it:

| What the machine has | What PRADYOS does with it |
|---|---|
| a VGA card, started with the old BIOS | the loader's last line stays on the screen; `[fb] gop none`, no desktop. Only the serial line shows PRISM |
| a PS/2 mouse (VirtualBox's default pointing device) | nothing: only virtio and USB mice have a driver |
| an Intel 82540EM network card (VirtualBox's default) | nothing. The driver for its relative 82574L runs a self-test and is not connected to the network stack |

QEMU's machine `pc` has the same chipset, keyboard controller and network card (`-device e1000`), and a VGA card with the
same mode registers, so each part can be gated without VirtualBox.

Three parts, each a PR of its own: **P1** picture, **P2** mouse, **P3** network. None changes a boot loader, KASLR, or what a
program may do.

## 2. P1: a picture without UEFI

**2.1 The card.** Emulated VGA cards have mode registers behind two ports: index `0x1CE`, value `0x1CF` (16 bits each).
Bochs had them first; QEMU and VirtualBox kept them. The kernel uses them on three cards:

| PCI id | Card | Picture memory |
|---|---|---|
| 1234:1111 | QEMU's standard VGA, Bochs | BAR0 |
| 80EE:BEEF | VirtualBox, `VBoxVGA` and `VBoxSVGA` | BAR0 |
| 15AD:0405 | VMware SVGA II; VirtualBox's `VMSVGA` | BAR1 |

Other cards are left alone: writing to these ports on an unknown machine is a guess.

**2.2 When.** In `display_init`, after every other choice: no virtio GPU, and the loader handed over no picture memory. A
machine with UEFI keeps what it has today. `[fb] gop none` is printed as before.

**2.3 The mode.** 1280x800 with 32 bits, as UEFI sets it in the gates; if the card refuses, 1024x768, then 800x600. Order: switch the
mode off, width, height, bits, offsets 0, line length, then on with the linear picture memory. A card with too little
memory refuses without a word (VirtualBox) or changes the numbers (QEMU). So every register is read back, and only if all
have the wanted value is there a display. Otherwise the mode is switched off again.

**2.4 The address** comes from the BAR: a memory BAR, not 0; the upper half of a 64-bit BAR counts. Memory decoding is
switched on. From here on the path is the one of DDR-1142: the same record, the same mapping, the same system calls.
Its line: `[fb] vga 1280x800 stride=1280 fmt=1 base=<address> used=1`, or `[fb] vga refused`.

**2.5 Sleep (DDR-1243).** The UEFI picture forbids sleep, because nothing can set it up again. This one can: the driver has
`start`, which sets the same mode, without clearing the picture memory.

**2.6 The gates.** Most gates boot with the BIOS and QEMU's default machine, which has this card. They would all get a
desktop that draws without pause, and most of them measure or wait. So with the test harness's mark (`testdisks`, DDR-1224)
the card is left in text mode, unless the probe `vga` is named. The ISO, installed systems and gates without the mark
use the card. This is a difference between tests and product; section 2.8 says what covers it.

**2.7 What is lost:** the text screen. After the loader the kernel writes two lines there, and the desktop replaces them.
A kernel panic is visible on the serial line only, as with UEFI today.

**2.8 Gate `smoke-vga`** (`tools/ci/vga_gate.sh`), BIOS, no virtio GPU, pictures taken by QEMU from what the card shows:

| Arm | Boot | Wants |
|---|---|---|
| V1 | `pc`, probe `vga` | the line of 2.4 with the address QEMU reports for the card |
| V2 | the same | four colours in the four quarters, at the exact size: address, line length, mode |
| V3 | the same | the desktop has painted over all four |
| V4 | the same, after a sleep | the desktop is still there, at the same size |
| V5 | `pc`, card with 2 MiB (QEMU only makes powers of two) | 800x600, and the four colours |
| V6 | `pc`, VMware card | as V1 and V2, from BAR1 |
| V7 | `q35`, harness mark, no probe | `[fb] gop none`, no `[fb] vga`, still text mode |
| V8 | `pc`, no harness mark, no test programs | `[fb] vga`, the desktop on the screen, and its question after Super+Q: what a user gets |

**2.9 Mutants**

| Name | Change | Red on |
|---|---|---|
| VG1 | the picture memory is always BAR0 | V6 |
| VG2 | no registers are read back | V5 |
| VG3 | the kernel's view of the picture memory begins 4 pixels late | V2 |
| VG4 | `start` does not set the mode again | V4 |
| VG5 | the harness mark is not looked at | V7 |
| VG6 | only with the probe | V8 |
| VG7 | `start` clears the picture memory | V4 |

Not gated: the bit for linear picture memory (QEMU shows the picture without it), memory decoding (the firmware has
switched it on), and the 1024x768 step (no QEMU card has room for just that).

## 3. P2: a PS/2 mouse

**3.1 The controller** (ports `0x60`, `0x64`) carries keyboard and mouse. Bit 5 of the status says whose byte waits. Today
the keyboard's interrupt takes every byte as a key. New: one function reads a byte and gives it to the one it belongs to,
and both interrupts (1 and 12) call it.

**3.2 Start**, at boot after the other input devices, interrupts off, every wait bounded: no controller (`0xFF`) or no answer
ends it without a word more than `[ps2] no mouse`. Otherwise: second port on, its interrupt on in the controller's mode
byte, defaults, the knock for a wheel (sample rates 200, 100, 80, then ask for the id: 3 means wheel), reports on. A key
that arrives in between goes to the keyboard.

**3.3 Reports** have three or four bytes. Bit 3 of the first is always 1; a first byte without it is dropped. If more than
200 ms pass inside a report, the next byte begins a new one. Both rules bring a stream with a lost byte back in step. A
movement whose overflow bit is set is ignored, its buttons count. Up is positive on the wire and down on the screen; the
wheel is the other way round. All goes to the one pointer (`pointer.c`).

**3.4 Sleep.** `ps2kbd_restore` starts the mouse again after the controller's mode.

**3.5 Gate `smoke-ps2mouse`** (`tools/ci/ps2check.py`), one boot of `pc` with the card of P1, no USB and, with `QEMU_GATE_TABLET=0`, without
the tablet that a gate's control socket brings along, so QEMU's PS/2 mouse is the only pointing device. (The first version had
the tablet: the buttons came through it, and MS9 stayed green.) Movements, buttons, wheel and keys come by QMP; the witnesses are the desktop,
which prints every button with its place, and the test window, which prints its keys.

| Arm | What must be so |
|---|---|
| M7 | the kernel's own test of the rules in 3.3: a lost byte, a false first byte, a pause, an overflow, both signs |
| M1 | found, with a wheel |
| M5 | 21 keys typed with a movement before each arrive whole and in order, nothing else arrives |
| M2, M3 | after five movements in all directions the buttons go down exactly where the pointer should be; each is the right one |
| M4 | wheel up is +1, wheel down is -1 |
| M6 | after a sleep it still moves and clicks |

| Mutant | Change | Red on |
|---|---|---|
| MS1 | no knock for the wheel | M1 |
| MS2 | up and down exchanged on the way to the pointer | M2 |
| MS3 | bit 5 of the status ignored: all bytes are keys | M5 |
| MS4 | not started again after a sleep | M6 |
| MS5 | wheel the wrong way | M4 |
| MS6 | a first byte without bit 3 is taken | M7 |
| MS7 | no time limit inside a report | M7 |
| MS8 | the overflow bits ignored | M7 |
| MS9 | only the left button passed on | M3 |

Not gated: a controller without a mouse (every QEMU PC has one), and a key that arrives during the start.

## 4. P3: Intel's network card 82540EM

**4.1 The card** (8086:100E; also 100F and 1004, the other two that VirtualBox offers) has the same descriptors and the same
registers at the same places as the 82574L, for all that `e1000e.c` uses. What differs: no MSI-X, and a memory BAR that may be
followed by an I/O BAR, which is not used.

**4.2 One network card for the stack.** `nic.h`: send, receive callback, address, ready. The first that is there in the order
virtio, 82574L, 82540EM. lwIP's glue asks only this. Today the 82574L is driven for a self-test only; it becomes a
network card for the stack if there is no virtio card, and keeps its self-test lines.

**4.3 Interrupts.** The line that the firmware wrote into the configuration space, through the PIC, as virtio does without MSI-X.
The handler reads the cause register, which also clears it, takes what has arrived, and is safe on a shared line. The
10 Hz tick of the network stack looks too, so a lost interrupt costs a delay and not the network.

**4.4 Gate `smoke-e1000`**, `pc`, the card alone: an address by DHCP, the host's connection to the echo service, a ping burst
without loss, the time of one ping far below a tick of 100 ms (interrupts, not the tick), working after a sleep; then the
same with the 82574L on `q35`. Mutants follow with the code.

## 5. Limits

- Real PCs with the old BIOS and a real graphics card get no desktop: their modes are set by BIOS calls in 16-bit mode, which
  only the loader can make. That would be a change of `boot/`, which the operator decides.
- One fixed size. VirtualBox's window does not resize the desktop.
- PS/2 touchpads work as the mouse they pretend to be.
- VirtualBox itself does not run here or in CI. Until it has been tried there, this is "gated in QEMU", not "works in
  VirtualBox".
