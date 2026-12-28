/* kernel/arch/aarch64/images.S: programs inside the kernel image (DDR-1260 P4). */
    .section .rodata.images, "a"
    .balign 16
    .globl  porttest_elf, porttest_elf_end
porttest_elf:
    .incbin "build/aarch64/porttest.elf"
porttest_elf_end:

    /* Not there yet, and empty: a start of the shell or an installation is refused. P5. */
    .balign 16
    .irp    n, prism_elf, inst_efi, inst_stage1, inst_stage2
    .globl  \n, \n\()_end
\n:
\n\()_end:
    .endr
