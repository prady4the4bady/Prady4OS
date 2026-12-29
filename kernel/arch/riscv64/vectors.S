/* kernel/arch/riscv64/vectors.S: the one way into the kernel and the way back (DDR-1260 P6, 8.3).
 *
 * sscratch always holds this processor's struct percpu, so nothing depends on where the trap came
 * from. The first two registers go through percpu->u_rsp and u_rip (56 and 64), which only the
 * x86-64 entry uses otherwise. Interrupts are off from the trap until the C code allows them. */

#define FRAME 304                                /* struct regs, arch_regs.h */
#define SPP   0x100
#define SUM   0x40000

    .section .text.vectors, "ax"
    .balign 4
    .globl  rv_vector
rv_vector:
    csrrw   sp, sscratch, sp                     /* sp: percpu, sscratch: the stack before */
    sd      t0, 56(sp)
    csrr    t0, sstatus
    andi    t0, t0, SPP
    bnez    t0, 1f
    ld      t0, 16(sp)                           /* percpu->kstack_top */
    j       2f
1:  csrr    t0, sscratch
2:  addi    t0, t0, -FRAME
    sd      t1, 6*8(t0)
    csrr    t1, sscratch
    sd      t1, 2*8(t0)
    ld      t1, 56(sp)
    sd      t1, 5*8(t0)
    csrw    sscratch, sp
    sd      zero, 0(t0)
    .irp    n, 1,3,4,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    sd      x\n, 8*\n(t0)
    .endr
    csrr    t1, sepc
    sd      t1, 256(t0)
    csrr    t2, sstatus
    sd      t2, 264(t0)
    li      t1, SUM                              /* whatever was open is closed */
    csrc    sstatus, t1
    ld      t3, 8(sp)                            /* percpu->current */
    mv      sp, t0
    mv      a0, sp
    andi    t2, t2, SPP
    beqz    t2, from_program

    call    rv_trap
    ld      t1, 256(sp)
    ld      t2, 264(sp)
    csrw    sepc, t1
    csrw    sstatus, t2
    .irp    n, 1,3,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld      x\n, 8*\n(sp)
    .endr
    ld      sp, 2*8(sp)
    sret

from_program:
    mv      tp, t3                               /* the program's own is in the frame */
    li      s0, 0                                /* a backtrace ends here */
    li      ra, 0
    call    rv_user_trap
    mv      a0, sp

    /* void signal_sigreturn(struct regs *): on with the program from these registers. The next
     * trap starts at the top of the kernel stack again, whatever is on it now. */
    .globl  signal_sigreturn
signal_sigreturn:
    csrci   sstatus, 2
    ld      t1, 256(a0)
    csrw    sepc, t1
    li      t1, SPP | SUM
    csrc    sstatus, t1                          /* to a program; there, interrupts are always on */
    .irp    n, 1,2,3,4,5,6,7,8,9,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld      x\n, 8*\n(a0)
    .endr
    ld      a0, 10*8(a0)
    sret
