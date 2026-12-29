/* kernel/arch/riscv64/devices.c: this processor, its clock and its firmware (DDR-1260 P6).
 * What is not there at all is in kernel/arch/port/devices.c. */
#include "arch_ops.h"
#include "arch_port.h"
#include "arch_thread.h"
#include "acpi.h"
#include "lapic.h"
#include "port.h"
#include "sched.h"
#include "string.h"
#include "syscall.h"
#include "trap.h"
#include "uaccess.h"

uint32_t lapic_id(void) { return 0; }                     /* boot.S lets only processor 0 through */

/* A program's memory is closed to the kernel (sstatus.SUM) except during a copy. */
volatile unsigned g_smap_on = 1;

/* Before the first program: it may read the counter and use floating point. The kernel is built
 * without floating point; only the thread switch touches those registers. */
void syscall_init_ap(void) {
    __asm__ volatile("csrw scounteren, %0; csrs sstatus, %1" :: "r"(2ul), "r"(3ul << 13));
}

uint64_t rv_first_tls(void);                              /* switch.S */
uint64_t rv_first_tls(void) { return current_thread->fs_base; }

/* SBI, the firmware's interface. */
long rv_firmware(uint64_t what, uint64_t fn, uint64_t arg, uint64_t arg2) {
    register uint64_t a0 __asm__("a0") = arg;
    register uint64_t a1 __asm__("a1") = arg2;
    register uint64_t a6 __asm__("a6") = fn;
    register uint64_t a7 __asm__("a7") = what;
    __asm__ volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
    return (long)a0;
}

void port_off(int restart) {
    arch_irq_off();
    (void)rv_firmware(0x53525354, 0, restart ? 1 : 0, 0);
    port_stop("the firmware did not switch off");
}

/* The clock chip of the `virt` machine (goldfish): nanoseconds since 1970, the low half first. */
uint64_t port_clock(void) {
    uint64_t lo = *(volatile uint32_t *)0x101000ul;
    return ((uint64_t)*(volatile uint32_t *)0x101004ul << 32 | lo) / 1000000000ull;
}

void arch_cpu_name(char vendor[16], char brand[64]) {
    memcpy(vendor, "RISC-V", 7);
    memcpy(brand, "riscv64", 8);
}
