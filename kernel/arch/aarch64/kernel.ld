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
        __kimg_lo = .;
        KEEP(*(.text.boot))     /* _start must be first — it is the entry */
        KEEP(*(.text.vectors))
        *(.text .text.*)
        . = ALIGN(4096);
        __text_end = .;
    }

    .rodata : ALIGN(4096)  { *(.rodata .rodata.*) . = ALIGN(4096); __rodata_end = .; }
    .data   : ALIGN(4096)  { *(.data .data.*) . = ALIGN(16); __data_end = .; }

    /* The boot stack is in .bss, so it takes no room in the file; boot.S zeroes it. It becomes the
     * idle thread's stack, so it has the size every kernel stack has (STACK_SIZE in sched.c). */
    .bss : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        kernel_stack = .;
        . += 16384;
        __stack_top = .;
        __bss_end = .;
    }

    __kernel_end = .;

    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
