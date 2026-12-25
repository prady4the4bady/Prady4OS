/* kernel/drivers/usb/usb_disk.c — USB sticks and disks as block devices (DDR-1235 P5,
 * section 14, S1 to S12).
 *
 * A command is a block of 31 bytes, its data, and a status block of 13 bytes. The
 * thread that wants the data sends them itself, one command at a time for each disk.
 * What the two blocks and the answers look like is in usb_scsi.c, how bytes get to
 * the device in xhci.c. */
#include "usb_disk.h"
#include "usb_scsi.h"
#include "blk.h"
#include "errno.h"
#include "kmutex.h"
#include "rgroup.h"
#include "sched.h"
#include "string.h"
#include "vdso_page.h"

#define SECTOR   512u
#define STEP_NS  (10000 * MS)
#define START_NS (20000 * MS)
#define TRIES    3

#define REFUSED  (-1)                /* status 1: the disk has understood, and says no */

/* Where things are in the device's page. */
enum { COMMAND = 0, STATUS = 64, ANSWER = 128 };

struct disk {
    struct blk_device bd;
    struct kmutex one;               /* S5: one command at a time */
    struct usbdev *d;                /* 0: given up */
    uint8_t *page, *data;
    uint32_t tag;
    char name[8];
};
static struct disk g_disk[BLK_REMOVABLE_MAX];

static int step(struct disk *k, int in, uint8_t *b, uint32_t len, uint64_t limit, uint32_t *got) {
    uint64_t now = ktime_mono_ns(), end = now + STEP_NS;
    if (now >= limit)
        return BAD_LATE;
    int r = usb_bulk(k->d, in, b, len, end < limit ? end : limit, got);
    return r == BAD_SILENT && end >= limit ? BAD_LATE : r;
}

/* One try of a command. 0, REFUSED, or the reason why the two sides no longer agree
 * where they are. *got: how many bytes of its data count. */
static int once(struct disk *k, const struct usb_cmd *c, uint64_t limit, uint32_t *got) {
    int in = !c->out, r;
    uint32_t n, rest = 0;
    /* S6: only a read or a write uses the data block. */
    uint8_t *b = c->op == SCSI_READ || c->op == SCSI_WRITE ? k->data : k->page + ANSWER;
    *got = 0;
    usb_cbw(k->page + COMMAND, ++k->tag, c);
    r = step(k, 0, k->page + COMMAND, USB_CBW_LEN, limit, &n);
    if (r)
        return r;
    if (c->len) {
        r = step(k, in, b, c->len, limit, got);
        if (r == BAD_STALL)                   /* an answer: the status says more */
            r = usb_fix(k->d, in ? USB_CLEAR_IN : USB_CLEAR_OUT);
        if (r)
            return r;
    }
    r = step(k, 1, k->page + STATUS, USB_CSW_LEN, limit, &n);
    if (r == BAD_STALL) {
        r = usb_fix(k->d, USB_CLEAR_IN);
        if (!r) r = step(k, 1, k->page + STATUS, USB_CSW_LEN, limit, &n);
    }
    if (r)
        return r;
    r = usb_csw(k->page + STATUS, n, k->tag, c->len, &rest);
    if (r < 0)
        return BAD_XFER;
    if (*got > c->len - rest)                 /* S7 */
        *got = c->len - rest;
    return r ? REFUSED : 0;
}

/* S10: a command, at most three times. 0; or REFUSED, and *why is the sense data; or
 * the reason why it broke. No limit means that the disk is in use (S11). */
static int run(struct disk *k, const struct usb_cmd *c, uint64_t limit, uint32_t *got, uint32_t *why) {
    static const struct usb_cmd sense = { .op = SCSI_SENSE, .len = 18 };
    for (int n = 1; ; n++) {
        uint32_t len = 0;
        int r = once(k, c, limit, got);
        *why = 0;
        if (r == REFUSED) {
            r = once(k, &sense, limit, &len);
            if (!r) {
                *why = (uint32_t)usb_sense(k->page + ANSWER, len);
                r = REFUSED;
            }
        }
        if (!r || r == BAD_LATE)
            return r;
        if (r == REFUSED) {
            if (n == TRIES || SENSE_KEY(*why) != SENSE_ATTENTION ||
                (limit == NO_END && *why == SENSE_CHANGED))
                return r;
        } else if (n == TRIES || usb_fix(k->d, USB_RESET)) {
            return r;
        }
    }
}

/* One command for the thread that calls. `b`: its side of the data. */
static int command(struct disk *k, const struct usb_cmd *c, uint8_t *b) {
    uint32_t got = 0, why = 0;
    int r = -EIO;
    kmutex_lock(&k->one);
    if (k->d) {
        if (c->len && c->out)
            memcpy(k->data, b, c->len);
        r = run(k, c, NO_END, &got, &why);
        if (r > 0 || (r == REFUSED && why == SENSE_CHANGED)) {
            usb_fix(k->d, USB_DROP);
            k->d = 0;
        }
        if (r == REFUSED && c->op == SCSI_FLUSH && why == SENSE_UNKNOWN)
            r = 0;                            /* S12: no such command, no cache */
        if (r || got != c->len)
            r = -EIO;
        else if (c->len && !c->out)
            memcpy(b, k->data, c->len);
    }
    kmutex_unlock(&k->one);
    return r;
}

static int move(struct blk_device *bd, uint64_t lba, uint8_t *b, uint32_t count, int out) {
    struct disk *k = bd->drv;
    if (lba >= bd->capacity_sectors || count > bd->capacity_sectors - lba)
        return -EINVAL;
    for (uint32_t done = 0; done < count; ) {
        uint32_t n = count - done;
        if (n > USB_DATA / SECTOR)
            n = USB_DATA / SECTOR;
        struct usb_cmd c = { .op = out ? SCSI_WRITE : SCSI_READ, .out = (uint8_t)out,
                             .sectors = (uint16_t)n, .lba = (uint32_t)lba + done, .len = n * SECTOR };
        int r = command(k, &c, b + (uint64_t)done * SECTOR);
        if (r)
            return r;
        done += n;
    }
    if (!out)
        rg_io_charge((uint64_t)count * SECTOR);   /* DDR-1225 §12.3, as every driver */
    return 0;
}

static int disk_read(struct blk_device *bd, uint64_t lba, void *buf, uint32_t count) {
    return move(bd, lba, buf, count, 0);
}
static int disk_write(struct blk_device *bd, uint64_t lba, const void *buf, uint32_t count) {
    return move(bd, lba, (uint8_t *)(uintptr_t)buf, count, 1);
}
static int disk_flush(struct blk_device *bd) {
    static const struct usb_cmd all = { .op = SCSI_FLUSH };
    return command(bd->drv, &all, 0);
}

/* What the disk says about itself. 0 or a reason. */
static int ask(struct disk *k, uint64_t limit, uint32_t *sectors) {
    struct usb_cmd c = { .op = SCSI_INQUIRY, .len = 36 };
    uint32_t got, why;
    int r = run(k, &c, limit, &got, &why);
    if (!r) r = usb_disk_kind(k->page + ANSWER, got);
    if (r)
        return r < 0 ? USB_BAD_DISK : r;
    c = (struct usb_cmd){ .op = SCSI_READY };
    while ((r = run(k, &c, limit, &got, &why)) == REFUSED) {
        if (why == SENSE_NO_MEDIUM)
            return USB_BAD_MEDIUM;
        usb_rest();
    }
    if (r)
        return r;
    c = (struct usb_cmd){ .op = SCSI_CAPACITY, .len = 8 };
    r = run(k, &c, limit, &got, &why);
    if (!r) r = usb_capacity(k->page + ANSWER, got, sectors);
    return r < 0 ? USB_BAD_CAPACITY : r;
}

int usb_disk_start(struct usbdev *d, uint8_t *page, uint8_t *data, uint32_t *index, uint32_t *sectors) {
    uint32_t n = blk_removable_count();
    if (n == BLK_REMOVABLE_MAX)
        return BAD_ROOM;
    struct disk *k = &g_disk[n];              /* a disk that fails leaves it free */
    *k = (struct disk){ .d = d, .page = page, .data = data, .name = "usb0" };
    int r = ask(k, ktime_mono_ns() + START_NS, sectors);
    if (r)
        return r >= BAD_LATE ? r : BAD_XFER;  /* S4: how a command broke is not told */
    k->name[3] = (char)('0' + n);
    k->bd = (struct blk_device){ .name = k->name, .capacity_sectors = *sectors, .read = disk_read,
                                 .write = disk_write, .flush = disk_flush, .drv = k };
    *index = (uint32_t)blk_register_removable(&k->bd);
    return 0;
}
