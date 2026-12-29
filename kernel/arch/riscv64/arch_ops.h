/* kernel/arch/riscv64/arch_ops.h: see kernel/arch/x86_64/arch_ops.h (DDR-1260 P2). S-mode, RV64GC. */
#pragma once

/* sstatus.SIE (2) allows interrupts. WFI ends when one is waiting, allowed or not: so sleep
 * first, then allow, and none is lost in between. */
#define arch_irq_save(f)        __asm__ volatile("csrrci %0, sstatus, 2" : "=r"(f) :: "memory")
#define arch_irq_read(f)        __asm__ volatile("csrr %0, sstatus" : "=r"(f) :: "memory")
#define arch_irq_restore(f)     do { if ((f) & 2u) arch_irq_on(); else arch_irq_off(); } while (0)
#define ARCH_IRQ_WAS_ON(f)      ((f) & 2u)
#define arch_irq_on()           __asm__ volatile("csrsi sstatus, 2" ::: "memory")
#define arch_irq_off()          __asm__ volatile("csrci sstatus, 2" ::: "memory")
#define arch_irq_window()       __asm__ volatile("csrsi sstatus, 2; nop; csrci sstatus, 2" ::: "memory")
#define arch_irq_window_relax() arch_irq_window()
#define arch_irq_window_short() arch_irq_window()

#define arch_relax()            __asm__ volatile("nop" ::: "memory")
#define arch_sleep()            __asm__ volatile("wfi; csrsi sstatus, 2" ::: "memory")
#define arch_sleep_off()        __asm__ volatile("wfi; csrsi sstatus, 2; nop; csrci sstatus, 2" ::: "memory")
#define arch_wait()             __asm__ volatile("wfi" ::: "memory")
#define arch_stop()             __asm__ volatile("csrci sstatus, 2; wfi" ::: "memory")

#define arch_cycles(lo, hi) do { \
        unsigned long c_; \
        __asm__ volatile("fence ir, ir; rdtime %0" : "=r"(c_) :: "memory"); \
        (lo) = (uint32_t)c_; \
        (hi) = (uint32_t)(c_ >> 32); \
    } while (0)
#define arch_cycles_ordered(lo, hi) arch_cycles(lo, hi)

#define arch_mb()               __asm__ volatile("fence iorw, iorw" ::: "memory")
#define arch_no_speculation()   __asm__ volatile("fence iorw, iorw; fence.i" ::: "memory")

/* satp: the mode (Sv48) and the table's page number. */
#define ARCH_SATP_SV48          (9ul << 60)
#define arch_space_get(v) do { \
        unsigned long s_; \
        __asm__ volatile("csrr %0, satp" : "=r"(s_)); \
        (v) = (s_ & 0xFFFFFFFFFFFul) << 12; \
    } while (0)
#define arch_space_set(v)       __asm__ volatile("csrw satp, %0; sfence.vma" \
                                                 :: "r"(ARCH_SATP_SV48 | (unsigned long)(v) >> 12) : "memory")
#define arch_tlb_page(va)       __asm__ volatile("sfence.vma %0" :: "r"(va) : "memory")

#define arch_tlb_all()          __asm__ volatile("sfence.vma" ::: "memory")

/* sstatus.SUM: only while it is set may the kernel touch a program's memory. */
#define arch_user_open()        __asm__ volatile("csrs sstatus, %0" :: "r"(1ul << 18) : "memory")
#define arch_user_close()       __asm__ volatile("csrc sstatus, %0" :: "r"(1ul << 18) : "memory")

/* This processor's struct percpu is in sscratch, always. */
#define arch_cpu_set(p)         __asm__ volatile("csrw sscratch, %0" :: "r"(p) : "memory")
#define arch_cpu_get(p)         __asm__ volatile("csrr %0, sscratch" : "=r"(p))

/* The thread that runs here is in tp while the kernel runs. A program has its own thread pointer
 * there; the entry takes the thread from percpu->current (offset 8). */
#define ARCH_CURRENT(type)          ((type *)arch_current_())
#define ARCH_SET_CURRENT(type, t) do { \
        type *t_ = (t); \
        unsigned long c_; \
        __asm__ volatile("mv tp, %1; csrr %0, sscratch; sd %1, 8(%0)" : "=&r"(c_) : "r"(t_) : "memory"); \
    } while (0)
static inline void *arch_current_(void) {
    void *t;
    __asm__ volatile("mv %0, tp" : "=r"(t));
    return t;
}
