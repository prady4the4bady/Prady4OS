/* kernel/arch/aarch64/trap.c: faults, the interrupt controller (GICv2) and the timer (DDR-1260 P3, 5.3). */
#include "arch_ops.h"
#include "arch_arm.h"
#include "console.h"
#include "irq.h"

#define GICD(off)  (*(volatile uint32_t *)(0x08000000ul + (off)))
#define GICC(off)  (*(volatile uint32_t *)(0x08010000ul + (off)))
#define TIMER_IRQ  27u                                    /* the virtual timer, one per processor */
#define IRQS       128u

extern char arm_vectors[];
struct arm_expect g_expect;
volatile uint64_t g_ticks;
static void (*g_handler[IRQS])(void);
static uint64_t g_period;

void arm_stop(const char *why) {
    kputs("[arm] STOP: ");
    kputs(why);
    kputs("\r\n");
    for (;;)
        arch_stop();
}

static void timer_tick(void) {
    uint64_t next;
    __asm__ volatile("mrs %0, cntv_cval_el0" : "=r"(next));
    __asm__ volatile("msr cntv_cval_el0, %0; isb" :: "r"(next + g_period));
    g_ticks++;
}

static void irq(void) {
    uint32_t who = GICC(0x0C), n = who & 0x3FF;           /* IAR */
    if (n >= 1020)
        return;                                           /* none was waiting any more */
    if (n < IRQS && g_handler[n])
        g_handler[n]();
    else
        arm_stop("an interrupt without a handler");
    GICC(0x10) = who;                                     /* EOIR */
}

static void die(const struct arm_frame *f, unsigned kind, uint64_t esr, uint64_t far) {
    kline k;
    kline_init(&k);
    kline_s(&k, "[arm] FAULT kind=");
    kline_d(&k, kind);
    kline_s(&k, " esr=");
    kline_x(&k, esr);
    kline_s(&k, " elr=");
    kline_x(&k, f->elr);
    kline_s(&k, " far=");
    kline_x(&k, far);
    kline_s(&k, " sp=");
    kline_x(&k, f->sp);
    kline_s(&k, "\r\n");
    kline_emit(&k);
    arm_stop("a fault that nothing expected");
}

void arm_trap(struct arm_frame *f, unsigned kind);
void arm_trap(struct arm_frame *f, unsigned kind) {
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
    if (kind == 4 && g_expect.at && f->elr == g_expect.at) {
        g_expect.at = 0;
        g_expect.hit++;
        g_expect.esr = esr;
        g_expect.far = far;
        f->elr = g_expect.resume;
        return;
    }
    die(f, kind, esr, far);
}

void irq_register(unsigned n, irq_handler_fn handler) {
    if (n < IRQS)
        g_handler[n] = handler;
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

void timer_start(void) {
    uint64_t freq, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq < 100000)
        arm_stop("the timer does not say how fast it is");
    g_period = freq / 100;
    irq_register(TIMER_IRQ, timer_tick);
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(now));
    __asm__ volatile("msr cntv_cval_el0, %0; msr cntv_ctl_el0, %1; isb" :: "r"(now + g_period), "r"(1ul));
    pic_unmask(TIMER_IRQ);
}
