/* kernel/arch/aarch64/devices.c: what the shared sources ask of devices and of other processors
 * (DDR-1260 P4, 6.3). A device that is not there answers as the shared code expects of a machine
 * without it. Where there is no such answer, the kernel stops with the name of the function, so
 * that no test passes on an empty one. */
#include "arch_ops.h"
#include "arch_port.h"
#include "arch_thread.h"
#include "acpi.h"
#include "aslr.h"
#include "console.h"
#include "errno.h"
#include "fwcfg.h"
#include "irq.h"
#include "kreloc.h"
#include "lapic.h"
#include "port.h"
#include "power.h"
#include "ps2kbd.h"
#include "rng.h"
#include "rtc.h"
#include "smp.h"
#include "string.h"
#include "syscall.h"
#include "tss.h"
#include "virt/vm.h"
#include "virt/guest.h"

/* One processor. */
uint32_t lapic_id(void) {                                 /* this processor's number */
    uint64_t v;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(v));
    return (uint32_t)v & 0xFF;
}
unsigned lapic_cpu_count(void) { return 1; }
uint32_t lapic_apic_id_at(unsigned i) { (void)i; return 0; }
unsigned smp_online(void) { return 1; }
void smp_resched_all(void) { }                            /* all the others: none */
int smp_resched_one(uint32_t cpu_idx) { (void)cpu_idx; return 0; }
void lapic_send_ipi(uint32_t dest_id, uint32_t icr_low) {
    (void)dest_id; (void)icr_low;
    arm_stop("lapic_send_ipi");
}
uint64_t smp_ap_stack_base(unsigned idx) { (void)idx; arm_stop("smp_ap_stack_base"); }

/* The trap from a program finds its stack by itself, see arch_set_kstack. */
void tss_init_cpu(uint32_t cpu_idx, uint64_t rsp0) { (void)cpu_idx; (void)rsp0; }

/* Before the first program: it may read the counter and use floating point. The kernel is built
 * without floating point; only the thread switch touches those registers. */
void syscall_init_ap(void) {
    __asm__ volatile("msr cntkctl_el1, %0; msr cpacr_el1, %1; isb" :: "r"(2ul), "r"(3ul << 20));
}

/* No one-shot timer: a sleep ends with the tick (DDR-1260 6.3). */
int hrt_arm(struct tcb *t, uint64_t deadline_ns) { (void)t; (void)deadline_ns; return 0; }
void hrt_cancel(struct tcb *t) { (void)t; }
int hrt_nohz_enter(void) { return 0; }
uint64_t hrt_nohz_exit(void) { return 0; }
uint64_t hrt_stat(uint32_t cpu, int queued) { (void)cpu; (void)queued; return 0; }

/* The kernel runs where it was linked; PAN takes the place of SMAP and this processor has none. */
uint64_t kaslr_unslide(uint64_t va) { return va; }
volatile unsigned g_smap_on;

/* Addresses of programs: from the random source if there is one, else from the counter, which is
 * easy to guess. The line says so, as on x86-64. */
uint64_t aslr_random(void) {
    static uint64_t state;
    static int said;
    uint64_t v = 0, now;
    if (rng_bytes(&v, sizeof v) == 0)
        return v;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(now));
    v = __atomic_add_fetch(&state, 0x9E3779B97F4A7C15ull ^ now, __ATOMIC_RELAXED);
    v = (v ^ (v >> 30)) * 0xBF58476D1CE4E5B9ull;
    v = (v ^ (v >> 27)) * 0x94D049BB133111EBull;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        kputs("[aslr] source=counter\r\naslr: weak entropy\r\n");
    return v ^ (v >> 31);
}

/* The clock chip of the `virt` machine (PL031): seconds since 1970. */
void rtc_now(struct rtc_time *out) {
    uint32_t s = *(volatile uint32_t *)0x09010000ul, day = s / 86400, sec = s % 86400, y = 1970, m = 0;
    static const uint8_t len[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    for (;; y++) {
        uint32_t n = 365 + (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
        if (day < n)
            break;
        day -= n;
    }
    int leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
    while (day >= len[m] + (uint32_t)(m == 1 && leap)) {
        day -= len[m] + (uint32_t)(m == 1 && leap);
        m++;
    }
    out->year = (uint16_t)y;
    out->month = (uint8_t)(m + 1);
    out->day = (uint8_t)(day + 1);
    out->hour = (uint8_t)(sec / 3600);
    out->minute = (uint8_t)(sec / 60 % 60);
    out->second = (uint8_t)(sec % 60);
}
uint32_t rtc_fat_datetime(void) {
    struct rtc_time t;
    rtc_now(&t);
    uint32_t y = t.year >= 1980 ? t.year - 1980u : 0;
    return (y << 9 | (uint32_t)t.month << 5 | t.day) << 16 |
           ((uint32_t)t.hour << 11 | (uint32_t)t.minute << 5 | (uint32_t)t.second / 2);
}

void arch_cpu_name(char vendor[16], char brand[64]) {
    uint64_t id;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(id));
    memcpy(vendor, (id >> 24 & 0xFF) == 0x41 ? "ARM\0\0" : "other", 6);
    memcpy(brand, "aarch64 part 0x", 15);
    for (int i = 0; i < 3; i++)
        brand[15 + i] = "0123456789abcdef"[id >> (12 - 4 * i) & 0xF];
    brand[18] = 0;
}

void ipc_copy32(void *dst, const void *src);
void ipc_copy32(void *dst, const void *src) { memcpy(dst, src, 32); }

/* No ACPI, so no battery and no switch; no PS/2 keyboard; no list of tests from the outside. */
int acpi_battery(unsigned long n, struct battery_info *out, int wait) { (void)n; (void)out; (void)wait; return -ENODEV; }
int acpi_power_available(void) { return 1; }              /* the firmware does it, port_off */
void acpi_poweroff(void) { port_off(0); }
void acpi_reboot(void) { port_off(1); }
void power_info(struct power_info *i) { memset(i, 0, sizeof *i); }
void power_register(const struct power_driver *d) { (void)d; }
int power_sleep(uint32_t seconds) { (void)seconds; return -ENODEV; }
void ps2kbd_feed(uint8_t sc) { (void)sc; }
int ps2kbd_find(unsigned code) { (void)code; return -1; }
void ps2kbd_key(uint8_t key, int down) { (void)key; (void)down; }
int ps2kbd_pop(char *buf, int max) { (void)buf; (void)max; return 0; }
int ps2kbd_pop_ev(struct key_ev *buf, int max) { (void)buf; (void)max; return 0; }
int probe_enabled(const char *name) { return port_option(name); }
int testdisks(void) { return 0; }

/* PCI interrupts come over the four shared lines (P5, 7.2): no messages, so nobody registers one. */
void msix_register(unsigned vector, irq_handler_fn fn) { (void)vector; (void)fn; arm_stop("msix_register"); }

/* PSCI, the firmware's interface; QEMU's `virt` machine takes it as a hypervisor call. */
void port_off(int restart) {
    register uint64_t x0 __asm__("x0") = restart ? 0x84000009u : 0x84000008u;
    arch_irq_off();
    __asm__ volatile("dsb sy; hvc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
    arm_stop("the firmware did not switch off");
}

/* No network: its system calls stay unknown and no process has a socket. */
void sys_socket_register(void);
void sys_socket_register(void) { }
void socket_reap_pid(uint32_t pid);
void socket_reap_pid(uint32_t pid) { (void)pid; }

/* No guests. Nothing below is reached while vm_kind() says so. */
unsigned vm_kind(void) { return 0; }
int vm_always_paged(void) { return 0; }
#define NO_VM(type, name, args, use)  type name args { use; arm_stop(#name); }
NO_VM(void, vm_answer, (struct vm *v, uint32_t value), (void)v; (void)value)
NO_VM(int, vm_confines, (struct vm *v, uint64_t at), (void)v; (void)at)
NO_VM(int, vm_get, (struct vm *v, struct vm_state *s), (void)v; (void)s)
NO_VM(int, vm_init_guest, (struct vm *v), (void)v)
NO_VM(void, vm_keep_paging, (struct vm *v), (void)v)
NO_VM(uint64_t, vm_leaf_flags, (void), (void)0)
NO_VM(int, vm_set, (struct vm *v, const struct vm_state *s), (void)v; (void)s)
NO_VM(int, vm_turn, (struct vm *v, struct vm_run *r), (void)v; (void)r)
