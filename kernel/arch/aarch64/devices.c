/* kernel/arch/aarch64/devices.c: this processor, its clock and its firmware (DDR-1260 P4 6.3, P5).
 * What is not there at all is in kernel/arch/port/devices.c. */
#include "arch_ops.h"
#include "arch_thread.h"
#include "acpi.h"
#include "lapic.h"
#include "port.h"
#include "string.h"
#include "syscall.h"
#include "trap.h"
#include "uaccess.h"

uint32_t lapic_id(void) {                                 /* this processor's number */
    uint64_t v;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(v));
    return (uint32_t)v & 0xFF;
}

/* PAN would take the place of SMAP; this processor has none. */
volatile unsigned g_smap_on;

/* Before the first program: it may read the counter and use floating point. The kernel is built
 * without floating point; only the thread switch touches those registers. */
void syscall_init_ap(void) {
    __asm__ volatile("msr cntkctl_el1, %0; msr cpacr_el1, %1; isb" :: "r"(2ul), "r"(3ul << 20));
}

/* The clock chip of the `virt` machine (PL031). */
uint64_t port_clock(void) { return *(volatile uint32_t *)0x09010000ul; }

void arch_cpu_name(char vendor[16], char brand[64]) {
    uint64_t id;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(id));
    memcpy(vendor, (id >> 24 & 0xFF) == 0x41 ? "ARM\0\0" : "other", 6);
    memcpy(brand, "aarch64 part 0x", 15);
    for (int i = 0; i < 3; i++)
        brand[15 + i] = "0123456789abcdef"[id >> (12 - 4 * i) & 0xF];
    brand[18] = 0;
}

/* PSCI, the firmware's interface; QEMU's `virt` machine takes it as a hypervisor call. */
void port_off(int restart) {
    register uint64_t x0 __asm__("x0") = restart ? 0x84000009u : 0x84000008u;
    arch_irq_off();
    __asm__ volatile("dsb sy; hvc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
    port_stop("the firmware did not switch off");
}
