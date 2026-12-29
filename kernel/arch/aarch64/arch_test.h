/* kernel/arch/aarch64/arch_test.h: the instructions of kernel/arch/port/selftest.c (DDR-1260 P3, 5.5). */
#pragma once
#include <stdint.h>
#include "arch_pte.h"
#include "trap.h"

static uint32_t g_ret[1] = { 0xD65F03C0u };               /* `ret`, in data */
static const uint32_t g_42[2] = { 0x52800540u, 0xD65F03C0u };   /* mov w0, #42; ret */

static uint64_t try_read(uint64_t addr) {
    uint64_t v = 0;
    __asm__ volatile("adr x9, 1f; adr x10, 2f; stp x9, x10, [%2]; dsb sy; 1: ldr %0, [%1]; 2:"
                     : "+r"(v) : "r"(addr), "r"(&g_expect) : "x9", "x10", "memory");
    return v;
}

static void try_write(uint64_t addr, uint64_t v) {
    __asm__ volatile("adr x9, 1f; adr x10, 2f; stp x9, x10, [%2]; dsb sy; 1: str %0, [%1]; 2:"
                     :: "r"(v), "r"(addr), "r"(&g_expect) : "x9", "x10", "memory");
}

/* A jump: the fault happens at the target. Gives what the code there returned, or -1. */
static long try_call(uint64_t addr) {
    long r;
    __asm__ volatile("adr x10, 2f; stp %1, x10, [%2]; dsb sy; mov x0, #-1; blr %1; 2: mov %0, x0"
                     : "=r"(r) : "r"(addr), "r"(&g_expect)
                     : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
                       "x16", "x17", "x18", "x30", "memory", "cc");
    return r;
}

static inline void test_new_code(void *c) {
    __asm__ volatile("dc cvau, %0; dsb ish; ic ialluis; dsb ish; isb" :: "r"(c) : "memory");
}
static inline uint64_t test_counter(void) {
    uint64_t v;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
    return v;
}
/* Stored and read again. */
static inline uint64_t test_entry(uint64_t v) {
    static uint64_t entry;
    entry = arm_pte(v);
    return PTE_GET(&entry);
}
