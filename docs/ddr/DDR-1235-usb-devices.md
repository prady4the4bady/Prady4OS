# DDR-1235: USB: checked descriptors, several devices, mouse, hubs, storage (C4.1)

**Status:** design. P1 is specified in full. P2 to P6 fix the order and the decisions; each gets an amendment before its code.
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

## 7. P2 to P6, in outline

**P2, device table.**
- Up to 16 devices. Each has its own contexts and rings; memory is taken only for a device that is there.
- Every root port is tried in turn. A device that fails is given up with one line and its slot is disabled. Its memory is given back only after the controller confirms that. If the controller does not confirm it, the memory is kept: the controller could still write to it.
- Requests are matched to events by slot, endpoint and TRB address, under one lock.
- One MSI-X interrupt to the boot CPU (vector 51 is free). Only that CPU takes events off the ring, as now, because `ps2kbd_feed` is safe on that CPU only. The clock tick stays as the fallback for a controller without MSI-X.
- Limits in time, by `ktime_mono_ns`: 1 s for a request, 5 s for one device, 15 s for the whole scan.
- STALL: Reset Endpoint and Set TR Dequeue Pointer. Time-out: Stop Endpoint first.
- The packet size of endpoint 0 is read from the first 8 bytes and set with Evaluate Context.
- Gate: several scripted devices in one boot, among them one that stalls and one that never answers, in front of a good keyboard.

**P3, mouse.** Boot protocol: buttons and two movements, and the wheel when a fourth byte comes. The pointer state moves out of `virtio_input.c` into one place that both drivers feed.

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
