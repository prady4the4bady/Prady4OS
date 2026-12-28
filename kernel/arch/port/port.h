/* kernel/arch/port/port.h: the start of the kernel on the machines without PC firmware
 * (DDR-1260 P5, for aarch64 and riscv64). */
#pragma once
#include <stdint.h>

extern char g_bootargs[128];          /* what the boot loader was told to pass on */

void bus_start(void);                 /* find the PCI devices and give them addresses */
void program_start(void);             /* the shared scheduler, then the first programs */
void disks_start(void);               /* a thread: the disks, and the programs on them */
int  port_run(const char *name, const void *image, uint64_t len, const char *arg, int sovereign);
int  port_option(const char *word);   /* 1: `word` is one of the words in g_bootargs */
uint64_t tree_read(const void *tree, uint64_t ram);   /* the end of the memory at `ram`, or 0; fills g_bootargs */
