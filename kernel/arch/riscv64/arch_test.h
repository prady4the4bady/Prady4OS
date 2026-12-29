/* kernel/arch/riscv64/arch_test.h: the instructions of kernel/arch/port/selftest.c (DDR-1260 P6, 8.5). */
#pragma once
#include <stdint.h>
#include "arch_ops.h"
#include "arch_pte.h"
#include "trap.h"

#define TEST_CLOSED 1                                     /* arm R7 */

static uint32_t g_ret[1] = { 0x00008067u };               /* `ret`, in data */
static const uint32_t g_42[2] = { 0x02A00513u, 0x00008067u };   /* li a0, 42; ret */

static uint64_t try_read(uint64_t addr) {
    uint64_t v = 0;
    __asm__ volatile("la t0, 1f; la t1, 2f; sd t1, 8(%2); sd t0, 0(%2); fence; .balign 4; 1: ld %0, 0(%1); 2:"
                     : "+&r"(v) : "r"(addr), "r"(&g_expect) : "t0", "t1", "memory");
    return v;
}

static void try_write(uint64_t addr, uint64_t v) {
    __asm__ volatile("la t0, 1f; la t1, 2f; sd t1, 8(%2); sd t0, 0(%2); fence; .balign 4; 1: sd %0, 0(%1); 2:"
                     :: "r"(v), "r"(addr), "r"(&g_expect) : "t0", "t1", "memory");
}

/* A jump: the fault happens at the target. Gives what the code there returned, or -1. */
static long try_call(uint64_t addr) {
    long r;
    __asm__ volatile("la t1, 2f; sd t1, 8(%2); sd %1, 0(%2); fence; li a0, -1; jalr %1; 2: mv %0, a0"
                     : "=r"(r) : "r"(addr), "r"(&g_expect)
                     : "ra", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7", "memory");
    return r;
}

static inline void test_new_code(void *c) {
    (void)c;
    __asm__ volatile("fence rw, rw; fence.i" ::: "memory");
}
static inline uint64_t test_counter(void) {
    uint32_t lo, hi;
    arch_cycles_ordered(lo, hi);
    return (uint64_t)hi << 32 | lo;
}
/* Stored and read again. */
static inline uint64_t test_entry(uint64_t v) {
    static uint64_t t[1024] __attribute__((aligned(8192)));
    PTE_PUT(&t[7], v);
    return PTE_GET(&t[7]);
}
