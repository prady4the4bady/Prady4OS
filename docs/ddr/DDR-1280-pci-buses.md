# DDR-1280: every PCI bus, and machines without the MCFG table

Status: design, 2027-01-02. For C10.1 (v1 ISO). Emulators only, not verified on real hardware.

## 1. What was found

The live ISO was started on machines shaped like the ones it is meant for. Two cases found no device at all.

| Machine | What the kernel said | Result |
|---|---|---|
| QEMU `pc` with an AHCI disk (the shape of VirtualBox's default machine, chipset PIIX3) | `PCIe: no MCFG table (need a PCIe machine, e.g. QEMU q35)` | no PCI device; `install` offers only the three RAM disks |
| QEMU `q35`, NVMe disk in a PCI Express slot | `PCIe: 8 devices enumerated`, all on bus 0 | the disk does not exist for the kernel |

**Why.** `pcie_init` (ADR-013) reads configuration space only through the window that the ACPI table MCFG names, and it
scans only bus 0. ADR-013 wrote both down as "a later extension". In a PC, M.2 disks, graphics cards and most network
cards stand behind a bridge (a PCI Express root port), so on bus 1 or above. No gate noticed, because every gate puts
its devices on bus 0 of a `q35`; `smoke-chipset` boots `pc` too, but only waits for the kernel's first lines.

The checklist needs this for C10.1 ("VirtualBox install-and-boot gate"). It changes nothing in the boot loaders, in
KASLR or in what a program may do.

## 2. Design

**2.1 Two ways to configuration space.** `pcie_read32` and `pcie_write32` keep their form.

- *Window* (as today): MCFG's entry for segment 0. The entry must be whole (the table's length covers it), its address
  not 0, and the first bus not above the last. Each bus is mapped (1 MiB, uncached) when the scan reaches it, not
  before.
- *Ports* `0xCF8`/`0xCFC` (PCI configuration mechanism 1), x86 only, when there is no usable window, or when the window
  answers `0xFFFFFFFF` for the host bridge at 0:0.0 and the ports do not. They reach 256 bytes per function. An
  offset of 0x100 or above reads as `0xFFFFFFFF`, and a write there is dropped. Address and data are two accesses, so a
  spinlock with interrupts off holds them together.

With the ports the line is `PCIe: no MCFG table, using ports 0xCF8/0xCFC`. It starts as before, so `smoke-uefi`, which
forbids it, still does.

**2.2 The scan.** The firmware has numbered the buses; the kernel reads the numbers and never assigns any. A set of 256
bits holds the buses to scan, and at first only the first bus is in it. The kernel goes through the numbers once, from the
first to the last. For a bridge (header type 1) on the bus being scanned, the secondary bus number (offset 0x19) goes into
the set if it is above this bus and not above the last one. So the scan ends whatever a device claims, needs no
recursion, and no bus is scanned twice.

A bridge without a usable number prints `PCIe: bridge at <bus>:<dev>.<fn> has no bus behind it`. That is normal for an
empty slot on some firmware and not an error.

**2.3 The way through a bridge.** For each bridge whose bus is scanned, memory decoding and bus mastering are switched on
in its command register. Without the first, a device's registers behind it do not answer; without the second, its DMA is
lost. Most firmware has done both. The bridge's windows stay as the firmware set them.

**2.4 Room.** The table grows from 64 to 128 functions. When it is full, one line says so, once.

**2.5 Sleep (DDR-1243).** `pcie_restore` writes the devices back in the order of the table. Buses are scanned in
ascending order, so a bridge always stands before the devices behind it. New: a link behind a root port needs time after
a wake. Before a device on a bus above the first is written, its identification is awaited, at most one second for all
together. A device that does not answer is left alone; its driver reports the failure as it does today for a dead device.
When the window is not used, the chipset registers of the Q35 are not there either, and the code already skips them.

**2.6 The ACPI interpreter (DDR-1244).** `aml_os_pci` maps the window by its physical address. Without a window it uses
the ports through a new `pcie_cfg(bus, dev, fn, at, n, &v, write)`, for 1, 2 and 4 bytes inside one 32-bit register.

**2.7 Size.** `pcie.c` is compiled like `main.c` (`KREL`, DDR-1239 A3), so its strings need no entries in the relocation
table, where about 300 bytes are left.

## 3. Gate `smoke-pci`

Two boots. `boot_test.sh` gets `QEMU_PCI` for further devices.

**Boot 1**, `q35`, four processors, probe `susdisk` (DDR-1243): four root ports. The first is empty; behind the others
stand an NVMe disk, an e1000e network card, and a PCI Express to PCI bridge with a SATA controller and its disk.

**Boot 2**, `pc` (i440FX and PIIX3, no MCFG): a SATA controller with a disk on bus 0, a random-number device behind two
PCI bridges.

| Arm | Wants | Shows |
|---|---|---|
| B1 | `2:0.0`, `registered nvme0`, `PRADYOS_NVME_RW_OK`, `PRADYOS_NVME_IRQ_OK`, `[e1000e] RX OK` | disk and card on buses 2 and 3: registers, DMA and interrupts through a bridge; the scan goes on behind the empty bus 1 |
| B2 | `5:3.0`, `[ahci] port disk, sectors=16384`, `[ahci] flush rc=0` | bridges behind bridges, legacy slot |
| B3 | `SUS_D1`, `SUS_D2`, `SUS_D3` with `slept=5`, no error, no wrong byte | the three keep working over five sleeps: order of 2.5 |
| B4 | `using ports 0xCF8/0xCFC`, `[ahci] port disk`, the network up | the ports in place of the window |
| B5 | `2:4.0`, `[rng] virtio-rng ready`, `[rng] source=virtio` | buses above 0 through the ports |

Before this change all five are red: no such device exists.

## 4. Mutants

| Name | Change | Red on |
|---|---|---|
| PB1 | the secondary bus is never added | B1 |
| PB2 | only bridges on the first bus are followed | B2 |
| PB3 | the scan stops at a bus without devices | B1 |
| PB4 | no ports: give up without MCFG | B4 |
| PB5 | ports: the bus number is left out of the address | B5 |
| PB6 | `pcie_restore` writes the table backwards, bridges last | B3 |

## 5. Not gated, and limits

- The bits of 2.3: the firmware of QEMU sets them, and QEMU does not need bus mastering on the bridge.
- The wait of 2.5: QEMU's links are up at once.
- Segments other than 0, several root buses that only ACPI names (servers), CardBus bridges, and bridges that the
  firmware left without numbers are not scanned. Nothing is assigned for a card put in later (no hot plug).
- VirtualBox itself does not run in this container or in CI. What is gated is the same chipset in QEMU.
- The network card that VirtualBox offers by default (82540EM) has no driver. That is a matter of its own.
