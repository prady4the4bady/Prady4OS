/* kernel/fs/vfs/textcache.c — DDR-1189 Amendment 6 (C1.6 P4): shared text.
 *
 * Entries hold one reference to each frame and are never written after the
 * fill. A drop detaches an entry under the lock and frees its references
 * outside it; frames still mapped stay with their mappers (A6.3). A fill is
 * registered as pending so a drop of its key during the fill stops it being
 * published (A6.3, the fill race). QEMU (TCG) only, not verified on real
 * hardware. */
#include "textcache.h"
#include "vfs.h"
#include "pmm.h"
#include "kheap.h"
#include "swap.h"
#include "spinlock.h"
#include "errno.h"

#define TC_PG    4096u
#define TC_PEND  4

struct tc_ent {
    int       used;
    int       mnt;
    uint64_t  ident;
    uint64_t  size;
    uint32_t  npages;
    uint64_t  gen;
    uint64_t  use;       /* LRU clock */
    uint64_t *frames;    /* one pmm page: TC_MAX_PAGES entries */
};

struct tc_pend {
    int      used;
    int      stale;
    int      mnt;
    uint64_t ident;
};

static struct tc_ent  g_tc[TC_MAX_ENT];
static struct tc_pend g_tc_pend[TC_PEND];
static spinlock_t     g_tc_lk = SPINLOCK_INIT;
static uint64_t       g_tc_gen;
static uint64_t       g_tc_clock;
static uint64_t       g_tc_seq;    /* A6.8 item 1: raised by every drop */

static void tc_free(uint64_t *frames, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (frames[i])
            ptnode_free((void *)(uintptr_t)frames[i]);  /* DDR-1065 accounting */
    pmm_free_page((uint64_t)(uintptr_t)frames);
}

static struct tc_ent *tc_find(int mnt, uint64_t ident) {      /* under g_tc_lk */
    for (int i = 0; i < TC_MAX_ENT; i++)
        if (g_tc[i].used && g_tc[i].mnt == mnt && g_tc[i].ident == ident)
            return &g_tc[i];
    return 0;
}

/* Detach one entry of the mount (file = 0) or of that file; 1 if one was. */
static int tc_detach_one(int mnt, int file, uint64_t ident) {
    uint64_t *fr = 0;
    uint32_t n = 0;
    uint64_t fl = spin_lock_irqsave(&g_tc_lk);
    for (int i = 0; i < TC_MAX_ENT && !fr; i++) {
        struct tc_ent *e = &g_tc[i];
        if (e->used && e->mnt == mnt && (!file || e->ident == ident)) {
            fr = e->frames;
            n = e->npages;
            e->used = 0;
            e->frames = 0;
        }
    }
    spin_unlock_irqrestore(&g_tc_lk, fl);
    if (fr)
        tc_free(fr, n);
    return fr != 0;
}

static void tc_drop(int mnt, int file, uint64_t ident) {
    uint64_t fl = spin_lock_irqsave(&g_tc_lk);
    g_tc_seq++;                                      /* A6.8 item 1 */
    for (int k = 0; k < TC_PEND; k++)                /* A6.3: a fill in flight */
        if (g_tc_pend[k].used && g_tc_pend[k].mnt == mnt &&
            (!file || g_tc_pend[k].ident == ident))
            g_tc_pend[k].stale = 1;
    spin_unlock_irqrestore(&g_tc_lk, fl);
    while (tc_detach_one(mnt, file, ident))
        ;
}

void tc_drop_file(int mnt, uint64_t ident) { tc_drop(mnt, 1, ident); }
void tc_drop_mount(int mnt)                { tc_drop(mnt, 0, 0); }

void tc_shrink(void) {
    uint64_t *fr = 0;
    uint32_t n = 0;
    uint64_t fl = spin_lock_irqsave(&g_tc_lk);
    int lru = -1;
    for (int i = 0; i < TC_MAX_ENT; i++)
        if (g_tc[i].used && (lru < 0 || g_tc[i].use < g_tc[lru].use))
            lru = i;
    if (lru >= 0) {
        fr = g_tc[lru].frames;
        n = g_tc[lru].npages;
        g_tc[lru].used = 0;
        g_tc[lru].frames = 0;
    }
    spin_unlock_irqrestore(&g_tc_lk, fl);
    if (fr)
        tc_free(fr, n);
}

uint64_t tc_page(const struct tc_ref *r, uint32_t pg) {
    uint64_t f = 0;
    uint64_t fl = spin_lock_irqsave(&g_tc_lk);
    for (int i = 0; i < TC_MAX_ENT; i++) {
        struct tc_ent *e = &g_tc[i];
        if (e->used && e->gen == r->gen) {
            if (pg < e->npages) {
                f = e->frames[pg];
                pmm_incref(f);                   /* the caller's reference */
                e->use = ++g_tc_clock;
            }
            break;
        }
    }
    spin_unlock_irqrestore(&g_tc_lk, fl);
    return f;
}

/* A hit: the size must match (A6.3), and the mapper's own right to read is
 * checked by one read through its capability (A6.2). */
static int tc_hit(cap_t cap, const struct vfs_file *f, uint64_t gen, uint32_t np,
                  struct tc_ref *out) {
    uint8_t b;
    if (vfs_read(cap, f, 0, &b, 1) != 1)
        return -EIO;
    out->gen = gen;
    out->npages = np;
    return 0;
}

int tc_open(cap_t cap, const struct vfs_file *f, struct mm *own, struct tc_ref *out) {
    uint64_t ident;
    /* A6.8 item 1: a drop between the key read and the lookup below (a
     * rename moving this handle) leaves no pending record to mark, so the
     * sequence is recorded before the key is read and checked after. */
    uint64_t fl = spin_lock_irqsave(&g_tc_lk);
    uint64_t seq0 = g_tc_seq;
    spin_unlock_irqrestore(&g_tc_lk, fl);
    if (vfs_ident(f, &ident) != 0 || f->size == 0)
        return -ENODEV;
    uint64_t np64 = (f->size + TC_PG - 1) / TC_PG;
    if (np64 > TC_MAX_PAGES)
        return -EFBIG;                           /* A6.2: copied as before */
    uint32_t np = (uint32_t)np64;
    int mnt = f->mnt;

    fl = spin_lock_irqsave(&g_tc_lk);
    if (g_tc_seq != seq0) {
        spin_unlock_irqrestore(&g_tc_lk, fl);
        return -EAGAIN;                          /* copied, as today */
    }
    struct tc_ent *e = tc_find(mnt, ident);
    if (e) {
        int same = e->size == f->size;
        uint64_t gen = e->gen;
        uint32_t enp = e->npages;
        if (same)
            e->use = ++g_tc_clock;
        spin_unlock_irqrestore(&g_tc_lk, fl);
        return same ? tc_hit(cap, f, gen, enp, out) : -EAGAIN;
    }
    int pk = -1;
    for (int k = 0; k < TC_PEND && pk < 0; k++)
        if (!g_tc_pend[k].used)
            pk = k;
    if (pk >= 0) {
        g_tc_pend[pk].used = 1;
        g_tc_pend[pk].stale = 0;
        g_tc_pend[pk].mnt = mnt;
        g_tc_pend[pk].ident = ident;
    }
    spin_unlock_irqrestore(&g_tc_lk, fl);
    if (pk < 0)
        return -EBUSY;

    /* The fill, with no lock held: the frames of the whole file, each read
     * as DDR-1112's private copy reads it (the EOF tail stays zero). */
    int rc = 0;
    uint64_t *fr = (uint64_t *)(uintptr_t)pmm_alloc_page();
    uint32_t got = 0;
    if (!fr)
        rc = -ENOMEM;
    for (; !rc && got < np; got++) {
        void *p = own ? swap_frame_alloc(own) : ptnode_alloc();   /* zeroed */
        fr[got] = (uint64_t)(uintptr_t)p;
        if (!p) {
            rc = -ENOMEM;
            break;
        }
        uint64_t off = (uint64_t)got * TC_PG;
        uint32_t n = f->size - off < TC_PG ? (uint32_t)(f->size - off) : TC_PG;
        if (vfs_read(cap, f, off, p, n) != (int)n) {
            rc = -EAGAIN;                        /* A6.8 items 2-3: copied */
            got++;
            break;
        }
    }

    uint64_t *old = 0;
    uint32_t oldn = 0;
    fl = spin_lock_irqsave(&g_tc_lk);
    int stale = g_tc_pend[pk].stale;
    g_tc_pend[pk].used = 0;
    if (!rc && stale)
        rc = -EAGAIN;                            /* A6.3: never published */
    if (!rc) {
        e = tc_find(mnt, ident);                 /* a racing fill published */
        if (e) {
            rc = e->size == f->size ? 1 : -EAGAIN;
            if (rc == 1) {
                out->gen = e->gen;
                out->npages = e->npages;
                e->use = ++g_tc_clock;
            }
        } else {
            int slot = -1;
            for (int i = 0; i < TC_MAX_ENT && slot < 0; i++)
                if (!g_tc[i].used)
                    slot = i;
            if (slot < 0) {                      /* replace the LRU entry */
                slot = 0;
                for (int i = 1; i < TC_MAX_ENT; i++)
                    if (g_tc[i].use < g_tc[slot].use)
                        slot = i;
                old = g_tc[slot].frames;
                oldn = g_tc[slot].npages;
            }
            e = &g_tc[slot];
            e->used = 1;
            e->mnt = mnt;
            e->ident = ident;
            e->size = f->size;
            e->npages = np;
            e->gen = ++g_tc_gen;
            e->use = ++g_tc_clock;
            e->frames = fr;
            out->gen = e->gen;
            out->npages = np;
            fr = 0;                              /* the entry owns them now */
        }
    }
    spin_unlock_irqrestore(&g_tc_lk, fl);
    if (old)
        tc_free(old, oldn);
    if (fr)
        tc_free(fr, got);
    return rc == 1 ? 0 : rc;
}
