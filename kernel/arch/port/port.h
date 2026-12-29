/* kernel/arch/port/port.h: the start of the kernel on the machines without PC firmware
 * (DDR-1260 P5, for aarch64 and riscv64). */
#pragma once
#include <stdint.h>

extern uint32_t g_counter_rate;       /* counts in a second, where only the device tree says it */
extern char g_bootargs[128];          /* what the boot loader was told to pass on */

__attribute__((noreturn)) void port_stop(const char *why);   /* trap.c: say why, and nothing more */
__attribute__((noreturn)) void port_off(int restart);        /* the firmware ends or restarts it all */
uint64_t port_irqs(unsigned n);       /* how often interrupt n came */

void bus_start(void);                 /* find the PCI devices and give them addresses */
void program_start(void);             /* the shared scheduler, then the first programs */
void disks_start(void);               /* a thread: the disks, and the programs on them */
int  port_run(const char *name, const void *image, uint64_t len, const char *arg, int sovereign);
int  port_option(const char *word);   /* 1: `word` is one of the words in g_bootargs */
uint64_t tree_read(const void *tree, uint64_t ram);   /* the end of the memory at `ram`, or 0; fills the two above */
