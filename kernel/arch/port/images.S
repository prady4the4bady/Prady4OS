/* kernel/arch/port/images.S: programs inside the kernel image (DDR-1260 P4). */
    .section .rodata.images, "a"
    .balign 16
    .globl  porttest_elf, porttest_elf_end
porttest_elf:
    .incbin PORTTEST_ELF
porttest_elf_end:

    /* The shell comes from the disk, and there is nothing to install. Empty, so that both are refused. */
    .balign 16
    .irp    n, prism_elf, inst_efi, inst_stage1, inst_stage2
    .globl  \n, \n\()_end
\n:
\n\()_end:
    .endr
