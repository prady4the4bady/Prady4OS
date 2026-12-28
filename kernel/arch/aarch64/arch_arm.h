/* kernel/arch/aarch64/arch_arm.h: what the files of this directory share (DDR-1260 P3). */
#pragma once
#include <stdint.h>

/* mmu.c */
void mmu_start(uint64_t ram_end);                         /* tables, W^X, and the MMU on */
int  mmu_note(uint64_t va, int write);                    /* 1: a program's page got its mark */

/* trap.c: one fault that a test expects. `at` is where it must happen, `resume` where to go on. */
struct arm_expect { volatile uint64_t at, resume, hit, esr, far; };
extern struct arm_expect g_expect;
void trap_init(void);                                     /* vectors and the interrupt controller */
void timer_start(void);                                   /* 100 a second into g_ticks */
uint64_t timer_rate(void);                                /* counts of the counter in a second */
__attribute__((noreturn)) void arm_stop(const char *why);

/* start.c, selftest.c, program.c */
int  arm_selftest(uint64_t ram_end);                      /* arms R2 to R6 and R1 of smoke-aarch64 */
void program_start(void);                                 /* the shared scheduler and the test program */
