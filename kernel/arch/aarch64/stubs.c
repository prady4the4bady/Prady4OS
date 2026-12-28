/* kernel/arch/aarch64/stubs.c: what the shared sources ask for and P3 does not have (DDR-1260 P3, 5.4).
 * A function with a true answer here gives it. One without stops the kernel with its name, so that
 * no test passes on an empty function. P4 replaces them. */
#include "arch_ops.h"
#include "arch_arm.h"
#include "kreloc.h"
#include "lapic.h"
#include "mm.h"
#include "swap.h"
#include "tlb.h"

/* True on this architecture. */
uint64_t kaslr_unslide(uint64_t va) { return va; }        /* the kernel runs where it was linked */
void swap_as_gone(uint64_t cr3) { (void)cr3; }            /* nothing is ever swapped out */

uint32_t lapic_id(void) {                                 /* this processor's number */
    uint64_t v;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(v));
    return (uint32_t)v & 0xFF;
}

/* The hardware tells the other processors; no interrupt is needed. */
void tlb_shoot(uint64_t cr3, uint64_t va, uint64_t npages) {
    (void)cr3;
    for (uint64_t i = 0; i < npages; i++)
        arch_tlb_page(va + i * 4096);
}

/* Not there yet. */
void swap_entry_release(uint64_t pte) { (void)pte; arm_stop("swap_entry_release"); }
uint64_t mm_cur_stack_top(void) { arm_stop("mm_cur_stack_top"); }
