# DDR-1278: a PC with more than 1 GiB of memory

Status: kernel part. The UEFI loader's part is DDR-1279 (the operator merges that one).

## 1. What was wrong

Found on 2027-01-02 with `qemu -m 2048`. No gate had ever started a machine with more than
512 MB. Measured on `735ed30e`:

| Memory | BIOS | UEFI |
|---|---|---|
| 512 MB | starts | starts |
| 1024 MB | starts | not measured |
| 1536, 2048, 3072 MB | **kernel panic** (page fault, CR2 `0x7FFE2345` with 2 GiB) | 2048: **triple fault in the loader** |

1. **The ACPI tables.** Firmware puts them at the top of the memory below 4 GiB. The kernel reads
   them at their physical address, and it maps only the first 1 GiB that way. So it stops at the
   first table, before it finds a disk. Nearly every PC of today is such a machine.
2. **The live page tables are free memory (UEFI, with any amount of memory).** The loader takes the
   pages for its tables as `EfiLoaderData`. The memory map calls that usable, and `pmm_init` puts
   every usable page above 16 MiB into its free lists. Measured with 512 MB: CR3 is `0x1E02A000`,
   the usable range `0x900000` to `0x1EC0E000` contains it. The first program that gets such a page
   writes over the tables that the kernel runs on. With BIOS the tables lie below 16 MiB.
3. **The search for `\_S5_`** looks at up to 15 bytes from the place where it found the name, also
   behind the end of the table. That was harmless as long as the memory behind it was mapped.

## 2. Change

1. `acpi_at(pa, len)` in `kernel/acpi/acpi.c` gives a pointer to firmware memory. Below 1 GiB that
   is the address itself, as before. Above, each page is mapped read-only, without execution, at
   `0xFFFFD90000000000` + physical address (free, see the list in DDR-1244 and the drivers), and
   stays mapped. Two tables that share a page use the same mapping. It refuses address 0, a range
   that wraps round, one of more than 16 MiB, and one that ends above 512 GiB (one entry of the top
   level).
2. Every table goes through `table_at(pa)`: first its header, then, if its length is at least a
   header's, all of it. A table that cannot be read is passed over. So is a root table: then the
   kernel says so and goes on without ACPI, as it does without an RSDP.
3. The RSDP from the loader goes through `acpi_at` too.
4. The DSDT's address is taken from the FADT's 64-bit field when the 32-bit one is 0.
5. The bytes behind `_S5_` are copied into 16 bytes of zeros first, as far as the table goes.
6. `pmm_init` walks the page tables that CR3 points to and leaves their pages out. There are 7 with
   the loader of today; more than 32 stop the boot with a message.

Two lines at boot, for the gates: `[acpi] high=<0|1> pages=<n>` (was a table above 1 GiB, and how
many pages were mapped), and `[pmm] boot tables n=<n> free=<n>`, where `free` counts how many of them
a search through the free lists finds.

## 3. Not changed

**The kernel still uses only the first 1 GiB of memory.** The memory manager ends there
(`PMM_MAX_PHYS`, ADR-005), because it writes to each page at its physical address. A machine with
8 GiB starts and works with 1 GiB. To use more, the kernel has to extend its map and the tables that
count references. That is a feature of its own; the operator is asked on #45.

## 4. Gate `smoke-highmem`

Two boots with BIOS and two processors: 2048 MB, and 6144 MB (memory above 4 GiB as well). Each wants
`[acpi] high=1 `, `ACPI: FADT ok, S5 found`, `PCIe: ECAM`, `[pmm] boot tables n=` with `free=0 `, and the
shell's prompt. `smoke-uefi` wants `[pmm] boot tables n=7 free=0 ` in addition.

On the code before the change the first boot is red (panic), and so is the second.

| Mutant | Change | Red on |
|---|---|---|
| HI1 | `acpi_at` always gives the address itself | `smoke-highmem`, `high=1` (panic) |
| HI2 | only the first page of a range is mapped | `smoke-highmem`, `FADT ok` (panic in the DSDT) |
| HI3 | `pmm_init` does not leave the tables out | `smoke-uefi`, `free=7` |

Not gated: a damaged length or address in a table, a DSDT with only the 64-bit address, `_S5_` at the
very end of a table. QEMU's firmware makes none of these.

## 5. Later branches

`c45-power` (the FACS, which the kernel writes) and `c45-battery` (`acpi_dsdt`, `acpi_table`, the
interpreter's refusal of tables above 1 GiB) must use `acpi_at` when this is merged up.

QEMU only, not verified on real hardware.
