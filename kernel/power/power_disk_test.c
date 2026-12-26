/* kernel/power/power_disk_test.c -- DDR-1243: work on two disks during five sleeps.
 * Probe `susdisk`, §9.3, arms D1 to D3 of smoke-suspend: an NVMe and a SATA disk.
 * Probe `sususb`, §10.4, arms U1 and U2: two USB sticks, one of which is exchanged. */
#include "power.h"
#include "../drivers/ahci/ahci.h"
#include "../drivers/fwcfg/fwcfg.h"
#include "../drivers/net/e1000e.h"
#include "../drivers/nvme/nvme.h"
#include "../drivers/usb/xhci.h"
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

struct result { int slept, worked, arp; uint32_t irq, hand; };

/* Five sleeps while four threads write and read. `nvme`: also D1's and D3's counts. */
static int five_sleeps(struct blk_device *const disk[2], int nvme, struct result *res) {
    if (!disk[0] || !disk[1] || !testdisks()) {
        kputs("SUS_FAIL no test disks\r\n");
        return -1;
    }
    for (unsigned i = 0; i < WORKERS; i++) {
        W[i].bd = disk[i & 1];
        W[i].out = (uint32_t *)(uintptr_t)pmm_alloc_pages(3);
        W[i].in = (uint32_t *)(uintptr_t)pmm_alloc_pages(3);
        if (!W[i].out || !W[i].in) {
            kputs("SUS_FAIL no memory\r\n");
            return -1;
        }
    }
    for (unsigned i = 0; i < WORKERS; i++)
        (void)sched_create(work, (void *)(uintptr_t)i, "susd");
    int ready = all_work(), ok = 0, arp = 0;
    uint32_t irq0 = 0, irq = 0, hand0 = 0, hand = 0;
    for (int i = 0; i < SLEEPS; i++) {
        int r = power_sleep(1);
        if (r) {
            say("SUS_RAW", (const char *const[]){ "sleep", "r" }, (const long[]){ i, r }, 2);
            continue;
        }
        ok++;
        if (nvme) {
            nvme_counts(&irq0, &hand0);
            arp += e1000e_arp() > 0;
        }
        nap(20);
    }
    int again = all_work();
    if (nvme)
        nvme_counts(&irq, &hand);
    g_stop = 1;
    for (uint64_t end = g_ticks + 1500; g_ended < WORKERS && g_ticks < end; )
        yield();
    say("SUS_RAW", (const char *const[]){ "loops", "irq", "hand" },
        (const long[]){ (long)(W[0].loops + W[1].loops + W[2].loops + W[3].loops),
                        (long)(irq - irq0), (long)(hand - hand0) }, 3);
    *res = (struct result){ ok, ready && again, arp, irq - irq0, hand - hand0 };
    return 0;
}

static const char *const g_key[] = { "slept", "work", "err", "bad", "irq", "hand" };

void power_disk_probe(void) {
    struct blk_device *disk[2] = { 0, 0 };
    struct result r;
    for (unsigned i = 0; i < blk_count(); i++) {
        struct blk_device *bd = blk_get(i);
        if (!strcmp(bd->name, "nvme0"))
            disk[0] = bd;
        if (!strcmp(bd->name, "ahci"))
            disk[1] = bd;
    }
    if (five_sleeps(disk, 1, &r))
        return;
    say("SUS_D1", g_key, (const long[]){ r.slept, r.worked, (long)(W[0].err + W[2].err),
        (long)(W[0].bad + W[2].bad), r.irq > 0, (long)r.hand }, 6);
    say("SUS_D2", g_key, (const long[]){ r.slept, r.worked, (long)(W[1].err + W[3].err),
        (long)(W[1].bad + W[3].bad) }, 4);
    say("SUS_D3", (const char *const[]){ "answered" }, (const long[]){ r.arp }, 1);
}

void power_usb_probe(void) {
    struct result r;
    uint64_t end = g_ticks + 3000;
    while (!xhci_scanned() && g_ticks < end)
        yield();
    struct blk_device *disk[2] = { blk_get(BLK_REMOVABLE), blk_get(BLK_REMOVABLE + 1) };
    if (five_sleeps(disk, 0, &r))
        return;
    say("SUS_U1", g_key, (const long[]){ r.slept, r.worked,
        (long)(W[0].err + W[1].err + W[2].err + W[3].err),
        (long)(W[0].bad + W[1].bad + W[2].bad + W[3].bad) }, 4);

    /* suspcheck.py puts another stick in the first one's place, then wakes us. */
    kputs("SUS_SWAP .\r\n");
    long slept = power_sleep(0);
    long rd = disk[0]->read(disk[0], FIRST, W[0].in, SECTORS);
    long wr = disk[0]->write(disk[0], FIRST, W[0].out, SECTORS);
    long other = disk[1]->write(disk[1], FIRST, W[1].out, SECTORS) ||
                 disk[1]->read(disk[1], FIRST, W[1].in, SECTORS) ||
                 memcmp(W[1].out, W[1].in, SECTORS * 512u);
    say("SUS_U2", (const char *const[]){ "r", "read", "write", "other" },
        (const long[]){ slept, rd, wr, !other }, 4);
}
