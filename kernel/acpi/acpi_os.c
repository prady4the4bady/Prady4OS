/* kernel/acpi/acpi_os.c -- DDR-1244: the AML interpreter's thread, and what it
 * gets from the kernel. One thread does all evaluations; others ask it. */
#include "acpi_os.h"
#include "acpi.h"
#include "boot_info.h"
#include "console.h"
#include "errno.h"
#include "io.h"
#include "irq.h"
#include "kheap.h"
#include "kmutex.h"
#include "pcie.h"
#include "power.h"
#include "sched.h"
#include "string.h"
#include "vdso_page.h"
#include "vmm.h"

#define PAGE     4096u
#define USABLE   64
#define WINDOWS  256
#define WIN_VA   0xFFFFD80000000000ull  /* clear of ECAM, virtio, NVMe, GOP, xHCI, HDA */
#define FRESH_NS 1000000000ull
#define ASK_MAX  4

static struct { uint64_t from, to; } g_usable[USABLE];
static unsigned g_nusable = USABLE + 1;             /* no memory map: nothing is allowed */
static uint64_t g_win[WINDOWS];
static unsigned g_nwin;

static spinlock_t   g_lk;                           /* all that follows */
static struct tcb  *g_thread, *g_client;
static int          g_state;                        /* 1 asked, 2 answered */
static int        (*g_job)(unsigned long);
static unsigned long g_arg, g_wanted;               /* g_wanted: bit n, a fresh answer for n */
static int          g_answer, g_held;
static volatile int g_ready, g_busy = 1;
static struct { uint64_t at; int rc, ok; struct battery_info i; } g_seen[ASK_MAX];

static struct kmutex g_one;                         /* one client at a time */

/* ---- the interpreter's hooks ---------------------------------------------- */

void *aml_os_alloc(uint32_t n) {
    void *p = kmalloc(n);
    if (p)
        memset(p, 0, n);
    return p;
}

void aml_os_free(void *p) { kfree(p); }

uint64_t aml_os_ns(void) { return ktime_mono_ns(); }

uint32_t aml_os_stack(void) {
    uint64_t here = (uint64_t)(uintptr_t)__builtin_frame_address(0), low = current_thread->kstack_base;
    return here > low ? (uint32_t)(here - low) : 0;
}

void acpi_wait_ms(unsigned ms) {
    static spinlock_t lk;
    volatile int never = 0;
    uint64_t end = g_ticks + ms / 10 + 1, fl = spin_lock_irqsave(&lk);
    while (g_ticks < end)
        (void)sched_block_timeout(&lk, &never, end - g_ticks);
    spin_unlock_irqrestore(&lk, fl);
}

void aml_os_sleep(uint64_t ms) { acpi_wait_ms((unsigned)ms); }

void aml_os_stall(uint64_t us) {
    uint64_t end = ktime_mono_ns() + us * 1000;
    while (ktime_mono_ns() < end)
        __asm__ volatile("pause");
}

/* Memory that the memory map calls usable is the kernel's. */
static int ours(uint64_t at, unsigned n) {
    if (g_nusable > USABLE || at + n < at)
        return 1;
    for (unsigned i = 0; i < g_nusable; i++)
        if (at < g_usable[i].to && at + n > g_usable[i].from)
            return 1;
    return 0;
}

/* A page once mapped stays mapped, so no other CPU has to forget anything. */
static volatile uint8_t *window(uint64_t phys) {
    uint64_t page = phys & ~(uint64_t)(PAGE - 1);
    unsigned i = 0;
    while (i < g_nwin && g_win[i] != page)
        i++;
    if (i == WINDOWS || page >> 52)
        return 0;
    if (i == g_nwin) {
        if (vmm_map(WIN_VA + (uint64_t)i * PAGE, page, VMM_RW | VMM_PCD | (vmm_nx_enabled() ? VMM_NX : 0)) != 0)
            return 0;
        g_win[g_nwin++] = page;
    }
    return (volatile uint8_t *)(uintptr_t)(WIN_VA + (uint64_t)i * PAGE + phys % PAGE);
}

static int mem_rw(uint64_t at, unsigned n, uint64_t *v, int wr) {
    if (at % PAGE + n > PAGE || at % n) {           /* across a page, or not aligned */
        for (unsigned i = 0; i < n; i++) {
            uint64_t b = *v >> (8 * i) & 0xFF;
            volatile uint8_t *p = window(at + i);
            if (!p)
                return -ENOMEM;
            if (wr)
                *p = (uint8_t)b;
            else
                *v |= (uint64_t)*p << (8 * i);
        }
        return 0;
    }
    volatile uint8_t *p = window(at);
    if (!p)
        return -ENOMEM;
    switch (n) {
#define RW(t) if (wr) *(volatile t *)(volatile void *)p = (t)*v; else *v = *(volatile t *)(volatile void *)p; return 0
    case 1: RW(uint8_t);
    case 2: RW(uint16_t);
    case 4: RW(uint32_t);
    default: RW(uint64_t);
#undef RW
    }
}

int aml_os_mem(uint64_t at, unsigned n, uint64_t *v, int wr) {
    return ours(at, n) ? -EACCES : mem_rw(at, n, v, wr);
}

/* The kernel's own: DMA, interrupt controllers, timer, clock chip, PCI. */
int aml_os_io(uint64_t at, unsigned n, uint64_t *v, int wr) {
    static const uint16_t kernels[][2] = { { 0x00, 0x0F }, { 0x20, 0x21 }, { 0x40, 0x43 }, { 0x70, 0x71 },
        { 0x81, 0x8F }, { 0xA0, 0xA1 }, { 0xC0, 0xDF }, { 0x4D0, 0x4D1 }, { 0xCF8, 0xCFF } };
    if (n > 4 || at + n > 0x10000)
        return -EINVAL;
    for (unsigned i = 0; i < sizeof kernels / sizeof *kernels; i++)
        if (at <= kernels[i][1] && at + n > kernels[i][0])
            return -EACCES;
    uint16_t port = (uint16_t)at;
    if (wr) {
        if (n == 1) outb(port, (uint8_t)*v);
        else if (n == 2) outw(port, (uint16_t)*v);
        else outl(port, (uint32_t)*v);
    } else {
        *v = n == 1 ? inb(port) : n == 2 ? inw(port) : inl(port);
    }
    return 0;
}

int aml_os_pci(unsigned bus, unsigned dev, unsigned fn, uint64_t at, unsigned n, uint64_t *v, int wr) {
    uint64_t cfg = pcie_cfg_phys((uint8_t)bus);
    if (!cfg)
        return pcie_port_cfg((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, at, n, v, wr);
    if (at + n > PAGE)
        return -ENODEV;
    return mem_rw(cfg + ((uint64_t)dev << 15) + ((uint64_t)fn << 12) + at, n, v, wr);
}

int aml_os_ec(uint64_t at, uint64_t *v, int wr) { return ec_rw(at, v, wr); }

int aml_os_lock(int take) {
    for (int i = 0; ; i++) {
        int r = acpi_global_lock(take);
        if (r != -EBUSY)
            return r;
        if (i == 50)
            return -ETIMEDOUT;
        acpi_wait_ms(10);
    }
}

void aml_os_say(const char *what, const struct aml_node *at, int err) {
    char name[5] = { 0 };
    kline k;
    kline_init(&k);
    kline_s(&k, "[acpi] AML ");
    kline_s(&k, what);
    if (at)
        memcpy(name, at->name, 4);
    kline_s(&k, " in ");
    kline_s(&k, name);
    kline_s(&k, err < 0 ? ": -" : ": ");
    kline_d(&k, (uint64_t)(err < 0 ? -(long)err : err));
    kline_s(&k, "\n");
    kline_emit(&k);
}

/* ---- at boot -------------------------------------------------------------- */

int acpi_sta(struct aml_node *dev, uint32_t *sta) {
    struct aml_node *n = aml_child(dev, "_STA");
    struct aml_obj *o = 0;
    uint64_t v = 0xF;
    int r = n ? aml_call(n, 0, 0, &o) : 0;
    if (n && !r)
        r = aml_int(o, &v);
    aml_drop(o);
    *sta = (uint32_t)v;
    return r;
}

/* The node behind n and all that is in it. */
static struct aml_node *behind(struct aml_node *n) {
    while (n && !n->next)
        n = n->up;
    return n ? n->next : 0;
}

/* _INI of everything that is there. A device that is not there and does not work
 * hides what is in it. */
static void devices_init(void) {
    struct aml_node *n = aml_next(0);
    while (n) {
        uint32_t sta = 0xF;
        if (n == aml_next(0) || (n->obj && n->obj->type == AML_DEVICE)) {
            if (n->up && acpi_sta(n, &sta))
                sta = 0;
            struct aml_node *ini = aml_child(n, "_INI");
            if ((sta & 1) && ini && aml_call(ini, 0, 0, 0))
                aml_errors++;
        }
        n = sta & 9 ? aml_next(n) : behind(n);
    }
}

static int table(const struct acpi_sdt_header *h, int bits64) {
    if (!h || h->length <= sizeof *h)
        return -EINVAL;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < h->length; i++)
        sum = (uint8_t)(sum + ((const uint8_t *)h)[i]);
    return sum ? -EINVAL : aml_load((const uint8_t *)(h + 1), h->length - (uint32_t)sizeof *h, bits64);
}

static void load(void) {
    const struct acpi_sdt_header *dsdt = acpi_dsdt(), *h;
    unsigned tables = 0;
    uint64_t t0 = ktime_mono_ns(), s3 = ~0ull;
    int bits64 = dsdt && dsdt->revision >= 2;
    if (aml_init() || !dsdt)
        return;
    for (unsigned i = 0; i <= acpi_tables(); i++) {
        h = i ? acpi_table(i - 1) : dsdt;
        if (!h || (i && memcmp(h->signature, "SSDT", 4)))
            continue;
        if (table(h, bits64) < 0)
            aml_errors++;
        tables++;
    }
    devices_init();
    for (struct aml_node *n = aml_next(0); n; n = aml_next(n))
        if (n->obj && n->obj->type == AML_DEVICE) {
            ec_find(n);
            battery_find(n);
        }
    struct aml_obj *o = 0, *e = 0;
    struct aml_node *n = aml_child(aml_next(0), "_S3_");
    if (n && !aml_call(n, 0, 0, &o) && (e = aml_at(o, 0)) != 0)
        (void)aml_int(e, &s3);
    aml_drop(e);
    aml_drop(o);
    kline k;
    kline_init(&k);
    kline_s(&k, "[acpi] AML tables=");
    kline_d(&k, tables);
    kline_s(&k, " errors=");
    kline_d(&k, aml_errors);
    kline_s(&k, " s3=");
    kline_d(&k, acpi_s3_available() ? s3 == acpi_s3_type() : s3 == ~0ull);
    kline_s(&k, " ec=");
    kline_d(&k, (uint64_t)ec_present());
    kline_s(&k, " batteries=");
    kline_d(&k, g_batteries);
    kline_s(&k, " mains=");
    kline_d(&k, g_mains);
    kline_s(&k, " names=");
    kline_d(&k, aml_nodes);
    kline_s(&k, " us=");
    kline_d(&k, (ktime_mono_ns() - t0) / 1000);
    kline_s(&k, "\n");
    kline_emit(&k);
}

/* ---- questions ------------------------------------------------------------ */

static int job_battery(unsigned long n) {
    struct battery_info i;
    int r = battery_read(n, &i);
    uint64_t fl = spin_lock_irqsave(&g_lk);
    g_seen[n].rc = r;
    g_seen[n].i = i;
    g_seen[n].at = ktime_mono_ns();
    g_seen[n].ok = 1;
    spin_unlock_irqrestore(&g_lk, fl);
    return 0;
}

/* The firmware's part in a sleep (section 9.1). */
static int job_sleep(unsigned long wake) {
    struct aml_node *n = aml_child(aml_next(0), wake ? "_WAK" : "_PTS");
    return n ? aml_call(n, (const uint64_t[]){ 3 }, 1, 0) : 0;
}

static void acpi_thread(void *arg) {
    (void)arg;
    load();
    uint64_t fl = spin_lock_irqsave(&g_lk);
    g_ready = 1;
    for (;;) {
        g_busy = 0;
        while (g_state != 1 && (!g_wanted || g_held))
            sched_block_on(&g_lk);
        g_busy = 1;
        int asked = g_state == 1;
        unsigned long n = asked ? g_arg : (unsigned long)__builtin_ctzl(g_wanted);
        int (*job)(unsigned long) = asked ? g_job : job_battery;
        spin_unlock_irqrestore(&g_lk, fl);
        int r = job(n);
        fl = spin_lock_irqsave(&g_lk);
        if (job == job_battery)
            g_wanted &= ~(1ul << n);
        if (asked) {
            g_answer = r;
            g_state = 2;
            sched_unblock(g_client);
        }
    }
}

/* With g_one. */
static int ask(int (*job)(unsigned long), unsigned long arg) {
    uint64_t fl = spin_lock_irqsave(&g_lk);
    g_job = job;
    g_arg = arg;
    g_client = current_thread;
    g_state = 1;
    sched_unblock(g_thread);
    while (g_state != 2)
        sched_block_on(&g_lk);
    g_state = 0;
    int r = g_answer;
    spin_unlock_irqrestore(&g_lk, fl);
    return r;
}

/* The last answer. *old: it is time for a new one, or there is none. */
static int seen(unsigned long n, struct battery_info *out, int *old, int want) {
    uint64_t fl = spin_lock_irqsave(&g_lk);
    int r = g_seen[n].ok ? g_seen[n].rc : -EAGAIN;
    *out = g_seen[n].i;
    *old = !g_seen[n].ok || ktime_mono_ns() - g_seen[n].at > FRESH_NS;
    if (g_ready && n >= g_batteries) {
        r = -ENODEV;
        *old = 0;
    } else if (*old && want && !(g_wanted >> n & 1)) {
        g_wanted |= 1ul << n;
        sched_unblock(g_thread);
    }
    spin_unlock_irqrestore(&g_lk, fl);
    return r;
}

int acpi_battery(unsigned long n, struct battery_info *out, int wait) {
    int old;
    if (!g_thread || n >= ASK_MAX)
        return -ENODEV;
    if (!wait)
        return seen(n, out, &old, 1);
    kmutex_lock(&g_one);
    int r = seen(n, out, &old, 0);
    if (old) {
        (void)ask(job_battery, n);                  /* at boot: after the tables */
        r = seen(n, out, &old, 0);
    }
    kmutex_unlock(&g_one);
    return r;
}

static void sleep_method(int wake) {
    int r = ask(job_sleep, (unsigned long)wake);
    if (r)
        aml_os_say(wake ? "_WAK failed" : "_PTS failed", 0, r);
}

/* From here to acpi_sleep_done() nothing else is evaluated. */
void acpi_sleep_prepare(void) {
    if (!g_thread)
        return;
    kmutex_lock(&g_one);
    uint64_t fl = spin_lock_irqsave(&g_lk);
    g_held = 1;
    spin_unlock_irqrestore(&g_lk, fl);
    sleep_method(0);
}

void acpi_sleep_done(void) {
    if (!g_thread)
        return;
    sleep_method(1);
    uint64_t fl = spin_lock_irqsave(&g_lk);
    g_held = 0;
    sched_unblock(g_thread);
    spin_unlock_irqrestore(&g_lk, fl);
    kmutex_unlock(&g_one);
}

static int thread_idle(void) { return g_busy ? -1 : 1; }
static void nothing(void) { }
static int still(void) { return 0; }

void acpi_os_init(const struct boot_info *bi) {
    unsigned n = 0;
    for (uint32_t i = 0; i < bi->e820_count; i++) {
        if (bi->e820[i].type != 1)
            continue;
        if (n == USABLE)
            return;                                 /* too many: nothing is allowed */
        g_usable[n].from = bi->e820[i].base;
        g_usable[n++].to = bi->e820[i].base + bi->e820[i].len;
    }
    g_nusable = n;
}

void acpi_os_start(void) {
    g_thread = sched_create(acpi_thread, 0, "acpi");
    if (g_thread)
        power_register(&(const struct power_driver){ "acpi", thread_idle, nothing, still });
}
