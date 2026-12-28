/* kernel/arch/x86_64/arch_ops.h: what the shared kernel sources ask of the processor (DDR-1260 P2).
 * The other architectures have a file of the same name with the same macros.
 * Macros, not functions: the kernel is built without optimisation, and its bytes must not change. */
#pragma once

/* Interrupts of this processor. */
#define arch_irq_save(f)        __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory")
#define arch_irq_read(f)        __asm__ volatile("pushfq; pop %0" : "=r"(f) :: "memory")
#define arch_irq_restore(f)     __asm__ volatile("push %0; popfq" :: "r"(f) : "memory", "cc")
#define arch_irq_on()           __asm__ volatile("sti" ::: "memory")
#define arch_irq_off()          __asm__ volatile("cli" ::: "memory")
#define ARCH_IRQ_WAS_ON(f)      ((f) & 0x200u)          /* in what arch_irq_save or _read gave */
/* On for a moment, then off: waiting interrupts are taken here. */
#define arch_irq_window()       __asm__ volatile("sti; nop; cli" ::: "memory")
#define arch_irq_window_relax() __asm__ volatile("sti; nop; pause; cli" ::: "memory")
#define arch_irq_window_short() __asm__ volatile("sti; pause; cli" ::: "memory")

/* Waiting. arch_sleep and arch_sleep_off are called with interrupts off, lose none that comes
 * in between, and return with interrupts on and off. arch_stop never does anything again. */
#define arch_relax()            __asm__ volatile("pause" ::: "memory")
#define arch_sleep()            __asm__ volatile("sti; hlt" ::: "memory")
#define arch_sleep_off()        __asm__ volatile("sti; hlt; cli" ::: "memory")
#define arch_wait()             __asm__ volatile("hlt" ::: "memory")
#define arch_stop()             __asm__ volatile("cli; hlt" ::: "memory")

/* A counter that runs evenly, as two 32-bit halves; "ordered": not before earlier loads. */
#define arch_cycles(lo, hi)         __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi) :: "memory")
#define arch_cycles_ordered(lo, hi) __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory")

#define arch_mb()               __asm__ volatile("mfence" ::: "memory")
#define arch_no_speculation()   __asm__ volatile("lfence" ::: "memory")

/* The address space, and one page's translation on this processor. */
#define arch_space_get(v)       __asm__ volatile("mov %%cr3, %0" : "=r"(v))
#define arch_space_set(v)       __asm__ volatile("mov %0, %%cr3" :: "r"(v) : "memory")
#define arch_tlb_page(va)       __asm__ volatile("invlpg (%0)" :: "r"(va) : "memory")

/* Only between these two may the kernel touch a program's memory. */
#define arch_user_open()        __asm__ volatile("stac" ::: "cc")
#define arch_user_close()       __asm__ volatile("clac" ::: "cc")

/* The thread that runs here, in one instruction (DDR-1188 A13). percpu.c asserts the 8. */
#define ARCH_CURRENT(type)          (*(type *volatile __seg_gs *)8)
#define ARCH_SET_CURRENT(type, t)   (ARCH_CURRENT(type) = (t))

/* Every translation of this processor (no PCID, no global pages). Declares a variable. */
#define arch_tlb_all() \
    uint64_t v; \
    __asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(v) :: "memory")

/* This processor's struct percpu: GS base (DDR-SMP-3a). arch_cpu_set declares a variable. */
#define arch_cpu_set(p) \
    uint64_t base = (uint64_t)(uintptr_t)(p); \
    __asm__ volatile("wrmsr" :: "c"(0xC0000101u), \
                     "a"((uint32_t)base), "d"((uint32_t)(base >> 32)))
#define arch_cpu_get(p)         __asm__ volatile("mov %%gs:0, %0" : "=r"(p))
