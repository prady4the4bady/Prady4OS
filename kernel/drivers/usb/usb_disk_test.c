/* kernel/drivers/usb/usb_disk_test.c — the test behind the probe name `usbdisk`
 * (DDR-1235 section 14.3).
 *
 * Each stick brings its own test: sector 0 is a list of orders. One thread for each
 * disk carries them out and prints a line for each. It judges nothing: the gate knows
 * what the image holds (tools/qemu_runner/usb_image.py), and so what to expect. */
#include "usb_disk.h"
#include "blk.h"
#include "console.h"
#include "irq.h"
#include "pmm.h"
#include "sched.h"
#include "sha256.h"
#include "spinlock.h"
#include "string.h"
#include "xhci.h"

#define SECTOR 512u
#define ORDER  5u                    /* the buffer: 128 KiB */
#define PIECE  256u                  /* sectors in one call */
#define ORDERS 32u                   /* the first is the magic */
#define TICKS  100u                  /* in a second */

struct order {
    char     op;                     /* r, w, f: flush, s: wait. 0: the end */
    uint8_t  pad[3];
    uint32_t count;                  /* sectors; for s, seconds */
    uint64_t lba;
};

static volatile uint32_t g_running;

static void wait_ticks(uint64_t n) {
    static spinlock_t lk = SPINLOCK_INIT;
    static volatile int never;
    uint64_t end = g_ticks + n;
    uint64_t f = spin_lock_irqsave(&lk);
    while (g_ticks < end)
        sched_block_timeout(&lk, &never, end - g_ticks);
    spin_unlock_irqrestore(&lk, f);
}

static void say(unsigned dev, uint32_t n, const struct order *o, int rc, const uint8_t *sum) {
    kline k;
    kline_init(&k);
    kline_s(&k, "[usbdisk] ");
    kline_d(&k, dev);
    kline_s(&k, " n=");
    kline_d(&k, n);
    kline_c(&k, ' ');
    kline_c(&k, o->op);
    kline_s(&k, " lba=");
    kline_d(&k, o->lba);
    kline_s(&k, " count=");
    kline_d(&k, o->count);
    kline_s(&k, rc < 0 ? " rc=-" : " rc=");
    kline_d(&k, (uint64_t)(rc < 0 ? -rc : rc));
    if (sum) {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = v << 8 | sum[i];
        kline_s(&k, " sum=");
        kline_x(&k, v);
    }
    kline_s(&k, "\r\n");
    kline_emit(&k);
}

static void carry_out(unsigned dev, uint32_t n, const struct order *o, uint8_t *b) {
    uint8_t sum[SHA256_DIGEST_LEN];
    sha256_ctx h;
    int rc = 0;
    if (o->op == 'f')
        rc = blk_flush(dev);
    sha256_init(&h);
    for (uint32_t done = 0; (o->op == 'r' || o->op == 'w') && done < o->count && !rc; ) {
        uint32_t some = o->count - done < PIECE ? o->count - done : PIECE;
        uint64_t *w = (uint64_t *)(void *)b;
        if (o->op == 'r') {
            rc = blk_read(dev, o->lba + done, b, some);
            sha256_update(&h, b, (uint64_t)some * SECTOR);
        } else {
            for (uint32_t i = 0; i < some * SECTOR / 8; i++)
                w[i] = 0x5553422D00000000ull + (o->lba + done) * 64 + i;
            rc = blk_write(dev, o->lba + done, b, some);
        }
        done += some;
    }
    sha256_final(&h, sum);
    say(dev, n, o, rc, o->op == 'r' && !rc ? sum : 0);
    if (o->op == 's')
        wait_ticks((uint64_t)o->count * TICKS);
}

static void disk_thread(void *arg) {
    unsigned dev = (unsigned)(uintptr_t)arg;
    uint64_t p = pmm_alloc_pages(ORDER);
    uint8_t *b = (uint8_t *)(uintptr_t)p;
    struct order list[ORDERS];
    if (!p || blk_read(dev, 0, list, 1) || memcmp(list, "PRADYOS USB TEST", 16)) {
        kputs("[usbdisk] FAIL no list\r\n");
    } else {
        for (uint32_t i = 1; i < ORDERS && list[i].op; i++)
            carry_out(dev, i, &list[i], b);
    }
    if (p)
        pmm_free_pages(p, ORDER);
    __atomic_sub_fetch(&g_running, 1, __ATOMIC_RELEASE);
}

/* From the probe section of main.c. Waits for the scan, and then for the threads. */
void usb_disk_selftest(void) {
    uint64_t end = g_ticks + 120 * TICKS;
    while (!xhci_scanned() && g_ticks < end)
        wait_ticks(10);
    unsigned n = blk_removable_count();
    kline k;
    kline_init(&k);
    kline_s(&k, "[usbdisk] fixed=");
    kline_d(&k, blk_count());
    kline_s(&k, " removable=");
    kline_d(&k, n);
    kline_s(&k, "\r\n");
    kline_emit(&k);
    g_running = n;
    for (unsigned i = 0; i < n; i++)
        if (!sched_create(disk_thread, (void *)(uintptr_t)(BLK_REMOVABLE + i), "usbdisk")) {
            kputs("[usbdisk] FAIL thread\r\n");
            __atomic_sub_fetch(&g_running, 1, __ATOMIC_RELEASE);
        }
    while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) && g_ticks < end)
        wait_ticks(10);
    kputs(g_running ? "[usbdisk] FAIL not done in time\r\n" : "[usbdisk] done\r\n");
}
