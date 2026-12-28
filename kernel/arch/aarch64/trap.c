/* kernel/arch/aarch64/trap.c: faults, system calls, the interrupt controller (GICv2) and the timer
 * (DDR-1260 P3 5.3, P4 6.2). */
#include "arch_ops.h"
#include "arch_port.h"
#include "console.h"
#include "irq.h"
#include "mm.h"
#include "percpu.h"
#include "regs.h"
#include "sched.h"
#include "signal.h"
#include "swap.h"
#include "syscall.h"
#include "uaccess.h"
#include "vdso_page.h"
#include "vmm.h"
#include "vmm_cow.h"

#define GICD(off)  (*(volatile uint32_t *)(0x08000000ul + (off)))
#define GICC(off)  (*(volatile uint32_t *)(0x08010000ul + (off)))
#define TIMER_IRQ  27u                                    /* the virtual timer, one per processor */
#define IRQS       128u

extern char arm_vectors[];
struct arm_expect g_expect;
volatile uint64_t g_ticks;
static void (*g_handler[IRQS])(void);
static uint64_t g_count[IRQS];
static uint64_t g_period;

void arm_stop(const char *why) {
    kputs("[arm] STOP: ");
    kputs(why);
    kputs("\r\n");
    for (;;)
        arch_stop();
}

static void timer_next(void) {
    uint64_t next;
    __asm__ volatile("mrs %0, cntv_cval_el0" : "=r"(next));
    __asm__ volatile("msr cntv_cval_el0, %0; isb" :: "r"(next + g_period));
}

/* What the shared code wants a hundred times a second; timer_tick in kernel/idt.c has the rest,
 * which is for devices that are not here. May switch to another thread. */
static void timer_tick(void) {
    __atomic_add_fetch(&g_ticks, 1, __ATOMIC_RELAXED);
    if (vdso_data) {
        vdso_data->seq++;
        vdso_data->wall_time_ns += 10000000ull;
        vdso_data->seq++;
        vdso_time_update();
    }
    sched_tick();
}

static void irq(void) {
    uint32_t who = GICC(0x0C), n = who & 0x3FF;           /* IAR */
    if (n >= 1020)
        return;                                           /* none was waiting any more */
    if (n == TIMER_IRQ) {
        timer_next();
        GICC(0x10) = who;                                 /* EOIR first: the tick may switch away */
        timer_tick();
        return;
    }
    if (n < IRQS && g_handler[n]) {
        g_count[n]++;
        g_handler[n]();
    } else {
        arm_stop("an interrupt without a handler");
    }
    GICC(0x10) = who;
}

static void die(const struct regs *f, unsigned kind, uint64_t esr, uint64_t far) {
    kline k;
    kline_init(&k);
    kline_s(&k, "[arm] FAULT kind=");
    kline_d(&k, kind);
    kline_s(&k, " esr=");
    kline_x(&k, esr);
    kline_s(&k, " elr=");
    kline_x(&k, f->pc);
    kline_s(&k, " far=");
    kline_x(&k, far);
    kline_s(&k, " sp=");
    kline_x(&k, f->sp);
    kline_s(&k, "\r\n");
    kline_emit(&k);
    arm_stop("a fault that nothing expected");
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
    unsigned ec = (unsigned)(esr >> 26) & 0x3F, why = (unsigned)esr & 0x3C;
    if (kind == 4 && (ec == 0x25 || ec == 0x21)) {        /* data, instruction */
        int write = ec == 0x25 && (esr & 0x40);
        if ((why == 0x08 || (why == 0x0C && write)) && mmu_note(far, write))
            return;
    }
    if (kind == 4 && f->pc >= (uint64_t)(uintptr_t)uaccess_copy_insn &&
        f->pc < (uint64_t)(uintptr_t)uaccess_copy_insn_end) {
        f->pc = (uint64_t)(uintptr_t)uaccess_copy_fault;  /* a wrong address of a program: -EFAULT */
        return;
    }
    if (kind == 4 && g_expect.at && f->pc == g_expect.at) {
        g_expect.at = 0;
        g_expect.hit++;
        g_expect.esr = esr;
        g_expect.far = far;
        f->pc = g_expect.resume;
        return;
    }
    die(f, kind, esr, far);
}

/* The shared resolvers, in the order of isr_dispatch in kernel/idt.c. 1: run the instruction again. */
static int user_fault(uint64_t va, unsigned why, int write) {
    struct tcb *t = current_thread;
    struct mm *mm = t->mm;
    if (va >> 47 || !mm)                                  /* the walkers look at the low 48 bits only */
        return 0;
    if ((why == 0x08 || (why == 0x0C && write)) && mmu_note(va, write))
        return 1;
    if (why == 0x0C && write) {
        mm_lock(t);
        int cow = vmm_cow_fault(t->cr3, va);
        mm_unlock(t);
        return cow == 0;
    }
    if (why != 0x04)                                      /* 0x04: there is no page */
        return 0;
    mm_lock(t);
    int sw = swap_in_locked(mm, va), grown = -1;
    if (sw == 0) {
        uint64_t pte = vmm_resolve_pte(t->cr3, va);
        if ((pte & VMM_PRESENT) && (pte & VMM_USER))
            sw = 1;                                       /* another thread was first */
        else
            grown = vmm_stack_fault(t->cr3, va, mm->stack_top);
    }
    mm_unlock(t);
    if (sw < 0)
        sched_exit(-1);
    return sw > 0 || grown == 0;
}

static void system_call(struct regs *r) {
    r->vector = r->x[8];
    r->err_code = 1;
    r->arg0 = r->x[0];
    r->x[0] = (uint64_t)syscall_dispatch((long)r->x[8], (long)r->x[0], (long)r->x[1], (long)r->x[2],
                                         (long)r->x[3], (long)r->x[4], (long)r->x[5]);
    struct tcb *t = current_thread;                       /* as syscall_entry.asm: only when one waits */
    if (__atomic_load_n(&t->sig_pending, __ATOMIC_ACQUIRE) & ~(t->sig_mask & ~(1ull << SIGKILL)))
        signal_deliver(r);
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
        system_call(r);
        return;
    }
    if (kind == 8 && (ec == 0x24 || ec == 0x20) &&
        user_fault(far, (unsigned)esr & 0x3C, ec == 0x24 && (esr & 0x40)))
        return;
    kline k;
    kline_init(&k);
    kline_s(&k, "[arm] program ended: pid=");
    kline_d(&k, current_thread->pid);
    kline_s(&k, " kind=");
    kline_d(&k, kind);
    kline_s(&k, " esr=");
    kline_x(&k, esr);
    kline_s(&k, " pc=");
    kline_x(&k, r->pc);
    kline_s(&k, " far=");
    kline_x(&k, far);
    kline_s(&k, " sp=");
    kline_x(&k, r->sp);
    kline_s(&k, "\r\n");
    kline_emit(&k);
    sched_exit(-1);
}

void irq_register(unsigned n, irq_handler_fn handler) {
    if (n < IRQS)
        g_handler[n] = handler;
}

uint64_t port_irqs(unsigned n) { return n < IRQS ? __atomic_load_n(&g_count[n], __ATOMIC_RELAXED) : 0; }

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
        arm_stop("the timer does not say how fast it is");
    return freq;
}

void timer_start(void) {
    uint64_t now;
    g_period = timer_rate() / 100;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(now));
    __asm__ volatile("msr cntv_cval_el0, %0; msr cntv_ctl_el0, %1; isb" :: "r"(now + g_period), "r"(1ul));
    pic_unmask(TIMER_IRQ);
}
