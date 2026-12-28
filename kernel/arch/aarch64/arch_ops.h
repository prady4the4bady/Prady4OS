/* kernel/arch/aarch64/arch_ops.h: see kernel/arch/x86_64/arch_ops.h (DDR-1260 P2). EL1, ARMv8.0. */
#pragma once

/* DAIF.I masks interrupts. WFI ends when one is waiting, masked or not: so sleep first, then
 * unmask, and none is lost in between. */
#define arch_irq_save(f)        __asm__ volatile("mrs %0, daif; msr daifset, #2" : "=r"(f) :: "memory")
#define arch_irq_read(f)        __asm__ volatile("mrs %0, daif" : "=r"(f) :: "memory")
#define arch_irq_restore(f)     __asm__ volatile("msr daif, %0" :: "r"(f) : "memory")
#define ARCH_IRQ_WAS_ON(f)      (!((f) & 0x80u))
#define arch_irq_on()           __asm__ volatile("msr daifclr, #2" ::: "memory")
#define arch_irq_off()          __asm__ volatile("msr daifset, #2" ::: "memory")
#define arch_irq_window()       __asm__ volatile("msr daifclr, #2; isb; msr daifset, #2" ::: "memory")
#define arch_irq_window_relax() __asm__ volatile("msr daifclr, #2; isb; yield; msr daifset, #2" ::: "memory")
#define arch_irq_window_short() arch_irq_window_relax()

#define arch_relax()            __asm__ volatile("yield" ::: "memory")
#define arch_sleep()            __asm__ volatile("dsb sy; wfi; msr daifclr, #2" ::: "memory")
#define arch_sleep_off()        __asm__ volatile("dsb sy; wfi; msr daifclr, #2; isb; msr daifset, #2" ::: "memory")
#define arch_wait()             __asm__ volatile("wfi" ::: "memory")
#define arch_stop()             __asm__ volatile("msr daifset, #15; wfi" ::: "memory")

#define arch_cycles(lo, hi) do { \
        unsigned long c_; \
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(c_) :: "memory"); \
        (lo) = (uint32_t)c_; \
        (hi) = (uint32_t)(c_ >> 32); \
    } while (0)
#define arch_cycles_ordered(lo, hi) do { \
        __asm__ volatile("isb" ::: "memory"); \
        arch_cycles(lo, hi); \
    } while (0)

#define arch_mb()               __asm__ volatile("dsb sy" ::: "memory")
#define arch_no_speculation()   __asm__ volatile("dsb sy; isb" ::: "memory")

/* TTBR0 has the programs' half of the addresses. The table's physical address, no ASID. */
#define arch_space_get(v)       __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(v))
#define arch_space_set(v)       __asm__ volatile("dsb ishst; msr ttbr0_el1, %0; isb; tlbi vmalle1; dsb nsh; isb" \
                                                 :: "r"(v) : "memory")
#define arch_tlb_page(va)       __asm__ volatile("dsb ishst; tlbi vaae1is, %0; dsb ish; isb" \
                                                 :: "r"((unsigned long)(va) >> 12 & 0xFFFFFFFFFFFul) : "memory")

/* PAN is ARMv8.1; on a processor that has it, start-up switches it on (P4) and these get a body. */
#define arch_user_open()        ((void)0)
#define arch_user_close()       ((void)0)

#define arch_tlb_all()          __asm__ volatile("dsb ishst; tlbi vmalle1; dsb nsh; isb" ::: "memory")

/* This processor's struct percpu. */
#define arch_cpu_set(p)         __asm__ volatile("msr tpidr_el1, %0; isb" :: "r"(p) : "memory")
#define arch_cpu_get(p)         __asm__ volatile("mrs %0, tpidr_el1" : "=r"(p))

/* The thread that runs here is in SP_EL0 while the kernel runs: one instruction to read it. A
 * program has its stack there; the entry takes the thread from percpu->current (offset 8). */
#define ARCH_CURRENT(type)          ((type *)arch_current_())
#define ARCH_SET_CURRENT(type, t) do { \
        type *t_ = (t); \
        unsigned long c_; \
        __asm__ volatile("msr sp_el0, %1; mrs %0, tpidr_el1; str %1, [%0, #8]" : "=&r"(c_) : "r"(t_) : "memory"); \
    } while (0)
static inline void *arch_current_(void) {
    void *t;
    __asm__ volatile("mrs %0, sp_el0" : "=r"(t));
    return t;
}
