/* kernel/power/power.c -- DDR-1243: suspend to RAM.
 *
 * Everything but the calling thread stands still, every device is quiet and
 * reset, and the CPUs save what they lose. After the wake the same in reverse. */
#include "power.h"
#include "cpu_ctx.h"
#include "cpu_mitigations.h"
#include "acpi_os.h"
#include "acpi.h"
#include "console.h"
#include "errno.h"
#include "fwcfg.h"
#include "ioapic.h"
#include "irq.h"
#include "lapic.h"
#include "pcie.h"
#include "ps2kbd.h"
#include "rtc.h"
#include "sched.h"
#include "smp.h"
#include "spinlock.h"
#include "string.h"
#include "vdso_page.h"
#include "vfs.h"

#define DRIVERS    16
#define QUIET_TICKS 500                 /* for the devices and their threads to finish */
#define DOWN_NS    5000000000ull        /* for the machine to go down */
#define START_TRIES 50                  /* PW15: 1 */
#define FW_START   0x10000u             /* where SeaBIOS starts the other CPUs */
#define FW_HALT    0xFDEBF4FAull        /* cli; 1: hlt; jmp 1b */

static struct power_driver g_drv[DRIVERS];
static unsigned g_ndrv;
static struct power_info g_info;
static volatile int g_busy;

struct cpu_ctx g_cpu_ctx[PERCPU_MAX];
static volatile uint32_t g_park;            /* 1: the other CPUs stay in cpu_park */
static volatile uint32_t g_parked, g_back;
static volatile uint32_t g_came;            /* section 4.3: 0, or one of the two */
enum { CAME = 1, TAKEN_BACK };
static uint64_t g_wake_stack[128] __attribute__((aligned(16)));     /* one CPU at a time */

void power_register(const struct power_driver *d) {
    if (g_ndrv < DRIVERS)
        g_drv[g_ndrv++] = *d;
    else
        g_drv[DRIVERS - 1] = (struct power_driver){ .name = "too many" };
}

static const char *blocker(void) {
    if (!acpi_s3_ready())
        return "firmware";
    for (unsigned i = 0; i < g_ndrv; i++)
        if (!g_drv[i].start)
            return g_drv[i].name;
    return 0;
}

void power_info(struct power_info *i) {
    const char *b = blocker();
    *i = g_info;
    i->can_sleep = !b;
    for (unsigned k = 0; b && b[k] && k < sizeof i->blocker - 1; k++)
        i->blocker[k] = b[k];
}

void power_say(void) {
    const char *b = blocker();
    kline k; kline_init(&k);
    kline_s(&k, b ? "[power] no suspend: " : "[power] suspend possible");
    if (b)
        kline_s(&k, b);
    kline_s(&k, "\r\n"); kline_emit(&k);
}

/* ---- waiting --------------------------------------------------------------- */

static void nap(uint64_t ticks) {
    static spinlock_t lk;
    static volatile int never;
    uint64_t end = g_ticks + ticks, fl = spin_lock_irqsave(&lk);
    while (g_ticks < end)
        (void)sched_block_timeout(&lk, &never, end - g_ticks);
    spin_unlock_irqrestore(&lk, fl);
}

/* The least that a driver says: 1, 0 or -1. */
static int devices_idle(void) {
    int idle = 1;
    for (unsigned i = 0; i < g_ndrv; i++) {
        int one = g_drv[i].idle();
        if (one < idle)
            idle = one;
    }
    return idle;
}

static int quiet(uint64_t end) {
    for (;;) {
        int idle = devices_idle();
        if (idle < 0 || (idle && sched_held()))
            return idle > 0;
        if (g_ticks >= end)
            return 0;
        nap(1);
    }
}

/* Until *n is `want`, for at most `ms`. */
static int reaches(const volatile uint32_t *n, uint32_t want, uint32_t ms) {
    uint64_t end = ktime_mono_ns() + ms * 1000000ull;
    while (__atomic_load_n(n, __ATOMIC_ACQUIRE) != want)
        if (ktime_mono_ns() > end)
            return 0;
        else
            __asm__ volatile("pause");
    return 1;
}

/* ---- the CPUs --------------------------------------------------------------- */

static uint64_t irq_off(void) {
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    return f;
}

static void irq_back(uint64_t f) {
    __asm__ volatile("push %0; popfq" :: "r"(f) : "memory", "cc");
}

static void save_msrs(struct cpu_ctx *c) {
    static const uint32_t num[] = {
        0xC0000080, 0xC0000081, 0xC0000082, 0xC0000084,     /* EFER STAR LSTAR SFMASK */
        0xC0000100, 0xC0000101, 0xC0000102,                 /* FS, GS, kernel GS base */
        0x277,                                              /* PAT */
        MSR_IA32_SPEC_CTRL,
    };
    uint32_t a, b, cx, d = 0, n = sizeof num / sizeof num[0];
    _Static_assert(sizeof num / sizeof num[0] <= CTX_MSRS, "struct cpu_ctx");
    cpu_cpuid(0, 0, &a, &b, &cx, &d);
    if (a >= 7)
        cpu_cpuid(7, 0, &a, &b, &cx, &d);
    else
        d = 0;
    if (!(d & (1u << 26 | 1u << 27 | 1u << 31)))
        n--;                                /* no SPEC_CTRL */
    for (uint32_t i = 0; i < n; i++) {
        c->msr[i].num = num[i];
        c->msr[i].val = cpu_rdmsr(num[i]);
    }
    c->nmsr = n;
}

/* The other CPUs' job, in their idle threads. */
static void cpu_park(void) {
    uint64_t fl = irq_off();
    if (g_park) {
        struct cpu_ctx *c = &g_cpu_ctx[this_cpu()->cpu_idx];
        lapic_save();
        save_msrs(c);
        if (cpu_ctx_save(c)) {
            cpu_enable_mce();
            lapic_restore();
        } else {
            __asm__ volatile("wbinvd" ::: "memory");
            __atomic_add_fetch(&g_parked, 1, __ATOMIC_ACQ_REL);
            while (__atomic_load_n(&g_park, __ATOMIC_ACQUIRE))
                __asm__ volatile("pause");
        }
        sched_slice_restart();
        __atomic_add_fetch(&g_back, 1, __ATOMIC_ACQ_REL);
    }
    irq_back(fl);
}

static int other_cpu(uint32_t i) {
    struct percpu *p = percpu_get(i);
    return p && p->present && !p->is_bsp;
}

/* How many went into cpu_park; -1: one did not, and they are all back. */
static int park_all(void) {
    uint32_t n = 0;
    int ok = 1;
    g_parked = g_back = 0;
    __atomic_store_n(&g_park, 1, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < PERCPU_MAX; i++)
        if (other_cpu(i)) {
            if (smp_run_on(i, cpu_park) == 0)
                n++;
            else
                ok = 0;
        }
    if (ok && reaches(&g_parked, n, 1000))
        return (int)n;
    __atomic_store_n(&g_park, 0, __ATOMIC_RELEASE);
    return -1;
}

static int mark(uint32_t as) {
    uint32_t none = 0;
    return __atomic_compare_exchange_n(&g_came, &none, as, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void other_wake(uint32_t idx) {
    if (mark(CAME))
        cpu_wake(idx);
    for (;;)                                /* too late: another INIT comes */
        __asm__ volatile("cli; hlt");
}

/* S14: the firmware's STARTUP comes between our INIT and ours, as in section 4.3.
 * 1 when the CPU halted at FW_START. */
static int lose_start(uint32_t apic_id) {
    /* lock inc dword [cs:0x14]; cli; 1: hlt; jmp 1b */
    static const uint8_t code[11] = { 0xF0, 0x66, 0x2E, 0xFF, 0x06, 0x14, 0x00, 0xFA, 0xF4, 0xEB, 0xFD };
    volatile uint32_t *was = (volatile uint32_t *)(uintptr_t)(FW_START + 0x14);
    *was = 0;
    memcpy((void *)(uintptr_t)FW_START, code, sizeof code);
    smp_send_startup(apic_id, FW_START, was);
    int ok = reaches(was, 1, 10000);
    *(volatile uint64_t *)(uintptr_t)FW_START = FW_HALT;
    return ok;
}

/* How many tries it took; 0: it does not come. */
static uint32_t start_other(uint32_t i, int lose, uint32_t *lost) {
    uint32_t id = percpu_get(i)->apic_id;
    for (uint32_t n = 1; n <= START_TRIES; n++) {
        smp_send_init(id);
        __atomic_store_n(&g_came, 0, __ATOMIC_RELEASE);
        smp_trampoline(i, other_wake, (uint64_t)(uintptr_t)(g_wake_stack + 128));
        if (lose && n == 1)
            *lost += (uint32_t)lose_start(id);
        smp_send_startup(id, SMP_TRAMP, &g_came);
        if (reaches(&g_came, CAME, 200) || !mark(TAKEN_BACK))
            return n;
    }
    return 0;
}

/* Interrupts are on: starting a CPU counts ticks. */
static int unpark_all(int slept, uint32_t n) {
    int lose = g_info.sleeps == 6 && probe_enabled("suspend");
    uint32_t lost = 0, again = 0;
    __atomic_store_n(&g_park, 0, __ATOMIC_RELEASE);
    for (uint32_t i = 0; slept && i < PERCPU_MAX; i++)
        if (other_cpu(i)) {
            uint32_t want = g_back + 1;
            uint32_t tries = start_other(i, lose, &lost);
            if (!tries || !reaches(&g_back, want, 10000))
                return 0;                   /* its stack may still be in use */
            again += tries > 1;
        }
    if (!reaches(&g_back, n, 1000))
        return 0;
    if (lose) {
        kline k; kline_init(&k);
        kline_s(&k, "PRADYOS_SUS_S14 lost="); kline_d(&k, lost);
        kline_s(&k, " again="); kline_d(&k, again);
        kline_s(&k, " .\r\n"); kline_emit(&k);
    }
    return 1;
}

/* ---- down and up -------------------------------------------------------------- */

static void chips_save(void) {
    pcie_save();
    pic_save();
    ioapic_save();
    ps2kbd_save();
    lapic_save();
    console_save();
    sched_fpu_over_suspend(0);
}

static int chips_restore(void) {
    int pci = pcie_restore();
    pic_restore();
    ioapic_restore();
    pit_init(100);
    console_restore();
    ps2kbd_restore();
    cpu_enable_mce();
    sched_fpu_over_suspend(1);
    return pci;
}

/* Interrupts off, the other CPUs parked, the devices stopped. 1: the machine was
 * down. 0: it stayed up; *rc says whether something woke it that early. */
static int machine_down(uint32_t seconds, int *rc) {
    struct percpu *pc = this_cpu();
    struct cpu_ctx *c = &g_cpu_ctx[pc->cpu_idx];
    smp_trampoline(pc->cpu_idx, cpu_wake, (uint64_t)(uintptr_t)(g_wake_stack + 128));
    *(volatile uint64_t *)(uintptr_t)FW_START = FW_HALT;    /* section 4.2: a late one stops */
    save_msrs(c);
    acpi_s3_arm(SMP_TRAMP);
    if (seconds)
        rtc_alarm_set(seconds);
    if (cpu_ctx_save(c))
        return 1;
    __asm__ volatile("wbinvd" ::: "memory");
    if (seconds && rtc_alarm_past())
        return 0;                           /* it rang while this was prepared */
    acpi_s3_enter();
    uint64_t end = ktime_mono_ns() + DOWN_NS;
    while (!acpi_s3_woken())
        if (ktime_mono_ns() > end) {
            *rc = -EIO;
            break;
        }
    return 0;
}

/* The caller is the only thread that runs, on the boot CPU, and all is quiet. */
static int down_and_up(uint32_t seconds) {
    uint64_t fl = irq_off();
    int n = devices_idle() > 0 ? park_all() : -1, rc = 0;
    if (n < 0) {                            /* an interrupt gave a device new work */
        irq_back(fl);
        return -EBUSY;
    }
    for (unsigned i = 0; i < g_ndrv; i++)
        g_drv[i].stop();
    chips_save();
    vdso_time_stop();

    int slept = machine_down(seconds, &rc);
    int pci = slept ? chips_restore() : 0;

    g_info.woke_by = acpi_s3_disarm();
    if (seconds) {
        if (!slept && !rc)
            g_info.woke_by = WOKE_ALARM;
        rtc_alarm_off();
    }
    if (slept) {
        g_info.seconds = vdso_time_restart();
        lapic_restore();                    /* the timer: after the clock */
        sched_slice_restart();
    } else {
        g_info.seconds = 0;
    }
    g_info.sleeps += rc == 0;
    __asm__ volatile("sti");

    if (!unpark_all(slept, (uint32_t)n)) {
        kputs("[power] a CPU did not start again\r\n");
        rc = -EIO;
    }
    if (pci != 0) {
        kputs("[power] PCI does not answer any more\r\n");
        rc = -EIO;
    }
    for (unsigned i = 0; pci == 0 && i < g_ndrv; i++)
        if (g_drv[i].start() != 0) {
            kline k; kline_init(&k);
            kline_s(&k, "[power] "); kline_s(&k, g_drv[i].name);
            kline_s(&k, " did not start again\r\n"); kline_emit(&k);
            rc = -EIO;
        }
    irq_back(fl);
    return rc;
}

int power_sleep(uint32_t seconds) {
    int32_t pin;
    if (blocker())
        return -ENODEV;
    if (__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE))
        return -EBUSY;
    int rc = vfs_sync_all();                /* a flat battery must not cost data */
    if (!rc)
        acpi_sleep_prepare();               /* the firmware's part, DDR-1244 section 9 */
    int told = !rc;
    if (!rc)
        rc = sched_to_boot_cpu(&pin);
    if (!rc) {
        uint64_t end = g_ticks + QUIET_TICKS;
        for (;;) {
            rc = -EBUSY;
            sched_hold(1);
            if (quiet(end))
                rc = down_and_up(seconds);
            sched_hold(0);
            if (rc != -EBUSY || g_ticks >= end)
                break;
            nap(10);                        /* let the others finish something */
        }
        sched_unpin_to(pin);
    }
    if (told)
        acpi_sleep_done();
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    return rc;
}
