/* user/vmguest.ld - the guest of smoke-vmm: one segment at 1 MiB, where it is
 * mapped one to one (DDR-1249 section 8.1). */
ENTRY(_start)
PHDRS { all PT_LOAD FLAGS(7); }
SECTIONS {
    . = 0x100000;
    .text : { *(.text*) *(.rodata*) } :all
    .data : { *(.data*) } :all
    .bss : { *(.bss*) *(COMMON) } :all
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}
