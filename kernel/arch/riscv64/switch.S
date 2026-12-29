/* kernel/arch/riscv64/switch.S: thread switch, program start, floating point and the copy between
 * the kernel and a program (DDR-1260 P6). */
    .option arch, +f, +d

    .text

    /* void context_switch(uint64_t *save_sp, uint64_t load_sp). arch_thread.h builds the first frame. */
    .globl  context_switch
context_switch:
    addi    sp, sp, -112
    .irp    n, 0,1,2,3,4,5,6,7,8,9,10,11
    sd      s\n, 8*\n(sp)
    .endr
    sd      ra, 96(sp)
    csrr    t0, sstatus
    andi    t0, t0, 2
    sd      t0, 104(sp)
    sd      sp, 0(a0)
    mv      sp, a1
    .irp    n, 0,1,2,3,4,5,6,7,8,9,10,11
    ld      s\n, 8*\n(sp)
    .endr
    ld      ra, 96(sp)
    ld      t0, 104(sp)
    addi    sp, sp, 112
    csrci   sstatus, 2
    csrs    sstatus, t0
    ret

    /* void enter_user_mode(uint64_t pc, uint64_t sp, uint64_t arg) */
    .globl  enter_user_mode
enter_user_mode:
    csrci   sstatus, 2
    csrw    sepc, a0
    mv      s0, a1
    mv      s1, a2
    li      t0, 0x40100                          /* SUM, SPP */
    csrc    sstatus, t0
    call    rv_first_tls
    mv      tp, a0
    mv      sp, s0
    mv      a0, s1
    .irp    n, 1,3,5,6,7,8,9,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    li      x\n, 0
    .endr
    sret

    /* void arch_fp_save(void *area), void arch_fp_load(const void *area) */
    .globl  arch_fp_save
arch_fp_save:
    .irp    n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fsd     f\n, 8*\n(a0)
    .endr
    frcsr   t0
    sd      t0, 256(a0)
    ret

    .globl  arch_fp_load
arch_fp_load:
    .irp    n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fld     f\n, 8*\n(a0)
    .endr
    ld      t0, 256(a0)
    fscsr   t0
    ret

    /* long uaccess_copy(void *dst, const void *src, uint64_t n): 0 or -EFAULT.
     *
     * Exactly one side is a program's address (512 GiB to 128 TiB; the kernel's memory is far
     * below), and uaccess.h has opened the programs' memory. */
    .globl  uaccess_copy
    .globl  uaccess_copy_insn
    .globl  uaccess_copy_insn_end
    .globl  uaccess_copy_fault
uaccess_copy:
    li      t0, 0x8000000000
    li      t1, 0x7F8000000000
    sub     t2, a0, t0
    sltu    t2, t2, t1                           /* the destination is a program's */
    sub     t3, a1, t0
    sltu    t3, t3, t1
    beq     t2, t3, uaccess_copy_fault           /* both or none */
    or      t0, a0, a1
    andi    t0, t0, 7
    li      t1, 8
uaccess_copy_insn:
    bnez    t0, 2f
1:  bltu    a2, t1, 2f
    ld      t2, 0(a1)
    sd      t2, 0(a0)
    addi    a0, a0, 8
    addi    a1, a1, 8
    addi    a2, a2, -8
    j       1b
2:  beqz    a2, 3f
    lbu     t2, 0(a1)
    sb      t2, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, 1
    addi    a2, a2, -1
    j       2b
uaccess_copy_insn_end:
3:  li      a0, 0
    ret
uaccess_copy_fault:
    li      a0, -14                              /* -EFAULT */
    ret
