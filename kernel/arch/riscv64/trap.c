/* kernel/arch/riscv64/trap.c: traps, the interrupt controller (PLIC) and the timer (DDR-1260 P6, 8.3).
 * What both ports do afterwards is in kernel/arch/port/trap.c. */
#include "arch_ops.h"
#include "arch_port.h"
#include "irq.h"
#include "port.h"
#include "sched.h"
#include "signal.h"
#include "trap.h"
#include "uaccess.h"

#define PLIC(off)  (*(volatile uint32_t *)(0x0C000000ul + (off)))
#define CLAIM      PLIC(0x201004)                         /* processor 0, supervisor */
#define SOFT       (1ull << 63)                           /* scause: an interrupt */

extern char rv_vector[];
static uint64_t g_period, g_next;

static void timer_next(void) {
    g_next += g_period;
    (void)rv_firmware(0x54494D45, 0, g_next, 0);
}

static void irq(uint64_t why) {
    if (why == (SOFT | 5)) {
        timer_next();                                     /* first: the tick may switch away */
        port_tick();
        return;
    }
    if (why != (SOFT | 9))
        port_stop("an interrupt of an unknown kind");
    uint32_t n = CLAIM;
    if (!n)
        return;                                           /* none was waiting any more */
    port_irq(n);
    CLAIM = n;                                            /* done with it */
}

static int page_fault(uint64_t why) { return why == 12 || why == 13 || why == 15; }
static int look(uint64_t why, uint64_t addr, int program, uint64_t status) {
    if (!page_fault(why))
        return PF_OTHER;
    return mmu_look(addr, why == 12 ? LOOK_RUN : why == 15 ? LOOK_WRITE : LOOK_READ, program, (status >> 18 & 1) != 0);
}

/* A trap taken in the kernel. */
void rv_trap(struct regs *f);
void rv_trap(struct regs *f) {
    uint64_t why, addr;
    __asm__ volatile("csrr %0, scause; csrr %1, stval" : "=r"(why), "=r"(addr));
    if (why & SOFT) {
        irq(why);
        return;
    }
    int what = look(why, addr, 0, f->status);
    if (what == PF_AGAIN)
        return;
    if (page_fault(why) && f->pc >= (uint64_t)(uintptr_t)uaccess_copy_insn &&
        f->pc < (uint64_t)(uintptr_t)uaccess_copy_insn_end) {
        f->pc = (uint64_t)(uintptr_t)uaccess_copy_fault;  /* a wrong address of a program: -EFAULT */
        return;
    }
    if (page_fault(why) && port_expected(f, addr, why == 12, what))
        return;
    port_die(why, f->pc, addr, f->x[2]);
}

/* A trap taken in a program. Interrupts are off and stay off, as on x86-64. */
void rv_user_trap(struct regs *r);
void rv_user_trap(struct regs *r) {
    uint64_t why, addr;                                   /* read before anything can wait */
    __asm__ volatile("csrr %0, scause; csrr %1, stval" : "=r"(why), "=r"(addr));
    r->err_code = 0;
    if (why & SOFT) {
        irq(why);
        signal_deliver(r);
        return;
    }
    if (why == 8) {
        r->pc += 4;
        r->x[10] = (uint64_t)port_system_call(r, r->x[17], &r->x[10]);
        port_signals(r);
        return;
    }
    if (page_fault(why) && addr >> 47 == 0 && port_user_fault(addr, look(why, addr, 1, 0), why == 15))
        return;
    port_ended(why, r->pc, addr, r->x[2]);
}

void pic_unmask(unsigned n) {
    PLIC(4 * n) = 1;                                      /* its priority */
    PLIC(0x2080 + 4 * (n / 32)) |= 1u << (n % 32);
}

void trap_init(void) {
    __asm__ volatile("csrw stvec, %0; csrw sie, zero" :: "r"(rv_vector));
}

uint64_t timer_rate(void) {
    if (g_counter_rate < 100000)
        port_stop("the device tree does not say how fast the counter is");
    return g_counter_rate;
}

void timer_start(void) {
    uint32_t lo, hi;
    PLIC(0x201000) = 0;                                   /* let every priority through */
    g_period = timer_rate() / 100;
    arch_cycles_ordered(lo, hi);
    g_next = (uint64_t)hi << 32 | lo;
    timer_next();
    __asm__ volatile("csrw sie, %0" :: "r"(1ul << 5 | 1ul << 9));   /* the timer, the PLIC */
}
