/* kernel/power/power_disk_test.c -- DDR-1243 §9.3: arms D1 to D3 of smoke-suspend.
 * Opt-in probe `susdisk`: work on an NVMe and a SATA disk during five sleeps. */
#include "power.h"
#include "../drivers/ahci/ahci.h"
#include "../drivers/fwcfg/fwcfg.h"
#include "../drivers/net/e1000e.h"
#include "../drivers/nvme/nvme.h"
#include "blk.h"
#include "console.h"
#include "irq.h"
#include "pmm.h"
#include "sched.h"
#include "string.h"

#define WORKERS 4u                              /* two for each disk */
#define SLEEPS  5
#define SECTORS 64u                             /* 32 KiB, order 3 */
#define FIRST   1024u                           /* worker w: SECTORS from FIRST + w * SECTORS */

static struct worker {
    struct blk_device *bd;
    uint32_t *out, *in;
    volatile uint32_t loops, bad, err;
} W[WORKERS];
static volatile int g_stop;
static volatile uint32_t g_ended;

static void work(void *arg) {
    unsigned id = (unsigned)(uintptr_t)arg;
    struct worker *w = &W[id];
    uint64_t lba = FIRST + (uint64_t)id * SECTORS;
    while (!g_stop) {
        for (uint32_t i = 0; i < SECTORS * 128u; i++) {
            w->out[i] = id << 28 ^ w->loops << 13 ^ i;
            w->in[i] = 0;
        }
        if (w->bd->write(w->bd, lba, w->out, SECTORS) || w->bd->read(w->bd, lba, w->in, SECTORS))
            w->err++;
        else if (memcmp(w->out, w->in, SECTORS * 512u))
            w->bad++;
        w->loops++;
    }
    __atomic_add_fetch(&g_ended, 1, __ATOMIC_RELEASE);
}

static void nap(uint64_t ticks) {
    uint64_t end = g_ticks + ticks;
    while (g_ticks < end)
        yield();
}

/* Until every worker did two more rounds. */
static int all_work(void) {
    uint32_t was[WORKERS];
    uint64_t end = g_ticks + 1500;
    for (unsigned i = 0; i < WORKERS; i++)
        was[i] = W[i].loops;
    for (unsigned i = 0; i < WORKERS && g_ticks < end; )
        if (W[i].loops - was[i] >= 2)
            i++;
        else
            yield();
    return g_ticks < end;
}

static void say(const char *arm, const char *const *key, const long *val, unsigned n) {
    kline k; kline_init(&k);
    kline_s(&k, arm);
    for (unsigned i = 0; i < n; i++) {
        kline_s(&k, " "); kline_s(&k, key[i]); kline_s(&k, "=");
        if (val[i] < 0)
            kline_s(&k, "-");
        kline_d(&k, (uint64_t)(val[i] < 0 ? -val[i] : val[i]));
    }
    kline_s(&k, " .\r\n"); kline_emit(&k);
}

void power_disk_probe(void) {
    struct blk_device *disk[2] = { 0, 0 };
    for (unsigned i = 0; i < blk_count(); i++) {
        struct blk_device *bd = blk_get(i);
        if (!strcmp(bd->name, "nvme0"))
            disk[0] = bd;
        if (!strcmp(bd->name, "ahci"))
            disk[1] = bd;
    }
    if (!disk[0] || !disk[1] || !testdisks()) {
        kputs("SUS_FAIL no test disks\r\n");
        return;
    }
    for (unsigned i = 0; i < WORKERS; i++) {
        W[i].bd = disk[i & 1];
        W[i].out = (uint32_t *)(uintptr_t)pmm_alloc_pages(3);
        W[i].in = (uint32_t *)(uintptr_t)pmm_alloc_pages(3);
        if (!W[i].out || !W[i].in) {
            kputs("SUS_FAIL no memory\r\n");
            return;
        }
    }
    for (unsigned i = 0; i < WORKERS; i++)
        (void)sched_create(work, (void *)(uintptr_t)i, "susd");
    int ready = all_work(), ok = 0, arp = 0;
    uint32_t irq0 = 0, irq, hand0 = 0, hand;
    for (int i = 0; i < SLEEPS; i++) {
        int r = power_sleep(1);
        if (r) {
            say("SUS_RAW", (const char *const[]){ "sleep", "r" }, (const long[]){ i, r }, 2);
            continue;
        }
        ok++;
        nvme_counts(&irq0, &hand0);
        arp += e1000e_arp() > 0;
        nap(20);
    }
    int again = all_work();
    nvme_counts(&irq, &hand);
    g_stop = 1;
    for (uint64_t end = g_ticks + 1500; g_ended < WORKERS && g_ticks < end; )
        yield();
    say("SUS_RAW", (const char *const[]){ "loops", "irq", "hand" },
        (const long[]){ (long)(W[0].loops + W[1].loops + W[2].loops + W[3].loops),
                        (long)(irq - irq0), (long)(hand - hand0) }, 3);
    static const char *const key[] = { "slept", "work", "err", "bad", "irq", "hand" };
    say("SUS_D1", key, (const long[]){ ok, ready && again, (long)(W[0].err + W[2].err),
        (long)(W[0].bad + W[2].bad), irq > irq0, (long)(hand - hand0) }, 6);
    say("SUS_D2", key, (const long[]){ ok, ready && again, (long)(W[1].err + W[3].err),
        (long)(W[1].bad + W[3].bad) }, 4);
    say("SUS_D3", (const char *const[]){ "answered" }, (const long[]){ arp }, 1);
}
