/* aarch64 link script (ADR-034). QEMU virt RAM starts at 0x40000000, with
 * the device tree there. QEMU pads that to 1 MiB and leaves it out if there is no room below the kernel, so the
 * kernel starts 2 MiB on. `-kernel`
 * with an ELF honours these addresses and the entry point. */
ENTRY(_start)

SECTIONS
{
    . = 0x40200000;

    /* Whole pages: the tables in mmu.c give each part its own rights. */
    .text : {
        __text_start = .;
        KEEP(*(.text.boot))     /* _start must be first — it is the entry */
        KEEP(*(.text.vectors))
        *(.text .text.*)
        . = ALIGN(4096);
        __text_end = .;
    }

    .rodata : ALIGN(4096)  { *(.rodata .rodata.*) . = ALIGN(4096); __rodata_end = .; }
    .data   : ALIGN(4096)  { *(.data .data.*) }

    /* The boot stack lives INSIDE .bss deliberately. Reserving it in the outer
     * scope let the 64 KiB land in file-backed space, so the ELF was 67 KiB for
     * ~1.5 KiB of code. .bss is NOBITS, so here it costs nothing on disk and
     * boot.S still zeroes it. SP must be 16-byte aligned on AArch64 (PCS), so
     * __stack_top is aligned explicitly rather than assumed. */
    .bss : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __stack_bottom = .;
        . += 0x10000;
        . = ALIGN(16);
        __stack_top = .;
        __bss_end = .;
    }

    __kernel_end = .;

    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
