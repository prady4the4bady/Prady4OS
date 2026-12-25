# DDR-1235: USB: checked descriptors, several devices, mouse, hubs, storage (C4.1)

**Status:** design. P1 to P3 are specified in full (sections 6, 11 and 12). P4 to P6 fix the order and the decisions; each gets an amendment before its code.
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

**P4, hubs.** USB 2.0 hubs, 5 levels, at most 15 ports each (the limit of the route string). Port power, reset and speed through class requests. The transaction translator fields are set for slow devices behind a high-speed hub.

**P5, mass storage.** Bulk-only transport with the SCSI command set, unit 0, sectors of 512 bytes. Every status block is checked (signature, tag, remainder). A failed command goes through the reset recovery of the standard, and then gives an I/O error, not a hang. A flush reaches the stick as SYNCHRONIZE CACHE. USB disks are added after the scan of the PCI bus and carry a removable flag. The boot chooses its disks by position (`main.c`), and that must not change because a stick is plugged in.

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
