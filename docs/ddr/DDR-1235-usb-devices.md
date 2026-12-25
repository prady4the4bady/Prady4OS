# DDR-1235: USB: checked descriptors, several devices, mouse, hubs, storage (C4.1)

**Status:** design. P1 to P5 are specified in full (sections 6 and 11 to 14). P6 has its order and its decisions; it gets an amendment before its code.
**Checklist:** C4.1, "hubs, mouse, mass storage, descriptors hardening". Needs C1.4 (done).
**Builds on:** DDR-1161 to DDR-1165 and DDR-1167 (xHCI bring-up and one keyboard).

## 1. What there is

`kernel/drivers/usb/xhci.c` (557 lines) starts the first xHCI controller, takes the first connected root port, and drives a boot keyboard there. Gates: `smoke-xhci`, `smoke-usbkbd`.

## 2. What is missing or wrong

Read from the code; none of it comes from a failure report.

1. **One device.** All state is in two static structs. A second device on another port is seen and ignored. If the first device is not a keyboard, or fails, a keyboard behind it is never tried.
2. **Descriptors are only half checked.** The loop checks that a descriptor ends inside the data. It then reads bytes 5 to 7 of an interface descriptor and bytes 2 to 6 of an endpoint descriptor without checking that the descriptor is that long. So a device can have bytes of the next descriptor taken for a class. All reads stay inside one page, so today this gives wrong decisions, not a memory error.
3. **Alternate settings are not looked at.** An endpoint that belongs to another setting of the interface can be taken.
4. **A configuration longer than 256 bytes is cut** and parsed as if it were whole.
5. **No recovery.** A STALL halts the control endpoint and nothing resets it. A device that does not answer costs 50,000,000 `pause` loops, which is not a time.
6. **An event is not matched to its request.** `control()` takes the next transfer event, whichever slot or endpoint it came from. With one device that is always the right one.
7. **Full speed is not handled:** the packet size of the control endpoint stays 8, and the interval of an interrupt endpoint is converted as for high speed. The interval is not checked either: the exponent given to the controller, which can be 0 to 15 for an interrupt endpoint, is any number up to 254 that the device likes.
8. **The keyboard is read from the clock tick**, 100 times a second, because the driver uses no interrupt.
9. **A mouse is taken for a keyboard.** The driver checks class 3 and subclass 1, the boot devices, but not the protocol: 1 is a keyboard, 2 a mouse. With only QEMU's `usb-mouse` attached it prints `proto=2` and then `hid-armed` (booted on 2026-12-24). Button and movement bytes would become key codes.
10. **A short answer is not noticed.** The driver asks for no event at the end of a short data stage (no ISP flag) and reads the length from the status stage, which always reports nothing left. So `len` is always what was asked for, and the check for it cannot fail. The bytes that did not come are zeros, or what an earlier answer left in the buffer.

## 3. Threat model

A USB device is not trusted. It chooses every byte of its descriptors, its answers, their length and their time. It cannot write to memory by itself; only the controller does, into buffers and lengths that the driver sets.

The driver must therefore:
- never read or write outside its buffers, whatever the device says;
- never wait longer than a fixed time for a device, and never let one device keep the others from being set up;
- refuse a device whose descriptors break the rules below, and say so in one line.

What this does not cover: a device that is honest in form and says it is a keyboard is a keyboard. It can type. Every system without a device allow-list has this limit. It is made smaller here because devices are set up at boot only (section 9).

## 4. The parts, one PR each

| Part | Content | Gate |
|---|---|---|
| P1 | one checked parser for all descriptors | `smoke-usbdesc` |
| P2 | device table: every root port, several interfaces, interrupts, time limits, recovery | `smoke-usbdev` |
| P3 | mouse | `smoke-usbmouse` |
| P4 | hubs | `smoke-usbhub` |
| P5 | mass storage as a block device | `smoke-usbstorage` |
| P6 | files on a USB stick, after the FAT32 driver is made safe for a stranger's disk | `smoke-usbfat` |

The order follows the needs: P3 to P5 all need the table of P2, and P2 must not trust what P1 has not checked.

## 5. How bad devices are tested

QEMU's own USB devices behave. QEMU also has `usb-redir`, which passes a device through a socket. `tools/qemu_runner/usb_fake.py` listens on that socket and plays a device: it answers each request with the bytes, the error, or the silence that the test wants.

A prototype was run on 2026-12-24 (local): our driver enumerated a scripted keyboard, vendor 0x1209, product 1, up to `[xhci] hid-armed`. The module is part of the QEMU packages that CI installs already, so no workflow change is needed. If the module were missing QEMU would not start, and the gate would fail.

No key press and no real device takes part. QEMU only, not verified on real hardware.

## 6. P1: descriptors

**U1. One parser, no kernel in it.** `kernel/drivers/usb/usb_desc.{c,h}`: plain C over a byte array and a length. No allocation, no output, no device access. The kernel and a host test compile the same file.

```c
int usb_parse_device(const uint8_t *b, uint32_t len, uint32_t speed, struct usb_devinfo *out);
int usb_parse_config(const uint8_t *b, uint32_t len, uint32_t speed, struct usb_config *out);
```

Both return 0 or a negative reason (`USB_BAD_...`), one for each rule. After a refusal `out` holds nothing usable.

**U2. Device descriptor.** At least 18 bytes were received; `bLength` is 18; the type is 1; there is at least one configuration. The packet size of endpoint 0 is one that the speed allows (USB 2.0 section 5.5.3): low 8; full 8, 16, 32 or 64; high 64. For SuperSpeed the field is the exponent 9.

**U3. Configuration.** The header has at least 9 bytes and type 2. `wTotalLength` is at least 9 and at most 4,096, the driver's buffer. All of it was received. A longer or shorter one is refused, never cut. The driver asks twice, first for the header alone. The parser goes by the second answer only, and by how much of it came, because the device can say something else the second time.

**U4. The walk.** Each descriptor has `bLength` of at least 2 and ends inside `wTotalLength`. If one does not, the whole configuration is refused: after a wrong length nothing that follows can be trusted.

**U5. Interfaces.** At least 9 bytes. Only alternate setting 0 is kept, because the driver never selects another. The endpoints of other settings are skipped. A second setting 0 for the same interface number refuses the configuration. Up to 8 interfaces are kept; more are skipped.

**U6. Endpoints.** An endpoint descriptor under 7 bytes, or one before any interface, refuses the whole configuration, as in U4. An endpoint that breaks one of the rules for its values makes only its interface unusable (`bad = 1`); the others stay usable:
- its number is 1 to 15 and the reserved address bits are 0;
- its packet size is not 0 and not above the limit of its speed and type (USB 2.0 sections 5.5 to 5.8; USB 3.2 section 9.6.6). At high speed bits 12 and 11 of an isochronous or interrupt endpoint are not size but extra transactions, 0 to 2;
- no endpoint of the configuration has the same number and direction. Two interfaces would otherwise share one ring.
Up to 4 endpoints per interface are kept; more are skipped.

The interval of an interrupt endpoint is delivered as the controller wants it, the n in 2^n × 125 µs (xHCI section 6.2.3.6): the value minus one at high speed and above, 0 to 15; from milliseconds, rounded down to a power of two, at full and low speed, 3 to 10. A value out of range becomes the nearest one in range and does not make the interface unusable, because it only sets the pace.

**U7. The driver.** `xhci_address` uses the parser in place of its loop.
- A refused device gives one line, `[xhci] port=<n> refused reason=<r>`, and is left alone.
- Only class 3, subclass 1, protocol 1 is driven as a keyboard. Anything else gives `[xhci] port=<n> no-driver class=<c> sub=<s> proto=<p>`.
- `control()` sets the ISP flag on the data stage. The controller then reports a short answer with its remainder before the status stage. It returns at most `len`, also when the controller reports a larger remainder.
- The lines that `smoke-xhci` and `smoke-usbkbd` look for do not change.

**U8. Gate `smoke-usbdesc`.** First a host program, `tools/ci/usb_desc_test.c`, then four boots.

| Arm | What is checked | On today's kernel |
|---|---|---|
| H1 | every interval at every speed gives the right exponent, and six good sets give the expected values: keyboard, mouse, hub, storage, a keyboard with a mouse and alternate settings, and one with more interfaces and endpoints than are kept | no such parser |
| H2 | one bad set for each rule of U2 to U6 is refused with that rule's reason, or marks only its interface | no such parser |
| H3 | each good set is cut at every length, with and without `wTotalLength` set to that length, and then each byte takes all 256 values. Input and result each end at an unreadable page. No fault, and every count and size in the result is within its limit | no such parser |
| B1 | boot with a scripted keyboard: `hid-armed`. It shows that the script works | passes, on purpose |
| B2 | boot with the same keyboard whose interface descriptor says 5 bytes, followed by a 3-byte descriptor that starts 3, 1, 1: refused, and no `hid-armed` | red: the old loop reads 3, 1, 1 as a boot keyboard and arms it |
| B3 | boot with QEMU's own `usb-mouse`: `no-driver … proto=2`, and no `hid-armed` | red: armed as a keyboard |
| B4 | boot with a scripted keyboard that sends 33 of the 34 bytes of its configuration: refused, and no `hid-armed`. The byte that does not come is the interval, which the old loop does not check | red: not noticed, and armed |

| Mutant | Change | Red on |
|---|---|---|
| UP1 | the length check for interfaces is gone | H2, H3 (fault), B2 |
| UP2 | the length check for endpoints is gone | H2, H3 (fault) |
| UP3 | the check that a descriptor ends inside the total is gone | H2, H3 (fault) |
| UP4 | other alternate settings count too | H1, H2 |
| UP5 | the check for a repeated endpoint is gone | H2, H3 |
| UP6 | the packet size limits are gone | H2, H3 |
| UP7 | the limit of 8 interfaces is gone | H1, H2, H3 (fault) |
| UP8 | the driver goes on after a refusal | B2, B4 |
| UP9 | the protocol check is gone | B3 |
| UP10 | the ISP flag is gone | B4 |
| UP11 | the interval is the value minus one at every speed, without a limit | H1, H3 |

The adjusted total in H3 is needed: a set that is only cut is refused by U3, before the walk, and UP1 to UP3 would never read past the end.

## 7. P3 to P6, in outline

**P2, device table.** In full in section 11.

**P3, mouse.** In full in section 12.

**P4, hubs.** In full in section 13.

**P5, mass storage.** In full in section 14.

**P6, files.** The FAT32 driver believes its disk: it ignores some read errors, checks a cluster number only against the end mark, and follows a chain that loops for ever. A stick can come from anyone. So P6 first makes the driver refuse such a disk, with images made for each case, and then mounts the first partition at `/usb`.

## 8. Sizes

The parser is about 200 lines. On `c33-user`, the last branch below this one whose LOCKDEP=1 size was measured, 142,704 B are left below the gate, so no part should need a larger window. Each part states its own number.

## 9. Limits

- Devices are set up at boot only. A device that is plugged in later is ignored; one that is removed gives errors, not a hang.
- No USB Attached SCSI, no isochronous transfers (audio, camera), no report descriptors (tablets, multimedia keys), no SuperSpeed hubs, no firmware handoff for USB keyboards, one controller.
- QEMU's hub is full speed. Slow devices behind a high-speed hub are not gated.
- QEMU (TCG) only, not verified on real hardware.

## 10. Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened. The capability model does not change: USB input and disks reach programs through the calls that exist, with the rights that exist. No change to V1 scope or checklist order.

## 11. Amendment 1: P2, the device table

### 11.1 Two more defects

11. **The boot waits for the device.** Setup runs in the PCI scan, before the scheduler, and every wait is a loop of 50,000,000 `pause`. One device that does not answer stops the whole boot for that long, for each request.
12. **The speed is read before the port reset.** A high-speed device looks like a full-speed one until the reset is over (USB 2.0 section 7.1.7.5). QEMU shows the right speed at once, so no gate sees this.

### 11.2 Decisions

**V1. A thread of its own.** `xhci_init` only starts the controller. When the scheduler runs, the kernel thread `usb` sets the devices up, and later repairs what fails. Each of its waits is a sleep, so nothing else waits for a USB device. The end of the setup is one line: `[xhci] scan done used=<n> unused=<n> refused=<n> pages=<n>`; `pages` counts what the devices hold. Other CPUs print at the same time now, so the driver writes each of its lines in one piece (`kline`). The limit of 15 s for the whole scan from the outline is dropped: it protected the boot, which no longer waits, and it would have let slow devices keep a good one behind them out.

**V2. The table.** 16 entries. Each connected root port in turn: reset, speed, Enable Slot, Address Device, descriptors, configuration, drivers. A device has three pages of its own (context, control ring, data) and two for each endpoint in use (ring, data). The pauses of USB 2.0 are kept, at least: 100 ms before the first port, so that devices have connected (section 7.1.7.3), 10 ms after a reset (7.1.7.5), 2 ms after the address (9.2.6.3).

**V3. An event ends a request only if it names it.** A request is known by the addresses of its TRBs, up to three. An event must name the slot, the control endpoint and one of these addresses; for a command, the address. All other events are dropped. Any of the three counts, because an error is reported where it happened: a real controller names the data or the status TRB, QEMU the first one. One lock with interrupts off guards the rings, the event position and the requests.

**V4. One interrupt.** MSI-X vector 51 to the boot CPU, which alone takes events off the ring, as now (`ps2kbd_feed` is safe on that CPU only). A report is copied under the lock and delivered without it. Each request for a report asks for one whole packet, so a report longer than 8 bytes is no error; one of fewer than 8 is ignored. If the controller has no MSI-X, the clock tick of the boot CPU does the same work and the controller's interrupts stay off. It is one or the other, not both: a tick that also polls would hide a broken interrupt. A line says which: `[xhci] irq=51` or `[xhci] irq=tick`. One run takes at most one ring of events, so that a device that sends without end cannot keep the CPU in the handler.

**V5. Time.** 1 s for a request, 5 s for a device from its port reset to its last request, measured with `ktime_mono_ns`. A request that gets no answer in time ends the device. No device is tried twice.

**V6. A command can be held up by a device.** Address Device waits for the device to answer SET_ADDRESS, and the device can hold that answer back for ever. A command that takes longer than 1 s is aborted (CRCR, Command Abort). When the controller confirms the stop, the command ring starts afresh: it is cleared, and the controller is given its start again. Without that a command that never ran would still be in the ring and would run later, for a device that is given up. Then the next device is tried. If it does not confirm within 5 s (the time that xHCI section 4.6.1.2 names), the driver gives the controller up: `[xhci] FAIL controller`, nothing more is sent, all memory is kept.

**V7. A STALL is an answer.** It halts the control endpoint: Reset Endpoint, then Set TR Dequeue Pointer to the place behind the request. The position must be set, because the controller stands at the failed request. Only GET_CONFIGURATION may be refused in this way: the driver does nothing with its answer but print it (`got=255` when there is none). After any other STALL, and after any other error, the device is given up.

**V8. Giving up.** One line, `[xhci] port=<n> refused reason=<r>`, then Stop Endpoint for what runs, then Disable Slot, then the port is switched off. The last step matters because the device still answers to its address, and the controller may give the same address to the next one. The pages go back only when the controller has confirmed Disable Slot. If it does not, they are kept, because the controller could still write to them. A device that no driver wants ends the same way, without the line.

| Reason | Meaning |
|---|---|
| 1 to 10 | descriptors, section 6 |
| 20 | no answer within 1 s |
| 21 | STALL |
| 22 | transfer error |
| 23 | the port reset failed |
| 24 | a command for the device failed or was aborted |
| 25 | no memory, or the table is full |
| 26 | the 5 s are over |

**V9. Endpoint 0 at full speed.** Its packet size is one of four and only the device knows it. The driver starts with 8, reads 8 bytes, and sets the size from them with Evaluate Context. `usb_parse_mps0` in `usb_desc.c` checks these 8 bytes, so the rules for descriptors stay in one file. The full descriptor that follows must name the same size. The driver prints the size from the device context, which the controller writes.

**V10. All interfaces.** Each interface is offered to the drivers. P2 has one driver: a boot keyboard, class 3, subclass 1, protocol 1, with an interrupt IN endpoint. Up to two such interfaces for each device; one Configure Endpoint command for all endpoints. Each keyboard keeps its own last report. New line: `[xhci] port=<n> keyboard ep=<address>`.

**V11. When the report endpoint halts.** The handler releases every key this keyboard holds, so that no Shift stays pressed, and wakes the thread. The thread does Reset Endpoint, Set TR Dequeue Pointer and CLEAR_FEATURE(ENDPOINT_HALT), and then asks for the next report. After 8 halts without a report of at least 8 bytes in between the device is given up: `[xhci] port=<n> lost`. During the scan this is looked at after each port. The lines about a halt are written for the first 8 halts of a device only, so that a device cannot fill the log.

### 11.3 Gate `smoke-usbdev`

`usb_fake.py` gets more devices. `usb_gate.sh` now also waits for `[xhci] scan done` in every boot, because the setup has moved behind `NEXUS: starting scheduler`; this holds for B1 to B4 too. No device is set up after that line, so a forbidden `hid-armed` cannot come later.

| Arm | Devices, in port order | Required |
|---|---|---|
| D1 | eight on one controller with nine USB 2 ports: (5) never answers; (6) stalls everything; (7) a keyboard that stalls GET_CONFIGURATION and then sends a report every 10 ms without end; (8) a keyboard that takes 20 ms for each answer; (9) two keyboards in one device at full speed that take 0.65 s for each answer; (10) a device of an unknown class, and a keyboard as second interface; (11) a keyboard at full speed with 64-byte packets; (12) a device of an unknown class only | 5: reason 20. 6: reason 21. 7, 8, 11: keyboard. 9: reason 26. 10: `no-driver` and keyboard. 11: packet size 64. `used=4 unused=1 refused=3` and the exact number of pages |
| D2 | one keyboard on a controller without MSI and MSI-X | set up, and its fourth report arrives |
| D3 | (5) a keyboard that holds Shift, stalls its report endpoint, and works again after CLEAR_FEATURE; (6) one that stalls it every time | 5: one key released, recovered, fourth report. 6: lost |
| D4 | two keyboards; the driver does not tell the controller about the first Address Device command (test switch `usbcmd`) | the abort line; 5: reason 24; 6: keyboard |

The ninth port of D1 stays empty: QEMU puts a hub of its own in front of the last free port. (9) needs eight answers, 5.2 s, and none of them takes 1 s. In D3 the device starts its reports afresh after each repair, because QEMU stops the endpoint when the driver resets it; (5) therefore goes on with other reports once CLEAR_FEATURE has arrived.

On today's kernel all four are red: D1 because only port 5 is tried, D2 and D3 because no such line exists, D4 because there is no abort.

| Mutant | Change | Red on |
|---|---|---|
| UT1 | only the first connected port is tried | D1, D3, D4 |
| UT2 | any transfer event ends the request in flight | D1 (port 8, while port 7 sends) |
| UT3 | no repair after a STALL on endpoint 0 | D1 (port 7) |
| UT4 | a request may take 100 s | D1 (port 5: reason 26) |
| UT5 | a device may take 100 s | D1 (port 9) |
| UT6 | the interrupt handler is not registered | D1, D3, D4 |
| UT7 | the clock tick does not poll | D2 |
| UT8 | the pages of a device that is given up are not returned | D1, D4 (pages) |
| UT9 | no Evaluate Context | D1 (port 11) |
| UT10 | only the first interface is offered | D1 (ports 9 and 10: the late keyboard then needs less than 5 s) |
| UT11 | a halted report endpoint is not repaired | D3 |
| UT12 | no limit of 8 | D3 (port 6) |
| UT13 | keys are not released | D3 (port 5) |
| UT14 | after an abort the ring starts afresh, but the controller is not told | D4 (port 6) |

**Not gated:** the speed after the reset (QEMU shows it before); the pauses (QEMU's devices need none); that a refused device's port is switched off (QEMU ignores that write); the memory that is kept when Disable Slot is not confirmed; a controller that does not confirm an abort. QEMU never does these things.

### 11.4 Limits, in addition to section 9

- A key that is held when its keyboard is pulled out stays pressed.
- 1 s for a request is less than the 5 s that USB 2.0 section 9.2.6.1 allows at most. A device that needs longer is refused.
- QEMU (TCG) only, not verified on real hardware.

## 12. Amendment 2: P3, the mouse

### 12.1 What there is

The pointer lives in `virtio_input.c`: position, buttons, wheel, the press that no program has seen yet, and four counters for the heartbeat line. Only the virtio driver writes it. Two things there do not fit a mouse:

1. **A relative step is far too small.** The position is an axis of 32,768 steps for the whole screen. A relative event adds its count to that number, so on a screen of 1,024 pixels 32 counts move the pointer by one pixel. Only QEMU's `virtio-mouse-pci` sends such events, and no gate uses it.
2. **One device owns the buttons.** With a second one, the last event would decide.

### 12.2 Decisions

**M1. One pointer.** `kernel/drivers/input/pointer.{c,h}` holds all of that state, and both drivers feed it. Only one of the counters stays behind; it is about the virtio queue. The drivers feed it on the boot CPU with interrupts off, like `ps2kbd_feed`: that is where both interrupts go. `SYS_MOUSE_POLL` reads there. Its number, its rights and its answer do not change; it gives ENODEV until the first pointer is there, and the compositor already asks again in every frame.

**M2. One count is one pixel.** A relative step works on whole pixels: the position becomes a pixel, the step is added, the result is kept on the screen, and the middle of that pixel becomes the new position. So no rounding error adds up, whatever the width of the screen. There is no acceleration. Relative events of the virtio driver take the same way, which corrects item 1. Absolute events (the tablet) keep their exact mapping.

**M3. Buttons are counted.** A button is down while at least one device holds it. Each driver remembers what its own device holds and hands over the change. A device that halts or is given up lets go of its own buttons only.

**M4. The boot protocol.** Class 3, subclass 1, protocol 2, with an interrupt IN endpoint; SET_PROTOCOL as for the keyboard. A report has at least 3 bytes: buttons (left, right, middle in bits 0 to 2), then the steps to the right and down, signed. If a fourth byte comes it is the wheel. The HID standard leaves that byte to the device (HID 1.11, appendix B.2). QEMU's mouse sends the wheel there, and Linux's boot mouse driver reads it so.

**M5. The driver.** The keyboard endpoint of section 11 becomes a report endpoint that has a kind. Every rule of section 11 holds for it: time, halts, giving up. A device can have two, so a receiver for a keyboard and a mouse works. New line: `[xhci] port=<n> mouse ep=<address>`. `released=` counts buttons as well as keys.

### 12.3 Gate `smoke-usbmouse`

A test program (`ptrtest`, in the probe pack) waits for a pointer, reads it every 10 ms until nothing has changed for 1 s, and prints one line: the position, all buttons it ever saw, the buttons at the end, and the sum of the wheel steps. The screen has 1,024 × 768 pixels in these boots, and the pointer starts in the middle, at 512, 384.

| Arm | Devices | Required |
|---|---|---|
| O1 | a scripted mouse: ten times 128 left and up; 100 right and 50 down; fifty times 1 down; 30 left and 20 up; left button down and up; three wheel steps up and one down | `x=70 y=80 seen=1 held=0 wheel=2` |
| O2 | two scripted mice; the first presses the left button and keeps it, the second presses and lets go of it | `seen=1 held=1` |
| O3 | one device with a keyboard and a mouse; the mouse holds its right button and stalls; after CLEAR_FEATURE it moves 7 right and 9 down | keyboard and mouse lines; one button released, recovered; `x=519 y=393 seen=2 held=0` |
| O4 | QEMU's own `usb-mouse`, moved 300 right and 50 down and clicked through the monitor | `x=812 y=434 seen=1 held=0` |
| O5 | the same with `virtio-mouse-pci` and no USB device | `x=812 y=434 seen=1 held=0` |

Today nothing drives a USB mouse, so O1 to O4 are red. O5 is red because of item 1 in section 12.1: 300 counts move the pointer 9 pixels.

**Arm B3 of `smoke-usbdesc` changes.** It demanded that QEMU's mouse gets no driver. Now it demands the mouse driver's line and forbids `keyboard ep=`. What it guards stays the same: a mouse is never taken for a keyboard.

| Mutant | Change | Red on |
|---|---|---|
| MO1 | the steps are read as unsigned | O1 |
| MO2 | the pointer is not kept on the screen | O1 |
| MO3 | the lower edge of the pixel becomes the position, not its middle | O1, O4, O5 (down) |
| MO4 | the fourth byte is ignored | O1 (wheel) |
| MO5 | the last device to report decides about the buttons | O2 |
| MO6 | buttons are not released when the endpoint halts | O3 |
| MO7 | protocol 2 is not offered to the driver | O1 to O4, B3 |
| MO8 | a relative step adds its count to the axis, as before | O1, O3, O4, O5 |
| MO9 | a mouse is driven as a keyboard | O1 to O4, B3 |

The values of O1 to O5, and what MO1 to MO5 and MO8 change, were checked on the build host with the drafted code before the first boot.

**Not gated:** two pointers of different kinds at once (tablet and mouse), a fourth byte that is not a wheel, and the compositor with a USB mouse. The compositor reads the call that O1 to O5 read and that `smoke-mouse` checks with the tablet.

### 12.4 Limits, in addition to sections 9 and 11.4

- No acceleration, and no buttons beyond the third.
- A mouse that has no boot protocol (subclass 0) is not driven.
- QEMU (TCG) only, not verified on real hardware.

## 13. Amendment 3: P4, hubs

### 13.1 What there is

A hub gets an address and a configuration, and then `no-driver class=9`. Nothing behind it is ever seen. That includes every keyboard in a monitor or a docking station, and the last devices of a full QEMU controller, which puts a hub of its own in front of its last free port.

### 13.2 Decisions

**W1. Which hubs.** An interface of class 9 on a full or high-speed device. Up to 5 hubs may lie between a device and its root port, as USB 2.0 allows. A sixth gets `no-driver`. A device that is a hub gets no other driver. A SuperSpeed hub is not driven (section 9).

**W2. The descriptor.** GET_DESCRIPTOR type 0x29 after the configuration is set. It must have at least 7 bytes, name that type and at least one port. Anything else is reason 27. Ports above 15 are not used: one digit of the route that the controller needs cannot name them. The interrupt endpoint of the hub is not used, because devices are looked for only once (section 9).

**W3. The order.** First all root ports, then the hubs, those nearest to a root port first. So a device in a socket of the machine never waits for one behind a hub. In one scan at most 64 devices are tried: a hub can claim devices without end, and each may take its 5 s. Then the scan stops: `[xhci] scan stopped tried=64`.

**W4. One port.** SET_FEATURE(PORT_POWER) for every port, then the time that the hub names for its power, then the 100 ms of section 11. A port that reports a connection is reset with SET_FEATURE(PORT_RESET). The driver asks every 10 ms, for at most 1 s, whether the reset is over, and clears that mark. The port must then be enabled. The speed comes from its status: low, full or high. High speed behind a full-speed hub is impossible and refused. From here on all rules of section 11 hold, with the same 5 s for a device from its port reset on.

**W5. What the controller must know.** For every device the route, one digit for each hub on the way, and the root port. For a hub also that it is one, its number of ports and, at high speed, the think time of its translator. For a low or full-speed device behind a high-speed hub the slot and the port of that hub. If full-speed hubs lie between, it is still the high-speed hub that counts. All of it is arithmetic over a few numbers, so it is in a file of its own, `usb_hub.c`, which the build host tests.

**W6. A hub that fails.** Any request to a hub that fails after its setup closes the tree behind its root port: no hub there is asked again and no more devices are set up. What works there goes on. The reason is a device that is to be switched off and cannot be: it may still answer to its address or, before it has one, to address 0, and the next device would then share it. One line: `[xhci] port=<hub> hub failed reason=<r>`.

**W7. Switching off.** As in V8, but for a device behind a hub the port is switched off first, with CLEAR_FEATURE(PORT_ENABLE), and Disable Slot comes after that. If the hub does not confirm, the slot and the pages are kept.

**W8. Names.** A device behind a hub is named by its path: `port=5.2.1` is port 1 of the hub at port 2 of the hub at root port 5. The names of devices at a root port do not change. The line about a port reset now ends with the speed.

| Reason | Meaning |
|---|---|
| 27 | the hub descriptor is wrong |

### 13.3 Gate `smoke-usbhub`

QEMU's hub is real enough to carry real devices, but it never fails and has full speed only. `usb_fake.py` gets hubs that misbehave. Behind them QEMU knows no device, so a device that such a hub claims ends with reason 24. That is enough to see how far the driver came. The machine's firmware uses hubs too, before the kernel does. So a scripted hub forgets the state of its ports on a reset, as a real one does, and the gate looks only at requests after the last reset.

On the build host, `tools/ci/usb_hub_test.c`:

| Arm | What | Required |
|---|---|---|
| N1 | descriptors: QEMU's, one of a high-speed hub, one with 255 ports; every length below 7 at the end of a page; wrong type, wrong length field, no port | the numbers of ports, power time and think time, or reason 27 |
| N2 | port status words | low, full, high; none for high speed behind full speed |
| N3 | twelve places, with the three words worked out by hand from xHCI section 6.2.2: at a root port, behind one and two hubs of each speed, behind five, and the hubs themselves | the words; no sixth level |

Boots:

| Arm | Devices | Required |
|---|---|---|
| T1 | five QEMU hubs in a chain, at 5, 5.2, 5.2.3, 5.2.3.4 and 5.2.3.4.1. A mouse at 5.1, a scripted low-speed keyboard at 5.3, QEMU's keyboard at 5.2.3.4.1.2, and a sixth hub, scripted, at 5.2.3.4.1.1 | all three input devices armed, speed 2 for the slow one, the fourth report of the last keyboard after two keys; `no-driver class=9` for the sixth hub; the exact number of pages |
| T2 | scripted hubs with (5) no port, (6) a wrong type, (7) 6 bytes, (8) a STALL for the descriptor. (9) 255 ports and a device at port 15 and at port 16, which shows up 400 ms after the port gets power; the hub names that time. (10) port 1 never ends its reset, port 2 is not enabled after it, port 3 has a device. (11) a keyboard | 5 to 7: reason 27. 8: reason 21. 9.15, 10.3: reason 24, and the driver has switched 9.15 off. 10.1, 10.2: reason 23. 11: keyboard. Nothing about 9.16 |
| T3 | five scripted hubs that claim a device at each of 15 ports, and a keyboard at root port 10 | the keyboard is armed before the first device behind a hub is tried; 64 tries, then the scan stops |
| T4 | (5) a QEMU hub with a keyboard at 5.1, a scripted hub at 5.2 that never answers when its port 1 is to be switched off, and a QEMU hub with a mouse at 5.3. (6) a QEMU hub with a mouse | `port=5.2 hub failed reason=20`; the slot and its three pages are kept; nothing about 5.3.1; the keyboard at 5.1 still types; the mouse at 6.1 works |

Today all four are red, because no hub is driven.

| Mutant | Change | Red on |
|---|---|---|
| HU1 | the digits of the route in the wrong order | N3, T1 (from the third level on) |
| HU2 | a sixth hub is accepted | N3, T1 |
| HU3 | the ports get no power | T2, T3, T4 |
| HU4 | the time that the hub names for its power is not waited for | T2 (9.15) |
| HU5 | a device behind a hub is not reset | T1, T2 (9.15, 10.3), T3, T4 |
| HU6 | a port that is not enabled is used | T2 (10.2) |
| HU7 | ports above 15 are looked at | N1, T2 (port 9) |
| HU8 | the translator is always the nearest hub | N3 |
| HU9 | a hub is searched as soon as it is set up | T3 (order) |
| HU10 | no limit of 64 | T3 |
| HU11 | a hub that failed is asked again | T4 (5.3.1) |
| HU12 | the slot is given back although the port could not be switched off | T4 (pages) |
| HU13 | the port behind a hub is not switched off | T2 (9.15), T4 |
| HU14 | the low-speed mark is ignored | N2, T1 |

**Not gated:** that the driver hands the hub's own words to the controller, and what the controller does with them and with the translator words: QEMU reads only the route. High-speed hubs with real devices behind them, because QEMU has none.

### 13.4 Limits, in addition to sections 9, 11.4 and 12.4

- A hub with several translators is used as if it had one, which is its default setting.
- Over-current is not handled. A port that switches itself off stays off.
- QEMU (TCG) only, not verified on real hardware.

## 14. Amendment 4: P5, mass storage

### 14.1 What there is

A USB stick gets an address and a configuration, and then `no-driver class=8`.

Disks are known by a number from 0 to 7, in the order in which their drivers found them. The boot picks its disks by that number and by how many there are: the root file system, `/persist`, swap, the ext4 disk.

### 14.2 Decisions

**S1. Numbers of their own.** A removable disk gets a number from 8 to 11. `blk_count()` goes on counting the fixed disks only. So nothing that goes by position or by count can meet a USB disk, and the boot, swap and the installer do not change. `blk_read` and the other calls take both kinds of number. A fifth removable disk is refused (reason 25). No number is given out twice.

**S2. The list.** `SYS_DISK_LIST` names the removable disks after the fixed ones, as `usb0` to `usb3`, with a new flag, 0x40, for removable. They never get the flag for a disk that the installer may wipe.

**S3. Which devices.** An interface of class 8, subclass 6, protocol 0x50 (bulk only), with a bulk IN and a bulk OUT endpoint. Unit 0 only. A device gets input drivers or the disk driver, not both, and input goes first. The reason: a keyboard that keeps failing is given up, and its memory with it. Nobody may be waiting for the disk half of the same device then.

**S4. Start.** After the root ports and all hubs, and before the line `scan done`: one disk after the other, at most 20 s each. INQUIRY must say that it is a disk. TEST UNIT READY is repeated until the disk is ready. READ CAPACITY must give exactly 8 bytes, sectors of 512 bytes, and fewer than 2^32 of them. Then the disk gets its number: `[xhci] port=<n> disk index=<i> sectors=<n>`.

**S5. One command at a time.** The thread that wants the data runs the command itself and sleeps while it waits. A sleeping lock for each disk lets one thread in. A command has two or three steps: the command block (31 bytes), the data if there is any, the status block (13 bytes). Each step may take 10 s. A device with a disk has two bulk endpoints, each with a ring of its own. An event ends a step only if it names the slot, the endpoint and the TRB of that step, as in V3.

**S6. Memory.** The data goes through a block of 32 KiB that belongs to the driver, never straight to or from the caller's memory. Larger requests are split. A step that ran out of time may still be with the controller, and it must not find memory there that somebody else uses by then. The block also never crosses a 64 KiB boundary, which one TRB must not do. What the driver asks for itself (INQUIRY, capacity, sense data) goes to the device's own page: a write that is sent again must find its data unchanged.

**S7. What counts as done.** The status block has exactly 13 bytes, the right signature and the tag of this command, and its remainder is not larger than what was asked for. A read or write is done only if the status is 0, the remainder is 0 and every byte went over the wire. Nothing else is success.

**S8. When a step fails.**
- A STALL in the data step is an answer. The endpoint is started again (Reset Endpoint, Set TR Dequeue Pointer, CLEAR_FEATURE), and then the status is read. If the status block is refused, the same happens and it is read once more.
- Anything else means that the two sides no longer agree where they are: no answer, a refused command block, too much data, a status block that breaks S7, status 2 or more. Then comes the reset recovery of the standard: both endpoints are stopped, Bulk-Only Mass Storage Reset, CLEAR_FEATURE for both endpoints. After that one Configure Endpoint command drops and adds both, so that both sides count packets from 0 again. Line: `[xhci] port=<n> disk reset n=<count>`, for the first 8.
- Status 1 means that the disk refuses the command. REQUEST SENSE asks why.

**S9. Who recovers.** Only the thread `usb` sends commands to the controller and requests to endpoint 0. A thread that needs that for its disk leaves an order, wakes the thread `usb` and waits for the answer. The answer always comes, because everything that thread does has a limit.

**S10. Three tries.** A command is sent at most three times: again after a recovery, and again after a unit attention (the disk was reset or switched on). If the third try breaks as well, or the recovery itself fails, the device is given up as in V8, with the line `[xhci] port=<n> lost`. Every later call for this disk returns -EIO at once. One call can take 105 s for each 32 KiB in the worst case. A refusal for any other reason is -EIO for this call only.

**S11. A changed medium.** After its start, a disk that says that its medium may have changed (unit attention, code 0x28) is given up at once. Whoever uses this number means the old medium, and a write must not land on the new one. During the start the same answer is normal and means: ask again.

**S12. Flush.** SYNCHRONIZE CACHE for the whole medium. A disk that does not know this command has no cache that it could write back: that counts as success. Any other failure is an error.

| Reason | Meaning |
|---|---|
| 22 | also: three tries of a command broke during the start |
| 25 | also: more than four removable disks |
| 26 | also: not ready within 20 s |
| 28 | not a disk |
| 29 | no medium |
| 30 | the capacity: not 8 bytes, sectors of another size, or too many |

### 14.3 Gate `smoke-usbstorage`

The kernel gets a test behind the probe name `usbdisk`. After the scan it starts one thread for each removable disk. Sector 0 of the disk holds a list of orders: read, write, flush, pause. The thread carries them out and prints one line for each, with the return value and, for a read, the first 8 bytes of the SHA-256 of the data. So each stick brings its own test. `tools/qemu_runner/usb_image.py` makes the images, and Python works out the expected sums from them.

The firmware also asks each stick for its state. A scripted stick has no medium for the firmware. It starts to misbehave when somebody reads the 18 bytes of its device descriptor, which only the kernel does.

On the build host, `tools/ci/usb_scsi_test.c`:

| Arm | What | Required |
|---|---|---|
| C1 | the command blocks of all seven commands | the bytes, written down from the standards |
| C2 | status blocks: done, refused, wrong signature, wrong tag, status 2 and 3, remainder too large, 12 bytes | done, refused, or broken |
| C3 | INQUIRY of a disk, of a CD drive, of a missing unit, 4 bytes of one; capacities with sectors of 512 and 4096 bytes, 7 bytes of one, 2^32 sectors; sense data in both formats, whole and cut short | accepted or refused; key and code |

Boots:

| Arm | Devices | Required |
|---|---|---|
| R1 | five of QEMU's own sticks: SuperSpeed at port 1, high speed at two ports, full speed at two ports of a hub. On each: the whole contents; writes of 1, 64, 65 and 129 sectors and of the last sector; flush; the 129 sectors again; the whole contents again; three calls that go past the end. A program lists the disks | the first four are used, the fifth gets reason 25; every sum as worked out; -EINVAL past the end; the number of fixed disks as without sticks; the image files, byte for byte, after the boot; `usb0` to `usb3` with the new flag in the list |
| R2 | scripted: (5) a CD drive, (6) no medium, (7) sectors of 4096 bytes, (8) never ready, (9) first a changed medium, then five times not ready, then ready, (10) one device with a disk and, behind it, a keyboard | reasons 28, 29, 30, 26; (9) is the disk with number 8; (10) is a keyboard, and `no-driver class=8` |
| R3 | (5) a scripted stick with the faults below. (6) one that stops answering for good at one sector. One of QEMU's own that is pulled out during a pause. A keyboard | (5) as below; (6) two resets, then lost, -EIO; the pulled-out one: -EIO, lost; the keyboard still types afterwards |

The faults of the first stick in R3, in this order:

| Sector | What the stick does | Required |
|---|---|---|
| 16 | cannot read it: STALL, status 1, sense key 3 | -EIO, no reset; sector 17 is good |
| 32 | status 2 once, and then refuses everything until it is reset | data, reset 1 |
| 36 | the status block of the command before, once | data, reset 2 |
| 40 | refuses the command block once | data, reset 3 |
| 44 | half of the data, status 0, remainder 256 | -EIO, no reset |
| 48 | refuses the status block once | data, no reset |
| 52 | twice as much data as asked for, once | data, reset 4 |
| 64 | a write of 8 sectors: unit attention once | 0, and a read gives what was written |
| 72 | a write: status 0, but remainder 512 | -EIO |
| | flush | 0, and the script has seen SYNCHRONIZE CACHE |
| 96 | no answer once | data, reset 5 |
| 128 | the medium has changed | -EIO, lost; sector 1, good before, is -EIO now |

Today all boots are red, because no stick is driven.

| Mutant | Change | Red on |
|---|---|---|
| ST1 | a USB disk is registered like a fixed one | R1 (count, numbers), R2 and R3 (numbers) |
| ST2 | a request is not split | R1 (65 and 129 sectors) |
| ST3 | no check for the end of the disk | R1 (past the end) |
| ST4 | the tag is not compared | C2, R3 (36) |
| ST5 | the remainder is not looked at | R3 (72) |
| ST6 | a STALL in the data step is not cleared | R3 (17) |
| ST7 | another try without the reset | R3 (32) |
| ST8 | sense data goes into the data block | R3 (64) |
| ST9 | a changed medium is like any other unit attention | R3 (128) |
| ST10 | no limit of three tries | R3 (6) |
| ST11 | the start does not wait for a disk that is not ready | R2 (9) |
| ST12 | the kind of the device is not checked | C3, R2 (5) |
| ST13 | the disk driver goes before the input drivers | R2 (10) |
| ST14 | flush returns 0 and sends nothing | R3 (flush) |
| ST15 | the list does not say that a disk is removable | R1 (list) |

**Not gated:** that the packet counts of both sides agree after a recovery, because QEMU's devices do not check them. That the data never goes straight to the caller's memory. That an event for another TRB is dropped. Reset Endpoint in place of Stop Endpoint for an endpoint that has halted: QEMU stops a halted endpoint, too.

### 14.4 Limits, in addition to sections 9, 11.4, 12.4 and 13.4

- No file system on a stick yet: that is P6. No program can read or write a stick directly.
- The installer lists a USB disk, marked as removable, and refuses to use it.
- Unit 0 only, so a card reader with several slots shows its first one. No disks of 2 TiB or more, none with sectors of 4096 bytes.
- A write-protected stick is a disk like any other. Its writes fail with -EIO.
- `SYS_DISK_LIST` reads the first sector of every disk. A stick that does not answer makes the caller wait, no longer than S10 says.
- SuperSpeed works without bursts, which is slower than it could be.
- If a reset recovery does not help, the port is not reset as a last resort.
- Time spent waiting for a USB disk does not show in `SYS_PSI`. The same is true for NVMe and AHCI.
- QEMU (TCG) only, not verified on real hardware.

## 15. Amendment 5: P6, files on a USB stick

### 15.1 What there is

A stick has a number from 8 to 11 (S1), and no program can read its files. The FAT32 driver is repaired (DDR-1236). Four names lead to mounted volumes: `/fat`, `/sfs`, `/ext4` and `/persist` (DDR-1213 P4). The kernel can read an MBR, but no GPT.

### 15.2 Decisions

**U1. Names.** `/usb0` to `/usb3`, the same numbers as in the disk list (S2). They work like the other four: for a sovereign thread whose root is the system's root. A process in a view (DDR-1225 P3) does not get them, whatever its view hides. It can be given a view that has its root on a stick.

**U2. At first use.** Nothing looks at a stick's contents when the system starts. The thread whose path first leads to `/usb<n>` looks for the volume and mounts it. So a damaged or hostile stick does nothing by just being there, and a stick that does not answer holds up only the thread that asked. A sleeping lock for each stick makes sure that it is mounted once. The mount then stays until the end of the boot. If there is no volume, the path does not exist (-ENOENT), and the next path tries again.

**U3. Which volume.** In this order, and the first one that the FAT32 driver accepts is taken:

1. the entries of the MBR with type 0x0B or 0x0C;
2. if an entry of the MBR has type 0xEE: the entries of the GPT with the type "basic data", which is what the usual tools give a stick;
3. the whole disk.

The table goes first, because a partitioned stick may still have the boot sector of an older volume in its first bytes. Only the FAT32 driver is asked. A GPT counts only if the header and the list of entries have the right checksum and everything lies on the disk. The second copy of the GPT at the end of the disk is not used.

**U4. Read only.** This is the safe choice: a stick is often somebody's only copy, and without hot plug nobody tells the system before it is pulled out. Every call that would change something gets -EROFS. That is checked where a path is resolved, before the file system sees the call. The device that the driver gets refuses writes as well.

**U5. No programs.** A file on a stick cannot be started or mapped as executable (-EACCES).

**U6. Places in the mount table.** Four more, and stick n always uses place 6 + n. The other mounts use only the first six. So the search for a free place does not change, and no number moves.

**U7. Nobody else waits.** A thread that reads holds the lock of its mount until the stick has answered, in the worst case for 105 s (S10). Two parts of the kernel visit all mounts, one after the other: the thread that writes back changed pages, and `sync`. They pass over a read-only mount, which has nothing to write back.

**U8. Pulled out, or lost (S10).** A read that needs the stick is -EIO at once. What is in the page cache can still be read: whole pages only, so the last part of most files is not (DDR-1190 A3.14). The mount stays.

**U9. Large sticks.** At a mount the FAT32 driver reads the whole FAT to count the free clusters. Only a driver that writes needs the number. For a read-only device it does not do that: a stick of 64 GB would cost 8 MB of reading, and one bad sector in the FAT would make all files unreachable. `struct blk_device` gets a flag for read only.

**U10. What it says.** At the mount, `[usb] /usb<n>: FAT32 start=<sector> sectors=<n> from=<mbr|gpt|disk>`. If there is none, `[usb] /usb<n>: no FAT32 volume`.

### 15.3 Gate `smoke-usbfat`

On the build host, `tools/ci/usb_vol_test.c`, with the sanitizers:

| Arm | What | Required |
|---|---|---|
| T1 | MBR and GPT with one field wrong at a time: signature, each checksum, position, number and size of the entries, an entry that ends past the disk, an empty one, one that ends before it starts | not used; the right one is used |
| T2 | one million tables with random changes, half of them with the checksums made right again | no access outside a buffer, and every volume lies on its disk |

Three boots, with a program that is started by the probe names `usbfat` (Y1 to Y5), `usbfat2` (Y6) and `usbfat3` (Y6 to Y9). Each stick has a list of its files with their sizes and checksums, made by the script that made the image:

| Arm | What | Required |
|---|---|---|
| Y1 | four of QEMU's sticks: (0) MBR, the FAT32 volume in the second entry, and the boot sector of an older volume in the first bytes; (1) GPT, the volume in the third entry, after a Linux partition and a boot partition with FAT32; (2) the whole disk; (3) no FAT32. Names up to 255 characters, some beyond ASCII, directories in directories, files up to 200 KB | the first three: the same names, sizes and sums as in their lists, and `.` and `..` in every directory except the root; the fourth: -ENOENT |
| Y2 | on (0): open for writing, create, truncate, delete, rename, link, change the mode and the owner, rename to and from the system's disk | -EROFS each; opening an existing file for reading with `O_CREAT` works; the images are the same, byte for byte, after the boot |
| Y3 | start a program from a stick, map it as executable, make a mapping executable | -EACCES each; with a copy of the same file on the system's disk all three work |
| Y4 | four programs, all started by the kernel, use a stick for the first time at the same moment | all four read the file; one line from U10, and it comes after the programs have said that all sticks are there |
| Y5 | one of the four enters a view that hides nothing; another one a view with its root on `/usb0`, and starts a child | the first had `/usb0`, gets -ENOENT for it now, and still opens a file under `/fat`; the second and its child see the stick's files as their root and nothing else |
| Y6 | five images: GPT with a wrong header checksum, with a wrong checksum of the entries, an MBR entry that ends past the disk, a volume that is larger than its partition, only zeros | -ENOENT each, and the system goes on |
| Y7 | a scripted stick that stops answering inside a file, while one thread reads that file. The program writes to the system's disk and calls `sync` | `sync` returns within 5 s; the reader gets -EIO in the end |
| Y8 | a stick is pulled out after its first file, 32 KiB, has been read | that file can be read again; another one is -EIO |
| Y9 | a scripted stick with one unreadable sector in the FAT, for clusters that no file uses | all files can be read |

**Corrected while the test was written, and after its first boots.** Each time the test was wrong, not the kernel:

- The program writes to the system's FAT disk, not to `/sfs`. The kernel makes a new file system there in every boot, after at most 20 s.
- Y4 had four threads. Only a sovereign thread has the names, and nothing that a program starts is sovereign (DDR-1213 P4.5). For the same reason the first version of Y5 showed nothing: it looked from a child, which has no `/usb0` in any case, so UF9 would have passed.
- The file of Y8 had 30,000 bytes, and its last part went away with the stick (U8).
- In Y6 the volume that is larger than its partition was not: `mkfs.fat` rounds the size down.

| Mutant | Change | Red on |
|---|---|---|
| UF1 | the whole disk goes before the tables | Y1 (0) |
| UF2 | the checksums of the GPT are not compared | T1, Y6 |
| UF3 | an entry may end past the disk | T1, T2 |
| UF4 | the path check does not refuse writes | Y2 |
| UF5 | programs may be started from a stick | Y3 |
| UF6 | write-back and `sync` do not pass over a read-only mount | Y7 |
| UF7 | sticks are mounted when the system starts | Y4 |
| UF8 | no lock at the first use | Y4 |
| UF9 | a view gets the names | Y5 |
| UF10 | the free clusters are counted | Y9 |
| UF11 | every type of GPT entry is taken | Y1 (1) |
| UF12 | a file on a stick can be mapped as executable | Y3 |

**Not gated:** the device that refuses writes, because no write gets that far.

### 15.4 Limits, in addition to sections 9, 11.4, 12.4, 13.4 and 14.4

- Read only. One volume for each stick, and only FAT32: no FAT12, FAT16, exFAT or NTFS, and no boot partitions of a GPT.
- Small sticks are often FAT16: `mkfs.fat` takes it for every volume below 512 MB. They have no `/usb<n>`.
- Only sovereign threads see the names, like the other mount points.
- Several programs that use the same stick wait for each other. While one waits for a slow answer, the others look again and again, which costs CPU time.
- QEMU (TCG) only, not verified on real hardware.

### 15.5 Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened. The names of U1 extend the four that the operator chose (#45 7600369636) in the same style; this is recorded on #45. What a process may do does not grow: only sovereign threads get the names, they can only read, and nothing runs from there.
