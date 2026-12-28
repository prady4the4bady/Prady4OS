/* kernel/arch/x86_64/arch_regs.h: the registers of an interrupted program (DDR-1260 P4).
 *
 * Layout MUST match the push order in arch/x86_64/isr.asm exactly (isr_dispatch
 * receives a pointer to one of these). Shared by the IDT dispatcher and the
 * signal machinery (which snapshots/restores a frame for sigreturn). The
 * byte offsets are also hard-coded in signal_sigreturn (usermode.asm).
 */
#pragma once
#include <stdint.h>

struct regs {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;   /* off 0..56   */
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;       /* off 64..112 */
    uint64_t vector, err_code;                        /* off 120,128 */
    uint64_t rip, cs, rflags, rsp, ss;                /* off 136..168 */
};
_Static_assert(sizeof(struct regs) == 176, "struct regs must be 22*8 bytes");

/* What fork keeps of its caller: a call keeps the callee-saved registers only. */
struct usnap {
    uint64_t rsp, rip, rflags, rbx, rbp, r12, r13, r14, r15;
};

#define REG_RET(r)        ((r)->rax)
#define REG_PC(r)         ((r)->rip)
#define REG_SP(r)         ((r)->rsp)
#define REG_ARG0(r)       ((r)->rdi)
#define REG_ARG1(r)       ((r)->rsi)
#define REG_ARG2(r)       ((r)->rdx)

/* SA_RESTART: run the call instruction (0F 05) again. The number was in rax. */
#define ARCH_RESTART(r)   ((r)->rax = (r)->vector, (r)->rip -= 2)
#define ARCH_RED_ZONE     128
#define ARCH_SIG_SP(sp)   ((sp) - 8)    /* a handler's entry must look like a CALL: rsp % 16 == 8 */
#define ARCH_SIG_ENTRY(r) ((void)0)
