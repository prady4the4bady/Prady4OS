/* kernel/arch/port/trap.h: faults, interrupts and the timer, between the shared part and an
 * architecture's own (DDR-1260 P3, P6). */
#pragma once
#include <stdint.h>
#include "regs.h"

/* The architecture's part. */
void mmu_start(uint64_t ram_end);                         /* tables, W^X, and the MMU on */
void trap_init(void);                                     /* the way into the kernel, the interrupt controller */
void timer_start(void);                                   /* 100 times a second port_tick() */
uint64_t timer_rate(void);                                /* counts of the counter in a second */
uint64_t port_clock(void);                                /* seconds since 1970 */

/* What a page fault turned out to be. */
enum { PF_OTHER, PF_AGAIN, PF_ABSENT, PF_RIGHT };         /* AGAIN: nothing is wrong any more */

/* trap.c */
void port_tick(void);                                     /* may switch to another thread */
void port_irq(unsigned n);                                /* a device's interrupt: its handler */
int  port_user_fault(uint64_t va, int what, int write);   /* 1: run the program's instruction again */
long port_system_call(struct regs *r, uint64_t nr, const uint64_t a[6]);
void port_signals(struct regs *r);                        /* after a system call, when one waits */
void port_ended(uint64_t why, uint64_t pc, uint64_t far, uint64_t sp);
__attribute__((noreturn)) void port_die(uint64_t why, uint64_t pc, uint64_t far, uint64_t sp);

/* One fault that a test expects. `at` is where it must happen, `resume` where to go on. */
struct port_expect { volatile uint64_t at, resume, hit, code, what, addr; };
extern struct port_expect g_expect;
int  port_expected(struct regs *r, uint64_t addr, int code, int what);

int  port_selftest(uint64_t ram_end);                     /* arms R1 to R7, selftest.c */
