/* kernel/aether/aether_auditlog.c — DDR-1221 P1: the durable audit log.
 *
 * The kernel appends the audit ring's entries, with their chain values, to
 * /persist/AUDIT.LOG as 80-byte records (DDR-1221 §2.2). Only the kernel can:
 * the public record SYS_READ_AUDIT returns has no chain field (DDR-842).
 *
 * Every record's `chain` is the log's chain value as of that record: an
 * entry's own ring value; in a boot header or a gap record, the value of the
 * record before it. So "the file's last chain value" is always the last
 * record's `chain`, whatever its kind.
 *
 * Writes use vfs_write_prepaid, not vfs_write: vfs_write charges the calling
 * task's write bucket, and SYS_SYNC runs the flush in the caller's context
 * (DDR-1221 §2.3).
 */
#include "aether.h"
#include "string.h"
#include "console.h"
#include "kheap.h"
#include "kmutex.h"
#include "sched.h"
#include "spinlock.h"
#include "vfs.h"
#include "errno.h"
#include "cap.h"                                          /* §2.6: cap_table_get */

#define AUDITLOG_PATH         "/AUDIT.LOG"
#define AUDITLOG_MAGIC        0x31474F4C54445541ull   /* "AUDTLOG1" */
#define AUDITLOG_BATCH        64u                     /* records per write */
#define AUDITLOG_PERIOD_TICKS 500u                    /* 5 s at 100 Hz */
#define AUDITLOG_KIND_ENTRY   0u
#define AUDITLOG_KIND_HEADER  1u
#define AUDITLOG_KIND_GAP     2u

struct auditlog_rec {
    uint64_t seq;
    uint64_t timestamp;
    uint32_t agent_pid;
    uint32_t action_type;
    uint64_t action_id;
    uint32_t result;
    uint32_t kind;
    uint8_t  chain[32];
    uint64_t magic;
};
_Static_assert(sizeof(struct auditlog_rec) == 80, "DDR-1221 §2.2: an 80-byte record");
#define REC ((uint64_t)sizeof(struct auditlog_rec))

static struct kmutex          g_alog_mx;      /* zeroed: unlocked */
static int                    g_alog_on;
static cap_t                  g_alog_cap;
static struct cap_table      *g_alog_caps;                /* §2.6: holds g_alog_cap */
static int                    g_alog_mnt;
static struct vfs_file        g_alog_f;
static uint64_t               g_alog_next;    /* next ring sequence to write */
static uint8_t                g_alog_last[32];/* the last record's chain */
static struct auditlog_rec   *g_alog_buf;     /* AUDITLOG_BATCH records */
static struct aether_audit_raw *g_alog_raw;   /* AUDITLOG_BATCH - 1 entries */
static spinlock_t             g_alog_sleep_lk = SPINLOCK_INIT;

/* One append at the file's end. sfs_write advances g_alog_f.size. */
static int alog_write(const void *p, uint64_t len) {
    int w = vfs_write_prepaid(&g_alog_f, g_alog_f.size, p, (uint32_t)len);
    if (w == (int)len)
        return 0;
    return w < 0 ? w : -EIO;
}

/* Pad a torn tail with zero bytes to the next record boundary (§2.3 item 1):
 * SFS is append-only, so the torn bytes cannot be cut off. */
static int alog_pad(void) {
    uint64_t r = g_alog_f.size % REC;
    if (!r)
        return 0;
    static const uint8_t zero[80];
    int rc = alog_write(zero, REC - r);
    if (!rc)
        kputs("[auditlog] torn tail padded\r\n");
    return rc;
}

/* §2.3 item 2: the handle's size goes stale if a task appended (P1 leaves
 * the file writable), and append-only SFS refuses a write at a stale
 * offset. Write the file's buffered pages back, then re-open for its size. */
static int alog_refresh(void) {
    int rc = vfs_fsync(&g_alog_f);
    if (rc)
        return rc;
    struct vfs_file nf;
    memset(&nf, 0, sizeof nf);
    if (vfs_open_as(g_alog_caps, g_alog_cap, g_alog_mnt, AUDITLOG_PATH, &nf) != 0)
        return -ENOENT;                                   /* §2.6: the boot table */
    g_alog_f = nf;
    return alog_pad();
}

int auditlog_flush(void) {
    if (!__atomic_load_n(&g_alog_on, __ATOMIC_ACQUIRE))
        return 0;
    kmutex_lock(&g_alog_mx);
    int rc = alog_refresh();
    uint64_t next = g_alog_next;                          /* L3: 1 */
    while (!rc) {
        uint64_t first = 0;
        int n = aether_audit_read_raw(next, g_alog_raw, (int)AUDITLOG_BATCH - 1, &first);
        if (n <= 0)
            break;
        uint8_t last[32];
        memcpy(last, g_alog_last, 32);
        uint32_t k = 0;
        if (first > next) {                               /* the ring wrapped past us */
            struct auditlog_rec *g = &g_alog_buf[k++];
            memset(g, 0, sizeof *g);
            g->kind      = AUDITLOG_KIND_GAP;
            g->action_id = first - next;                  /* entries lost */
            memcpy(g->chain, last, 32);
            g->magic     = AUDITLOG_MAGIC;
        }
        for (int i = 0; i < n; i++) {
            const struct aether_audit_raw *a = &g_alog_raw[i];
            struct auditlog_rec *e = &g_alog_buf[k++];
            e->seq         = a->seq;
            e->timestamp   = a->timestamp;
            e->agent_pid   = a->agent_pid;
            e->action_type = a->action_type;
            e->action_id   = a->action_id;
            e->result      = a->result;
            e->kind        = AUDITLOG_KIND_ENTRY;
            memcpy(e->chain, a->chain, 32);               /* L2: zeros */
            e->magic       = AUDITLOG_MAGIC;
            memcpy(last, a->chain, 32);
        }
        rc = alog_write(g_alog_buf, (uint64_t)k * REC);
        if (rc)
            break;                                        /* the cursor stays: the next flush retries */
        memcpy(g_alog_last, last, 32);
        next = first + (uint64_t)n;
        g_alog_next = next;
    }
    if (!rc)
        rc = vfs_fsync(&g_alog_f);
    kmutex_unlock(&g_alog_mx);
    return rc;
}

static void auditlog_thread(void *arg) {
    (void)arg;
    for (;;) {
        uint64_t fl = spin_lock_irqsave(&g_alog_sleep_lk);
        volatile int done = 0;
        sched_block_timeout(&g_alog_sleep_lk, &done, AUDITLOG_PERIOD_TICKS);
        spin_unlock_irqrestore(&g_alog_sleep_lk, fl);
        auditlog_flush();
    }
}

int auditlog_init(cap_t cap, int mnt, int periodic) {
    g_alog_buf = (struct auditlog_rec *)kmalloc(AUDITLOG_BATCH * sizeof *g_alog_buf);
    g_alog_raw = (struct aether_audit_raw *)kmalloc((AUDITLOG_BATCH - 1) * sizeof *g_alog_raw);
    if (!g_alog_buf || !g_alog_raw) {
        kputs("[auditlog] off: no memory\r\n");
        return -ENOMEM;
    }
    g_alog_cap = cap;
    g_alog_caps = current_thread->caps;                   /* §2.6: kept for good */
    cap_table_get(g_alog_caps);
    g_alog_mnt = mnt;
    memset(&g_alog_f, 0, sizeof g_alog_f);
    if (vfs_open(cap, mnt, AUDITLOG_PATH, &g_alog_f) != 0) {
        memset(&g_alog_f, 0, sizeof g_alog_f);
        if (vfs_create(cap, mnt, AUDITLOG_PATH, &g_alog_f) != 0) {
            kputs("[auditlog] off: create failed\r\n");
            return -EIO;
        }
    }
    /* The last whole record's chain (a torn tail is padded below). */
    memset(g_alog_last, 0, 32);
    uint64_t whole = g_alog_f.size - g_alog_f.size % REC;
    if (whole >= REC) {
        struct auditlog_rec r;
        if (vfs_read(cap, &g_alog_f, whole - REC, &r, (uint32_t)REC) == (int)REC &&
            r.magic == AUDITLOG_MAGIC)
            memcpy(g_alog_last, r.chain, 32);
    }
    int rc = alog_pad();
    if (!rc) {
        struct auditlog_rec h;
        memset(&h, 0, sizeof h);
        h.kind      = AUDITLOG_KIND_HEADER;
        h.action_id = g_alog_f.size / REC;              /* its own index */
        memcpy(h.chain, g_alog_last, 32);               /* L4: zeros */
        h.magic     = AUDITLOG_MAGIC;
        rc = alog_write(&h, REC);
    }
    if (!rc)
        rc = vfs_fsync(&g_alog_f);
    if (rc) {
        kputs("[auditlog] off: header write failed\r\n");
        return rc;
    }
    g_alog_next = 1;
    __atomic_store_n(&g_alog_on, 1, __ATOMIC_RELEASE);
    kputs("[auditlog] on /persist/AUDIT.LOG header=");
    kputdec((g_alog_f.size / REC) - 1);
    kputs(periodic ? " periodic=1\r\n" : " periodic=0\r\n");
    if (periodic) {                                     /* L6: never */
        struct tcb *t = sched_create(auditlog_thread, 0, "auditlog");
        if (!t)
            kputs("[auditlog] no periodic thread\r\n");
    }
    return 0;
}
