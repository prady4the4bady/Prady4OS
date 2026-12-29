/* kernel/arch/port/trap.c: what follows a trap on both ports (DDR-1260 P3 5.3, P4 6.2, P6 8.1). */
#include "arch_ops.h"
#include "arch_port.h"
#include "console.h"
#include "irq.h"
#include "mm.h"
#include "percpu.h"
#include "port.h"
#include "sched.h"
#include "signal.h"
#include "swap.h"
#include "syscall.h"
#include "trap.h"
#include "vdso_page.h"
#include "vmm.h"
#include "vmm_cow.h"

struct port_expect g_expect;
volatile uint64_t g_ticks;
static void (*g_handler[PORT_IRQS])(void);
static uint64_t g_count[PORT_IRQS];

void port_stop(const char *why) {
    kputs("[" PORT_TAG "] STOP: ");
    kputs(why);
    kputs("\r\n");
    for (;;)
        arch_stop();
}

/* What the shared code wants a hundred times a second; timer_tick in kernel/idt.c has the rest,
 * which is for devices that are not here. */
void port_tick(void) {
    __atomic_add_fetch(&g_ticks, 1, __ATOMIC_RELAXED);
    if (vdso_data) {
        vdso_data->seq++;
        vdso_data->wall_time_ns += 10000000ull;
        vdso_data->seq++;
        vdso_time_update();
    }
    sched_tick();
}

void irq_register(unsigned n, irq_handler_fn handler) {
    if (n < PORT_IRQS)
        g_handler[n] = handler;
}
uint64_t port_irqs(unsigned n) { return n < PORT_IRQS ? __atomic_load_n(&g_count[n], __ATOMIC_RELAXED) : 0; }

void port_irq(unsigned n) {
    if (n >= PORT_IRQS || !g_handler[n])
        port_stop("an interrupt without a handler");
    g_count[n]++;
    g_handler[n]();
}

static void report(const char *what, uint64_t pid, uint64_t why, uint64_t pc, uint64_t far, uint64_t sp) {
    kline k;
    kline_init(&k);
    kline_s(&k, "[" PORT_TAG "] ");
    kline_s(&k, what);
    kline_d(&k, pid);
    kline_s(&k, " why=");
    kline_x(&k, why);
    kline_s(&k, " pc=");
    kline_x(&k, pc);
    kline_s(&k, " far=");
    kline_x(&k, far);
    kline_s(&k, " sp=");
    kline_x(&k, sp);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}
void port_die(uint64_t why, uint64_t pc, uint64_t far, uint64_t sp) {
    report("FAULT cpu=", 0, why, pc, far, sp);
    port_stop("a fault that nothing expected");
}
void port_ended(uint64_t why, uint64_t pc, uint64_t far, uint64_t sp) {
    report("program ended: pid=", current_thread->pid, why, pc, far, sp);
    sched_exit(-1);
}

int port_expected(struct regs *r, uint64_t addr, int code, int what) {
    if (!g_expect.at || REG_PC(r) != g_expect.at)
        return 0;
    g_expect.at = 0;
    g_expect.hit++;
    g_expect.code = (uint64_t)code;
    g_expect.what = (uint64_t)what;
    g_expect.addr = addr;
    REG_PC(r) = g_expect.resume;
    return 1;
}

/* The shared resolvers, in the order of isr_dispatch in kernel/idt.c. */
int port_user_fault(uint64_t va, int what, int write) {
    struct tcb *t = current_thread;
    struct mm *mm = t->mm;
    if (va >> 47 || !mm)                                  /* the walkers look at the low 48 bits only */
        return 0;
    if (what == PF_AGAIN)
        return 1;
    if (what == PF_RIGHT && write) {
        mm_lock(t);
        int cow = vmm_cow_fault(t->cr3, va);
        mm_unlock(t);
        return cow == 0;
    }
    if (what != PF_ABSENT)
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

long port_system_call(struct regs *r, uint64_t nr, const uint64_t a[6]) {
    r->vector = nr;
    r->err_code = 1;
    r->arg0 = a[0];
    return syscall_dispatch((long)nr, (long)a[0], (long)a[1], (long)a[2], (long)a[3], (long)a[4], (long)a[5]);
}
void port_signals(struct regs *r) {
    struct tcb *t = current_thread;                       /* as syscall_entry.asm: only when one waits */
    if (__atomic_load_n(&t->sig_pending, __ATOMIC_ACQUIRE) & ~(t->sig_mask & ~(1ull << SIGKILL)))
        signal_deliver(r);
}
