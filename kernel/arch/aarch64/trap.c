/* kernel/arch/aarch64/trap.c: the ways into the kernel, the interrupt controller (GICv2) and the
 * timer (DDR-1260 P3 5.3, P4 6.2). What both ports do afterwards is in kernel/arch/port/trap.c. */
#include "arch_ops.h"
#include "arch_port.h"
#include "irq.h"
#include "percpu.h"
#include "port.h"
#include "sched.h"
#include "signal.h"
#include "trap.h"
#include "uaccess.h"

#define GICD(off)  (*(volatile uint32_t *)(0x08000000ul + (off)))
#define GICC(off)  (*(volatile uint32_t *)(0x08010000ul + (off)))
#define TIMER_IRQ  27u                                    /* the virtual timer, one per processor */

extern char arm_vectors[];
static uint64_t g_period;

static void timer_next(void) {
    uint64_t next;
    __asm__ volatile("mrs %0, cntv_cval_el0" : "=r"(next));
    __asm__ volatile("msr cntv_cval_el0, %0; isb" :: "r"(next + g_period));
}

static void irq(void) {
    uint32_t who = GICC(0x0C), n = who & 0x3FF;           /* IAR */
    if (n >= 1020)
        return;                                           /* none was waiting any more */
    if (n == TIMER_IRQ) {
        timer_next();
        GICC(0x10) = who;                                 /* EOIR first: the tick may switch away */
        port_tick();
        return;
    }
    port_irq(n);
    GICC(0x10) = who;
}

/* The syndrome says which kind of fault it was. A missing mark is set here (mmu.c). */
#define WRITE(esr) (((esr) >> 26 & 0x3F) != 0x20 && ((esr) >> 26 & 0x3F) != 0x21 && ((esr) & 0x40))
static int look(uint64_t esr, uint64_t far) {
    unsigned why = (unsigned)esr & 0x3C;                  /* without the level */
    if ((why == 0x08 || (why == 0x0C && WRITE(esr))) && mmu_note(far, WRITE(esr)))
        return PF_AGAIN;
    return why == 0x04 ? PF_ABSENT : why == 0x0C ? PF_RIGHT : PF_OTHER;
}

/* A trap taken in the kernel. */
void arm_trap(struct regs *f, unsigned kind);
void arm_trap(struct regs *f, unsigned kind) {
    if (kind == 5) {                                      /* interrupt, from the kernel */
        irq();
        return;
    }
    uint64_t esr, far;
    __asm__ volatile("mrs %0, esr_el1; mrs %1, far_el1" : "=r"(esr), "=r"(far));
    unsigned ec = (unsigned)(esr >> 26) & 0x3F;
    int what = PF_OTHER;
    if (kind == 4 && (ec == 0x25 || ec == 0x21)) {        /* data, instruction */
        what = look(esr, far);
        if (what == PF_AGAIN)
            return;
    }
    if (kind == 4 && f->pc >= (uint64_t)(uintptr_t)uaccess_copy_insn &&
        f->pc < (uint64_t)(uintptr_t)uaccess_copy_insn_end) {
        f->pc = (uint64_t)(uintptr_t)uaccess_copy_fault;  /* a wrong address of a program: -EFAULT */
        return;
    }
    if (kind == 4 && port_expected(f, far, ec == 0x21, what))
        return;
    port_die(esr, f->pc, far, f->sp);
}

/* A trap taken in a program. Interrupts are off and stay off, as on x86-64. */
void arm_user_trap(struct regs *r, unsigned kind);
void arm_user_trap(struct regs *r, unsigned kind) {
    r->err_code = 0;
    if (kind == 9) {
        irq();
        signal_deliver(r);
        return;
    }
    uint64_t esr, far;                                    /* read before anything can wait */
    __asm__ volatile("mrs %0, esr_el1; mrs %1, far_el1" : "=r"(esr), "=r"(far));
    unsigned ec = (unsigned)(esr >> 26) & 0x3F;
    if (kind == 8 && ec == 0x15) {
        r->x[0] = (uint64_t)port_system_call(r, r->x[8], r->x);
        port_signals(r);
        return;
    }
    if (kind == 8 && (ec == 0x24 || ec == 0x20) && far >> 47 == 0 &&
        port_user_fault(far, look(esr, far), WRITE(esr)))
        return;
    port_ended(esr, r->pc, far, r->sp);
}

void pic_unmask(unsigned n) {
    if (n >= 32)
        *(volatile uint8_t *)(0x08000800ul + n) = 1;   /* ITARGETSR: to processor 0 */
    GICD(0x100 + 4 * (n / 32)) = 1u << (n % 32);   /* ISENABLER */
}

void trap_init(void) {
    __asm__ volatile("msr vbar_el1, %0; isb" :: "r"(arm_vectors));
    GICD(0x000) = 1;                                      /* on */
    GICC(0x004) = 0xFF;                                   /* let every priority through */
    GICC(0x000) = 1;
}

uint64_t timer_rate(void) {
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq < 100000)
        port_stop("the timer does not say how fast it is");
    return freq;
}

void timer_start(void) {
    uint64_t now;
    g_period = timer_rate() / 100;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(now));
    __asm__ volatile("msr cntv_cval_el0, %0; msr cntv_ctl_el0, %1; isb" :: "r"(now + g_period), "r"(1ul));
    pic_unmask(TIMER_IRQ);
}
