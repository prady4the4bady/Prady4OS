# DDR-1279: the UEFI loader on a PC with more than 1 GiB of memory

Status: proposed. **This changes a boot loader, so the operator decides and merges** (stop list in
7302991087). It changes neither the choice of the KASLR slot nor where the kernel runs.

## 1. What is wrong

Measured on 2027-01-02 with OVMF and `-m 2048`: the loader prints `[uefi] handoff`, then the
machine resets (triple fault after a page fault at `0x7E0251F7`, the address of the loader's own
next instruction). With 512 MB it starts. Nearly every PC of today has more than 1 GiB, and with
UEFI firmware PRADYOS starts through this loader. So it does not start on them.

1. Firmware loads the loader at the top of the memory below 4 GiB. Its last act is to load its own
   page tables and jump to the kernel. Those tables map the first 1 GiB and the kernel's window.
   The instruction after the one that loads them lies above 1 GiB, and nothing maps it.
2. The pages for the tables come from the top of the memory too (`AllocateAnyPages`). The kernel
   reads and changes its tables at their physical address, so they have to lie below 1 GiB.

## 2. Change (`boot/uefi/loader.c`)

1. `alloc_page_zeroed` asks for a page below 1 GiB (`AllocateMaxAddress`, which the loader already
   uses for the copy of the kernel).
2. The last two instructions, `mov cr3` and the jump to the kernel, are copied into one more page
   below 1 GiB, of the type for loader code, and the loader jumps there. That page is mapped at the
   same address before and after the switch.

The BIOS path (`boot/stage2/stage2.asm`) needs nothing: all of it lies below 1 MiB.

## 3. Gate `smoke-uefi-highmem`

UEFI, 2048 MB, two processors: `[uefi] handoff`, `[acpi] high=1 `, `ACPI: FADT ok, S5 found`,
`[pmm] boot tables n=7 free=0 .`, and the shell's prompt. Red on the code before the change.

| Mutant | Change | Red on |
|---|---|---|
| UH1 | the switch is made from the loader's own page, as before | no line of the kernel after `[uefi] handoff` |
| UH2 | the tables' pages may lie anywhere, as before | no `[pmm]` line: the kernel cannot read its tables |

## 4. Limits

- A firmware that runs with five levels of page tables: the loader does not switch that off. Not
  tested; OVMF uses four here.
- An RSDP above 4 GiB is refused, as before.
- The kernel uses the first 1 GiB only (DDR-1278 section 3).

QEMU and OVMF only, not verified on real hardware.
