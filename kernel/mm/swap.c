/* kernel/mm/swap.c — anonymous-memory swap, C2.1 P1 (DDR-1190 V1, A1.5,
 * A1.10, A1.11, A1.12, Amendment 2).
 *
 * A swapped-out arena page is a NOT-present leaf that keeps every flag bit of
 * the page (PTE_SW_EVERW included, A1.5), carries PTE_SW_SWAP (bit 54), and
 * holds a slot index in its address field. The slot's sealed copy is the page
 * under ChaCha20-Poly1305 (aead_seal) with a per-boot key:
 *   nonce = 4 zero bytes || ctr (LE64), ctr from one global per-boot counter
 *           that is never reused;
 *   AAD   = slot (LE32) || ctr (LE64);
 *   ctr   is read back from the TRUSTED swap_ctr[slot], never from the store.
 *
 * Two stores (A2.5). The RAM store (P1a, A1.11) keeps each sealed copy in a
 * PMM frame. The disk store (P1b, A2.4), switched on by SWAP_PROBE_SWAPON,
 * keeps it in eight aligned sectors of a type-0x82 partition; the counter and
 * tag stay in memory. Only the disk store can free memory, so reclaim (A2.2)
 * runs only with it.
 *
 * Every entry point below runs with the mm lock of the address space held.
 * The store's spinlock covers only the slot tables and the counter; sealing,
 * opening and disk I/O run outside it. Disk I/O runs under g_io_mx, which is
 * always taken last: its holder never takes an mm lock.
 */
#include "arch_pte.h"
#include "arch_ops.h"
#include "swap.h"
#include "../aether/tune.h"
#include "vmm.h"
#include "vmm_cow.h"       /* DDR-1228 D1 */
#include "mm.h"
#include "pmm.h"
#include "kheap.h"
#include "tlb.h"
#include "sched.h"
#include "signal.h"
#include "spinlock.h"
#include "kmutex.h"
#include "string.h"
#include "errno.h"
#include "console.h"
#include "aead.h"
#include "rng.h"
#include "syscall.h"
#include "uaccess.h"
#include "blk.h"
#include "vfs.h"           /* DDR-1190 A3.6: vfs_pcache_shrink */
#include "textcache.h"     /* DDR-1189 A6.3: tc_shrink */
#include "fwcfg.h"         /* DDR-1189 A6.4: probe_enabled */

#define SW_PRESENT  0x1ull
#define SW_ACCESSED 0x20ull                      /* SDM Vol. 3A §4.8, bit 5 */
#define SW_PS       0x80ull
#define SW_ADDR     0x000FFFFFFFFFF000ull
#define SWAP_PG     4096u
#define SWAP_NCOUNT 32u
#define SWAP_RAM_SLOTS   32u
#define SWAP_DISK_SLOTS  32768u                  /* A2.1: 128 MiB of 4 KiB slots */
#define SWAP_SECT        8u                      /* A2.4: sectors per slot */
#define SWAP_RECLAIM_BATCH 32u                   /* A2.2 */
#define SWAP_WMARK_LOW   tune(TUNE_RECLAIM)      /* A2.10: reclaim first below this (DDR-1254 P5) */
#define SWAP_WMARK_HIGH  (3 * tune(TUNE_RECLAIM) / 2)     /* ... until free frames reach this */
#define SWAP_WMARK_PASSES 64u
#define SWAP_WMARK_MIN   512u                    /* A2.11: user allocations stop here */

static spinlock_t g_swap_lk = SPINLOCK_INIT;
static uint8_t    g_key[AEAD_KEY_LEN];
static int        g_key_ok;
static uint64_t   g_wctr;                        /* last counter issued */

/* The RAM store's tables; the disk store replaces the pointers at swap-on. */
static uint64_t   ram_ctr[SWAP_RAM_SLOTS];
static uint64_t   ram_sealed[SWAP_RAM_SLOTS];
static uint8_t    ram_tag[SWAP_RAM_SLOTS][AEAD_TAG_LEN];
static uint8_t    ram_failed[SWAP_RAM_SLOTS];
static uint64_t   ram_dctr[SWAP_RAM_SLOTS];

static uint32_t   g_nslots = SWAP_RAM_SLOTS;
static uint64_t  *swap_ctr = ram_ctr;            /* trusted; 0 = slot free */
static uint64_t  *g_sealed = ram_sealed;         /* RAM store: frame of the sealed copy */
static uint8_t  (*g_tag)[AEAD_TAG_LEN] = ram_tag;
static uint8_t   *g_failed = ram_failed;         /* FAIL line printed once */
/* The store's copy of V1's on-disk metadata: the counter each sealed copy was
 * written under. Swap-in never reads it (it uses swap_ctr[]); it exists so a
 * replay restores it with the old copy (SNAP/RESTORE, A1.12 point 9). */
static uint64_t  *g_dctr = ram_dctr;
static uint32_t   g_hint;                        /* where the next slot search starts */
static struct { uint64_t frame, dctr; uint32_t slot; uint8_t tag[AEAD_TAG_LEN]; int ok; } g_snap;
static uint32_t   g_live;                        /* swap entries in all page tables */

/* The disk store (A2.4, A2.5). g_dev < 0: the RAM store is in use. */
static int           g_dev = -1;
static int           g_swapon_done;
static uint64_t      g_iobuf;                    /* one sealed page in flight */
static struct kmutex g_io_mx;                    /* guards g_iobuf; taken last */

/* The probe's per-page swap-out counts (A1.12 point 9). */
static struct { uint64_t cr3, va; uint32_t n; } g_cnt[SWAP_NCOUNT];

static inline void sw_invlpg(uint64_t va) {
    arch_tlb_page(va);
}

static inline int on_disk(void) {
    return __atomic_load_n(&g_dev, __ATOMIC_ACQUIRE) >= 0;
}

uint64_t swap_disk_pages(void) {
    return on_disk() ? __atomic_load_n(&g_nslots, __ATOMIC_ACQUIRE) : 0;
}

/* A2.12: every slot is live. O(1), so a full store costs reclaim nothing. */
static inline int store_full(void) {
    return __atomic_load_n(&g_live, __ATOMIC_ACQUIRE) >=
           __atomic_load_n(&g_nslots, __ATOMIC_ACQUIRE);
}

static uint64_t *sw_leaf(uint64_t cr3, uint64_t va) {
    uint64_t *t = (uint64_t *)(uintptr_t)(cr3 & SW_ADDR);
    for (int lvl = 4; lvl > 1; lvl--) {
        uint64_t e = PTE_GET(&t[(va >> (12 + 9 * (lvl - 1))) & 0x1FF]);
        if (!(e & SW_PRESENT) || (e & SW_PS))
            return 0;
        t = (uint64_t *)(uintptr_t)(e & SW_ADDR);
    }
    return &t[(va >> 12) & 0x1FF];
}

static void swap_nonce(uint64_t ctr, uint8_t n[AEAD_NONCE_LEN]) {
    for (int i = 0; i < 4; i++) n[i] = 0;
    for (int i = 0; i < 8; i++) n[4 + i] = (uint8_t)(ctr >> (8 * i));
}

static void swap_aad(uint32_t slot, uint64_t ctr, uint8_t a[12]) {
    for (int i = 0; i < 4; i++) a[i]     = (uint8_t)(slot >> (8 * i));
    for (int i = 0; i < 8; i++) a[4 + i] = (uint8_t)(ctr >> (8 * i));
}

/* A2.4: one slot is eight aligned sectors; 0 on success. */
static int disk_io(int wr, uint32_t slot, uint64_t buf) {
    uint64_t lba = (uint64_t)slot * SWAP_SECT;
    return wr ? blk_write((unsigned)g_dev, lba, (const void *)(uintptr_t)buf, SWAP_SECT)
              : blk_read((unsigned)g_dev, lba, (void *)(uintptr_t)buf, SWAP_SECT);
}

static int swap_key_init(void) {
    if (__atomic_load_n(&g_key_ok, __ATOMIC_ACQUIRE))
        return 0;
    uint8_t k[AEAD_KEY_LEN];
    if (rng_bytes(k, sizeof k) != 0)
        return -EIO;                             /* fails closed (DDR-816) */
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    if (!g_key_ok) {
        memcpy(g_key, k, sizeof k);
        __atomic_store_n(&g_key_ok, 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_swap_lk, fl);
    memset(k, 0, sizeof k);
    return 0;
}

static void slot_free(uint32_t slot) {
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    if (slot >= g_nslots) {
        spin_unlock_irqrestore(&g_swap_lk, fl);
        return;
    }
    uint64_t f = on_disk() ? 0 : g_sealed[slot];
    int was = swap_ctr[slot] != 0;
    swap_ctr[slot] = 0;                          /* V1: cleared when freed */
    if (!on_disk())
        g_sealed[slot] = 0;
    if (was && g_live)
        g_live--;
    spin_unlock_irqrestore(&g_swap_lk, fl);
    if (f)
        pmm_free_page(f);
}

/* create = 1: a probe eviction, which starts a count. Reclaim only adds to a
 * count the probe has started (SWAP_PROBE_WATCH or an EVICT), so the 32
 * entries are not used up by arm A's thousands of pages. */
static void count_note(uint64_t cr3, uint64_t va, int create) {
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    int free_i = -1;
    for (unsigned i = 0; i < SWAP_NCOUNT; i++) {
        if (g_cnt[i].cr3 == cr3 && g_cnt[i].va == va) {
            g_cnt[i].n++;
            spin_unlock_irqrestore(&g_swap_lk, fl);
            return;
        }
        if (free_i < 0 && !g_cnt[i].cr3)
            free_i = (int)i;
    }
    if (create && free_i >= 0) {
        g_cnt[free_i].cr3 = cr3;
        g_cnt[free_i].va  = va;
        g_cnt[free_i].n   = 1;
    }
    spin_unlock_irqrestore(&g_swap_lk, fl);
}

static int count_watch(uint64_t cr3, uint64_t va) {
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    int r = -ENOSPC;
    for (unsigned i = 0; i < SWAP_NCOUNT; i++)
        if (g_cnt[i].cr3 == cr3 && g_cnt[i].va == va) { r = 0; goto out; }
    for (unsigned i = 0; i < SWAP_NCOUNT; i++)
        if (!g_cnt[i].cr3) {
            g_cnt[i].cr3 = cr3;
            g_cnt[i].va  = va;
            g_cnt[i].n   = 0;
            r = 0;
            break;
        }
out:
    spin_unlock_irqrestore(&g_swap_lk, fl);
    return r;
}

static uint32_t count_get(uint64_t cr3, uint64_t va) {
    uint32_t n = 0;
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    for (unsigned i = 0; i < SWAP_NCOUNT; i++)
        if (g_cnt[i].cr3 == cr3 && g_cnt[i].va == va)
            n = g_cnt[i].n;
    spin_unlock_irqrestore(&g_swap_lk, fl);
    return n;
}

void swap_as_gone(uint64_t cr3) {
    cr3 &= SW_ADDR;
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    for (unsigned i = 0; i < SWAP_NCOUNT; i++)
        if (g_cnt[i].cr3 == cr3)
            g_cnt[i].cr3 = g_cnt[i].va = g_cnt[i].n = 0;
    spin_unlock_irqrestore(&g_swap_lk, fl);
}

void swap_entry_release(uint64_t e) {
    if ((e & SW_PRESENT) || !(e & PTE_SW_SWAP))
        return;
    slot_free((uint32_t)((e & SW_ADDR) >> 12));
}

/* A1.12 point 2: candidate rule, pin check, slot + counter, PTE, shootdown,
 * seal, free. `probe`: the eviction comes from SYS_SWAP_PROBE (count_note). */
static int evict_one(struct mm *mm, uint64_t va, int probe) {
    va &= ~0xFFFull;
    if (!mm || va < VMM_MMAP_BASE || va >= VMM_MMAP_TOP)
        return -EINVAL;                          /* A1.3: the arena only */
    uint64_t cr3 = mm->cr3 & SW_ADDR;
    uint64_t *pte = sw_leaf(cr3, va);
    if (!pte)
        return -EINVAL;
    uint64_t e = PTE_GET(pte);
    if (!(e & SW_PRESENT) || !(e & VMM_USER) ||
        (e & (PTE_SW_SHARED | PTE_SW_SHMEM | PTE_SW_COW | PTE_SW_DYING)))
        return -EINVAL;                          /* V2: never swapped */
    uint64_t frame = e & SW_ADDR;
    if (pmm_refcount_get(frame) != 1)
        return -EINVAL;                          /* shared after fork */
    if (e & PTE_SW_LOCKED)
        return -EBUSY;                           /* DDR-1190 A5.2: mlock (M8) */
    if (__atomic_load_n(&mm->uaccess_active, __ATOMIC_ACQUIRE))
        return SWAP_SKIPPED_PINNED;              /* A1.10 point 2 */
    if (swap_key_init() < 0)
        return -EIO;
    int disk = on_disk();
    uint64_t sealed = 0;
    if (!disk && !(sealed = pmm_alloc_page()))
        return -ENOMEM;                          /* the RAM store needs a frame */

    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    if (disk != on_disk()) {                     /* swap-on ran since: retry later */
        spin_unlock_irqrestore(&g_swap_lk, fl);
        if (sealed) pmm_free_page(sealed);
        return -EAGAIN;
    }
    if (g_live >= g_nslots) {                    /* A2.12: full, refuse before scanning */
        spin_unlock_irqrestore(&g_swap_lk, fl);
        if (sealed) pmm_free_page(sealed);
        return -ENOSPC;
    }
    if (g_wctr == ~0ull) {                       /* V1: no wrap, ever */
        spin_unlock_irqrestore(&g_swap_lk, fl);
        if (sealed) pmm_free_page(sealed);
        return -EOVERFLOW;
    }
    /* The RAM store takes the lowest free slot, as P1a does: a page swapped in
     * and out again reuses its slot, which arm C's replay depends on. The
     * disk store starts at a rotating hint, so a 32,768-slot table is not
     * scanned from 0 with interrupts off at every eviction. */
    uint32_t base = disk ? g_hint : 0, slot = g_nslots;
    for (uint32_t k = 0; k < g_nslots; k++) {
        uint32_t i = (base + k) % g_nslots;
        if (!swap_ctr[i]) { slot = i; break; }
    }
    if (slot == g_nslots) {
        spin_unlock_irqrestore(&g_swap_lk, fl);
        if (sealed) pmm_free_page(sealed);
        return -ENOSPC;
    }
    if (disk)
        g_hint = (slot + 1) % g_nslots;
    uint64_t ctr = ++g_wctr;
    swap_ctr[slot] = ctr;
    g_dctr[slot]   = ctr;
    if (!disk)
        g_sealed[slot] = sealed;
    g_failed[slot] = 0;
    g_live++;
    spin_unlock_irqrestore(&g_swap_lk, fl);

    /* The entry first: from here no CPU can write the page (A1.12 point 2). */
    PTE_STORE(pte, (e & ~(SW_ADDR | SW_PRESENT)) | ((uint64_t)slot << 12) |
                          PTE_SW_SWAP, __ATOMIC_RELEASE);
    sw_invlpg(va);
    tlb_shoot(cr3, va, 1);

    uint8_t nonce[AEAD_NONCE_LEN], aad[12];
    swap_nonce(ctr, nonce);
    swap_aad(slot, ctr, aad);
    if (!disk) {
        aead_seal(g_key, nonce, aad, sizeof aad,
                  (const void *)(uintptr_t)frame, SWAP_PG,
                  (uint8_t *)(uintptr_t)sealed, g_tag[slot]);
    } else {
        kmutex_lock(&g_io_mx);
        aead_seal(g_key, nonce, aad, sizeof aad,
                  (const void *)(uintptr_t)frame, SWAP_PG,
                  (uint8_t *)(uintptr_t)g_iobuf, g_tag[slot]);
        int w = disk_io(1, slot, g_iobuf);
        kmutex_unlock(&g_io_mx);
        if (w != 0) {
            /* Not written: the page is still whole in `frame`, and nothing
             * could write it while it was not present. Map it back. */
            PTE_STORE(pte, e, __ATOMIC_RELEASE);
            sw_invlpg(va);
            slot_free(slot);
            return -EIO;
        }
    }
    pmm_free_page(frame);
    count_note(cr3, va, probe);
    return 0;
}

int swap_evict_locked(struct mm *mm, uint64_t va) {
    return evict_one(mm, va, 1);
}

/* A2.2/A2.3: scan one mm from its cursor, in the arena, for at most two turns
 * (a fresh page has its accessed bit set, so the first turn may only clear
 * bits). Caller holds mm->lock. Returns the frames freed. If `stop` is not
 * NULL, it receives 0, or -ENOSPC / -EIO when the walk ended on that error
 * (DDR-1190 A4.10: the repayment decides on this, not on a later re-check). */
static unsigned reclaim_scan(struct mm *mm, unsigned want, int *stop) {
    if (stop)
        *stop = 0;
    uint64_t cr3 = mm->cr3 & SW_ADDR;
    if (!cr3)
        return 0;
    uint64_t start = mm->rc_cursor;
    if (start < VMM_MMAP_BASE || start >= VMM_MMAP_TOP)
        start = VMM_MMAP_BASE;
    uint64_t va = start;
    unsigned got = 0, turns = 0, cleared = 0;
    while (got < want) {
        if (va >= VMM_MMAP_TOP) {
            va = VMM_MMAP_BASE;
            turns++;
        }
        if (turns >= 2 && va >= start)
            break;                               /* two full turns from start */
        uint64_t *t4 = (uint64_t *)(uintptr_t)cr3;
        uint64_t e4 = PTE_GET(&t4[(va >> 39) & 0x1FF]);
        if (!(e4 & SW_PRESENT) || (e4 & SW_PS)) { va = (va | ((1ull << 39) - 1)) + 1; continue; }
        uint64_t e3 = PTE_GET(&((uint64_t *)(uintptr_t)(e4 & SW_ADDR))[(va >> 30) & 0x1FF]);
        if (!(e3 & SW_PRESENT) || (e3 & SW_PS)) { va = (va | ((1ull << 30) - 1)) + 1; continue; }
        uint64_t e2 = PTE_GET(&((uint64_t *)(uintptr_t)(e3 & SW_ADDR))[(va >> 21) & 0x1FF]);
        if (!(e2 & SW_PRESENT) || (e2 & SW_PS)) { va = (va | ((1ull << 21) - 1)) + 1; continue; }
        uint64_t *pte = &((uint64_t *)(uintptr_t)(e2 & SW_ADDR))[(va >> 12) & 0x1FF];
        uint64_t e = PTE_LOAD(pte, __ATOMIC_ACQUIRE);
        if ((e & SW_PRESENT) && (e & VMM_USER)) {
            if (e & SW_ACCESSED) {
                PTE_FETCH_AND(pte, ~SW_ACCESSED, __ATOMIC_RELAXED); /* second chance */
                sw_invlpg(va);                   /* A2.15: this CPU's copy */
                cleared++;
            } else {
                int r = evict_one(mm, va, 0);
                if (r == 0)
                    got++;
                else if (r == -ENOSPC || r == -EIO) {
                    if (stop)
                        *stop = r;
                    break;                       /* A2.12 full; A2.18 the device fails */
                }
            }
        }
        va += SWAP_PG;
    }
    mm->rc_cursor = va;
    if (cleared)
        tlb_shoot(cr3, 0, TLB_FULL);             /* A2.15: once per pass, other CPUs */
    return got;
}

/* DDR-1190 A4.2: present user leaves of [lo, hi) that carry every bit of
 * `bit` (0: any leaf). Caller holds mm->lock. O(mapped pages of the range).
 * A5.2: the locked count is this walk with PTE_SW_LOCKED, not a counter. */
static uint64_t leaf_count(struct mm *mm, uint64_t lo, uint64_t hi, uint64_t bit) {
    uint64_t cr3 = mm->cr3 & SW_ADDR, n = 0;
    if (!cr3)
        return 0;
    for (uint64_t va = lo & ~0xFFFull; va < hi; ) {
        uint64_t e4 = PTE_GET(&((uint64_t *)(uintptr_t)cr3)[(va >> 39) & 0x1FF]);
        if (!(e4 & SW_PRESENT) || (e4 & SW_PS)) { va = (va | ((1ull << 39) - 1)) + 1; continue; }
        uint64_t e3 = PTE_GET(&((uint64_t *)(uintptr_t)(e4 & SW_ADDR))[(va >> 30) & 0x1FF]);
        if (!(e3 & SW_PRESENT) || (e3 & SW_PS)) { va = (va | ((1ull << 30) - 1)) + 1; continue; }
        uint64_t e2 = PTE_GET(&((uint64_t *)(uintptr_t)(e3 & SW_ADDR))[(va >> 21) & 0x1FF]);
        if (!(e2 & SW_PRESENT) || (e2 & SW_PS)) { va = (va | ((1ull << 21) - 1)) + 1; continue; }
        const uint64_t *pt = (const uint64_t *)(uintptr_t)(e2 & SW_ADDR);
        uint64_t end = (va | ((1ull << 21) - 1)) + 1;
        for (; va < end && va < hi; va += SWAP_PG) {
            uint64_t e = PTE_LOAD(&pt[(va >> 12) & 0x1FF], __ATOMIC_RELAXED);
            if ((e & SW_PRESENT) && (e & VMM_USER) && (e & bit) == bit)
                n++;
        }
        va = end;
    }
    return n;
}

/* The arena's present user leaves: the range reclaim_scan walks. Only for an
 * mm with a soft limit. A5.4: locked pages count (recorded). */
static uint64_t wset_resident(struct mm *mm) {
    return leaf_count(mm, VMM_MMAP_BASE, VMM_MMAP_TOP, 0);
}

uint64_t swap_leaf_count_locked(struct mm *mm, uint64_t lo, uint64_t hi, uint64_t bit) {
    return mm ? leaf_count(mm, lo, hi, bit) : 0;
}

/* DDR-1190 A5.3: set (`on`) or clear `bit` on every leaf of [lo, hi). Setting
 * needs every leaf present (mlock prefaulted them under the same lock), else
 * -ENOMEM and nothing changes. Atomic: the CPU may set A/D concurrently. */
int swap_leaf_mark_locked(struct mm *mm, uint64_t lo, uint64_t hi, uint64_t bit, int on) {
    uint64_t cr3 = mm->cr3 & SW_ADDR;
    if (on)
        for (uint64_t va = lo; va < hi; va += SWAP_PG) {
            uint64_t *pte = sw_leaf(cr3, va);
            if (!pte || !(PTE_GET(pte) & SW_PRESENT) || !(PTE_GET(pte) & VMM_USER))
                return -ENOMEM;
        }
    for (uint64_t va = lo; va < hi; va += SWAP_PG) {
        uint64_t *pte = sw_leaf(cr3, va);
        if (!pte || !(PTE_GET(pte) & SW_PRESENT))
            continue;                            /* munlock: a swap entry has no lock */
        if (on)
            PTE_FETCH_OR(pte, bit, __ATOMIC_RELEASE);
        else
            PTE_FETCH_AND(pte, ~bit, __ATOMIC_RELEASE);
    }
    return 0;
}

/* Lock `m` for reclaim (own is already held). 1 when reclaim may scan it. */
static int rc_take(struct mm *m, struct mm *own, int *held) {
    *held = (m == own) || kmutex_trylock(&m->lock);   /* A1.6: never wait */
    return *held && !__atomic_load_n(&m->rc_hold, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&m->uaccess_active, __ATOMIC_ACQUIRE);
}

/* DDR-1190 A4.3: the first phase. Each mm over its soft limit gives up to its
 * excess, before the ring loop takes from anyone. */
static unsigned reclaim_over_limit(struct mm *own, int *stop) {
    unsigned got = 0, n = mm_ring_count();
    struct mm *m = mm_ring_next_limited(0);
    *stop = 0;                                   /* A4.11: a stopped scan ends it */
    for (unsigned i = 0; m && i < n && got < SWAP_RECLAIM_BATCH && !*stop; i++) {
        int held, ok = rc_take(m, own, &held);
        uint64_t hi = __atomic_load_n(&m->wset_high, __ATOMIC_ACQUIRE);
        if (!ok && hi)                           /* A4.10: the owner repays */
            __atomic_store_n(&m->wset_owed, 1u, __ATOMIC_RELEASE);
        if (ok && hi) {
            uint64_t rss = wset_resident(m);
            if (rss > hi) {
                uint64_t want = rss - hi;
                if (want > SWAP_RECLAIM_BATCH - got)
                    want = SWAP_RECLAIM_BATCH - got;
                got += reclaim_scan(m, (unsigned)want, stop);
            }
        }
        if (held && m != own)
            kmutex_unlock(&m->lock);
        struct mm *nx = mm_ring_next_limited(m);
        mm_put(m);
        m = nx;
    }
    mm_put(m);                                   /* NULL-safe */
    return got;
}

/* DDR-1190 A4.10: the top of a syscall, no lock held. An mm the first phase
 * could not lock (a kmutex hand-off left its own thread owning the lock while
 * READY) gives its whole excess here, from its own thread, which may wait for
 * its own lock. At most the excess measured on entry. */
void swap_wset_repay(void) {
    struct mm *mm = current_thread ? current_thread->mm : 0;
    if (!mm || !__atomic_load_n(&mm->wset_owed, __ATOMIC_ACQUIRE))
        return;
    if (!on_disk() || store_full())
        return;                                  /* nothing can be repaid now */
    kmutex_lock(&mm->lock);
    if (__atomic_load_n(&mm->rc_hold, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&mm->uaccess_active, __ATOMIC_ACQUIRE)) {
        kmutex_unlock(&mm->lock);                /* owed stays set */
        return;
    }
    uint64_t hi = __atomic_load_n(&mm->wset_high, __ATOMIC_ACQUIRE);
    uint64_t rss = hi ? wset_resident(mm) : 0;
    uint64_t left = rss > hi ? rss - hi : 0;
    int stop = 0;
    psi_mem_enter();                             /* DDR-1188 A8 M6.1 */
    while (left) {
        unsigned b = left < SWAP_RECLAIM_BATCH ? (unsigned)left : SWAP_RECLAIM_BATCH;
        unsigned got = reclaim_scan(mm, b, &stop);   /* M23c */
        left -= got;
        if (!got || stop)
            break;                               /* nothing taken, or an error */
    }
    psi_mem_leave();
    /* A4.10: a walk that stopped on a full store keeps the debt (the entry
     * test's rule), decided by its own stop reason: another CPU may free a
     * slot before any re-check. A device error (A2.18) or nothing left to
     * take clears it. */
    if (!left || stop != -ENOSPC)
        __atomic_store_n(&mm->wset_owed, 0u, __ATOMIC_RELEASE);
    kmutex_unlock(&mm->lock);
}

static unsigned swap_reclaim_pass(struct mm *own);

/* DDR-1188 A8 M1: a thread in reclaim is stalled on memory. Every caller is
 * the thread that needs the frame (no background reclaimer). */
unsigned swap_reclaim(struct mm *own) {
    if (!on_disk() || store_full())
        return 0;                                /* RAM store, or A2.12: full */
    psi_mem_enter();
    unsigned got = swap_reclaim_pass(own);
    psi_mem_leave();                             /* C18b */
    return got;
}

static unsigned swap_reclaim_pass(struct mm *own) {
    unsigned got = 0, n = mm_ring_count();
    int stop = 0;
    if (mm_wset_count())                         /* A4.2: no limits, no cost */
        got = reclaim_over_limit(own, &stop);    /* M23 */
    if (stop)
        return got;                              /* A4.11: A2.18's one failed write */
    for (unsigned i = 0; i < n && got < SWAP_RECLAIM_BATCH; i++) {
        struct mm *m = mm_ring_next();
        if (!m)
            break;
        int held;
        if (rc_take(m, own, &held))
            got += reclaim_scan(m, SWAP_RECLAIM_BATCH - got, 0);
        if (held && m != own)
            kmutex_unlock(&m->lock);
        mm_put(m);
    }
    return got;
}

/* A2.10: below the low watermark, reclaim before allocating, so the
 * allocations that cannot reclaim (page tables, kernel stacks, buffers) still
 * find frames. Stops at the high watermark or when a pass frees nothing. */
static void swap_wmark(struct mm *own) {
    if (!on_disk() || pmm_free_page_count() >= SWAP_WMARK_LOW)
        return;
    for (unsigned i = 0; i < SWAP_WMARK_PASSES; i++)
        if (pmm_free_page_count() >= SWAP_WMARK_HIGH || !swap_reclaim(own))
            break;
}

/* A2.11: with swap full, reclaim cannot raise free frames, and user memory
 * would drain the reserve. Below the floor a user allocation fails instead. */
/* A2.19: the lowest free-frame count a user-frame allocation has left since
 * the last SWAP_PROBE_MINFREE read (arm J's floor check). */
static uint64_t g_minfree = ~0ull;

static void note_minfree(void) {
    uint64_t fr = pmm_free_page_count();
    uint64_t cur = __atomic_load_n(&g_minfree, __ATOMIC_RELAXED);
    while (fr < cur &&
           !__atomic_compare_exchange_n(&g_minfree, &cur, fr, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

static int below_floor(void) {
    return on_disk() && pmm_free_page_count() < SWAP_WMARK_MIN;
}

void *swap_frame_alloc(struct mm *own) {
    uint64_t fr = pmm_free_page_count();
    uint32_t low = SWAP_WMARK_LOW;               /* one value for both lines */
    if (fr < low) {                              /* DDR-1190 A3.6: clean cache first */
        (void)vfs_pcache_shrink(low + low / 2 - fr);
        tc_shrink();                             /* DDR-1189 A6.3: the LRU text entry */
    }
    swap_wmark(own);
    if (below_floor() && !swap_reclaim(own))
        return 0;
    void *f = ptnode_alloc();
    if (!f && swap_reclaim(own))
        f = ptnode_alloc();
    if (f)
        note_minfree();                          /* A2.19 */
    return f;
}

static void swap_fail_line(uint32_t slot) {
    if (slot < g_nslots) {
        if (g_failed[slot])
            return;
        g_failed[slot] = 1;
    }
    struct tcb *t = current_thread;
    kputs("[swap] integrity FAIL pid=");
    kputdec(t ? t->pid : 0);
    kputs(" slot=");
    kputdec(slot);
    kputs("\r\n");
}

static int swap_in_entry(struct mm *mm, uint64_t va);

/* 1 swapped in, 0 not a swap entry, -EIO tag/slot/read failure, -ENOMEM no frame.
 * DDR-1188 A8 M1: only a real swap entry counts as a memory stall; a fault on
 * a page that was never swapped returns before the count is raised. */
int swap_in_locked(struct mm *mm, uint64_t va) {
    if (!mm)
        return 0;
    uint64_t *pte = sw_leaf(mm->cr3, va & ~0xFFFull);
    if (!pte || (PTE_GET(pte) & SW_PRESENT) || !(PTE_GET(pte) & PTE_SW_SWAP))
        return 0;
    psi_mem_enter();
    int r = swap_in_entry(mm, va);
    psi_mem_leave();
    return r;
}

static int swap_in_entry(struct mm *mm, uint64_t va) {
    if (!mm)
        return 0;
    va &= ~0xFFFull;
    uint64_t *pte = sw_leaf(mm->cr3, va);
    if (!pte)
        return 0;
    uint64_t e = PTE_GET(pte);
    if ((e & SW_PRESENT) || !(e & PTE_SW_SWAP))
        return 0;
    uint32_t slot = (uint32_t)((e & SW_ADDR) >> 12);
    uint8_t tag[AEAD_TAG_LEN];
    int disk = on_disk();
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    int in = slot < g_nslots;
    uint64_t ctr = in ? swap_ctr[slot] : 0;      /* the TRUSTED counter */
    uint64_t sealed = (in && !disk) ? g_sealed[slot] : 0;
    if (in)
        memcpy(tag, g_tag[slot], sizeof tag);
    spin_unlock_irqrestore(&g_swap_lk, fl);
    if (!ctr || (!disk && !sealed)) {
        swap_fail_line(slot);
        return -EIO;
    }
    swap_wmark(mm);                              /* A2.10 */
    if (below_floor() && !swap_reclaim(mm))
        return -ENOMEM;                          /* A2.11: V4, the OOM kill */
    uint64_t frame = pmm_alloc_page();
    if (!frame && swap_reclaim(mm))              /* A2.2 */
        frame = pmm_alloc_page();
    if (!frame)
        return -ENOMEM;                          /* V4: the OOM kill */
    note_minfree();                              /* A2.19 */
    uint8_t nonce[AEAD_NONCE_LEN], aad[12];
    swap_nonce(ctr, nonce);
    swap_aad(slot, ctr, aad);
    int bad;
    if (!disk) {
        bad = aead_open(g_key, nonce, aad, sizeof aad,
                        (const void *)(uintptr_t)sealed, SWAP_PG, tag,
                        (uint8_t *)(uintptr_t)frame) != 0;
    } else {
        kmutex_lock(&g_io_mx);
        bad = disk_io(0, slot, g_iobuf) != 0 ||
              aead_open(g_key, nonce, aad, sizeof aad,
                        (const void *)(uintptr_t)g_iobuf, SWAP_PG, tag,
                        (uint8_t *)(uintptr_t)frame) != 0;
        kmutex_unlock(&g_io_mx);
    }
    if (bad) {
        pmm_free_page(frame);                    /* never mapped: tag first */
        swap_fail_line(slot);
        return -EIO;
    }
    /* A1.5: clear the marker, set present, the new frame; nothing else. */
    PTE_PUT(pte, (e & ~(SW_ADDR | PTE_SW_SWAP)) | (frame & SW_ADDR) | SW_PRESENT);
    sw_invlpg(va);
    slot_free(slot);
    return 1;
}

/* DDR-1190 A1.12 point 13: swap in every swap entry of [lo, hi), which the
 * callers clamp to the mmap arena. Absent PML4/PDPT/PD entries are stepped
 * over whole, so an unmapped stretch costs one step per absent table, not one
 * per page. A2.2: the mm is held against its own reclaim for the whole walk,
 * so a page swapped in early is not evicted again before the walk ends.
 * 0, or the first swap_in_locked error. */
static int swap_walk_locked(struct mm *mm, uint64_t lo, uint64_t hi) {
    uint64_t cr3 = mm->cr3 & SW_ADDR;
    int r = 0;
    __atomic_add_fetch(&mm->rc_hold, 1, __ATOMIC_ACQ_REL);
    for (uint64_t va = lo & ~0xFFFull; va < hi; ) {
        uint64_t *t4 = (uint64_t *)(uintptr_t)cr3;
        uint64_t e4 = PTE_GET(&t4[(va >> 39) & 0x1FF]);
        if (!(e4 & SW_PRESENT) || (e4 & SW_PS)) { va = (va | ((1ull << 39) - 1)) + 1; continue; }
        uint64_t e3 = PTE_GET(&((uint64_t *)(uintptr_t)(e4 & SW_ADDR))[(va >> 30) & 0x1FF]);
        if (!(e3 & SW_PRESENT) || (e3 & SW_PS)) { va = (va | ((1ull << 30) - 1)) + 1; continue; }
        uint64_t e2 = PTE_GET(&((uint64_t *)(uintptr_t)(e3 & SW_ADDR))[(va >> 21) & 0x1FF]);
        if (!(e2 & SW_PRESENT) || (e2 & SW_PS)) { va = (va | ((1ull << 21) - 1)) + 1; continue; }
        r = swap_in_locked(mm, va);
        if (r < 0)
            break;
        r = 0;
        va += SWAP_PG;
    }
    __atomic_sub_fetch(&mm->rc_hold, 1, __ATOMIC_ACQ_REL);
    return r;
}

int swap_prefault_locked(struct mm *mm, uint64_t va, uint64_t len, int writable) {
    (void)writable;
    if (!mm || !len || !__atomic_load_n(&g_live, __ATOMIC_ACQUIRE))
        return 0;
    /* DDR-1190 A1.12 point 12: only the part inside the mmap arena (the one
     * region a swap entry can be in, A1.3) is walked. A span that wraps or
     * leaves the user range is not walked at all: vmm_user_range_ok refuses
     * it next. (Unbounded, va=0 len=SIZE_MAX looped until p wrapped.) */
    if (va + len < va || va < VMM_USER_MIN || va + len > VMM_USER_MAX)
        return 0;
    uint64_t lo = va, hi = va + len;
    if (lo < VMM_MMAP_BASE) lo = VMM_MMAP_BASE;
    if (hi > VMM_MMAP_TOP)  hi = VMM_MMAP_TOP;
    if (lo >= hi)
        return 0;
    int r = swap_walk_locked(mm, lo, hi);
    if (r < 0) {
        /* A1.10 point 4 / A1.12 point 7: uncatchable; the syscall returns
         * -EFAULT and the process ends at syscall exit. */
        sig_raise(current_thread, SIGKILL, 0, SI_KERNEL, 0);
        return r;
    }
    return 0;
}

int swap_user_range_ok_locked(struct mm *mm, uint64_t cr3, uint64_t va,
                              uint64_t len, int writable) {
    if (swap_prefault_locked(mm, va, len, writable) != 0)
        return 0;
    if (vmm_user_range_ok(cr3, va, len, writable))
        return 1;
    if (!writable || !mm)
        return 0;
    /* DDR-1228 D1. A copy may reclaim memory; rc_hold keeps this mm's own
     * pages, the rest of the range included, out of it. */
    __atomic_add_fetch(&mm->rc_hold, 1, __ATOMIC_ACQ_REL);
    vmm_cow_break_range(cr3, va, len);
    __atomic_sub_fetch(&mm->rc_hold, 1, __ATOMIC_ACQ_REL);
    return vmm_user_range_ok(cr3, va, len, 1);
}

/* DDR-1190 A5.3: mlock's prefault. swap_prefault_locked's walk, clamped to
 * the arena, but the error is returned, not answered with SIGKILL: mlock is
 * not a user copy, and a failed lock is the caller's to handle. */
int swap_fault_in_locked(struct mm *mm, uint64_t lo, uint64_t hi) {
    if (!mm || !__atomic_load_n(&g_live, __ATOMIC_ACQUIRE))
        return 0;                                /* no slot in use: no swap entry */
    if (lo < VMM_MMAP_BASE) lo = VMM_MMAP_BASE;
    if (hi > VMM_MMAP_TOP)  hi = VMM_MMAP_TOP;
    return lo < hi ? swap_walk_locked(mm, lo, hi) : 0;
}

/* A1.6: fork's pre-pass. Every swap entry of the arena comes back in. */
int swap_in_all_locked(struct mm *mm) {
    if (!mm || !__atomic_load_n(&g_live, __ATOMIC_ACQUIRE))
        return 0;
    int r = swap_walk_locked(mm, VMM_MMAP_BASE, VMM_MMAP_TOP);
    if (r == -EIO)
        sig_raise(current_thread, SIGKILL, 0, SI_KERNEL, 0);
    return r;
}

/* ---- swap-on (A2.5) -------------------------------------------------------- */
static unsigned order_of(uint64_t bytes) {
    unsigned o = 0;
    while ((4096ull << o) < bytes)
        o++;
    return o;
}

static uint64_t zalloc(uint64_t bytes, unsigned *order) {
    *order = order_of(bytes);
    uint64_t pa = pmm_alloc_pages(*order);
    if (pa)
        memset((void *)(uintptr_t)pa, 0, 4096ull << *order);
    return pa;
}

static long swap_on(void) {
    struct tcb *t = current_thread;
    if (!t || !t->is_sovereign)
        return -EPERM;                           /* global state */
    if (__atomic_load_n(&g_swapon_done, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_live, __ATOMIC_ACQUIRE))
        return -EBUSY;
    uint64_t sec = pmm_alloc_page();
    if (!sec)
        return -ENOMEM;
    int dev = -1;
    uint64_t cap = 0;
    unsigned n = blk_count();
    for (unsigned i = 0; i < n && dev < 0; i++) {
        struct blk_device *bd = blk_get(i);
        if (!bd || bd->capacity_sectors == 0 || blk_read(i, 0, (void *)(uintptr_t)sec, 1) != 0)
            continue;
        struct mbr_part mp[4];
        int k = blk_mbr_parse((const uint8_t *)(uintptr_t)sec, bd->capacity_sectors, mp);
        for (int j = 0; j < k; j++)
            if (mp[j].type == 0x82 && mp[j].count >= SWAP_SECT) {
                dev = blk_part_create(i, mp[j].lba, mp[j].count);
                cap = mp[j].count;
                break;
            }
    }
    pmm_free_page(sec);
    if (dev < 0)
        return -ENODEV;
    uint64_t ns = cap / SWAP_SECT;
    if (ns > SWAP_DISK_SLOTS)
        ns = SWAP_DISK_SLOTS;
    unsigned oc, ot, of, od;
    uint64_t pc = zalloc(ns * 8, &oc), pt = zalloc(ns * AEAD_TAG_LEN, &ot);
    uint64_t pf = zalloc(ns, &of), pd = zalloc(ns * 8, &od);
    uint64_t io = pmm_alloc_page();
    if (!pc || !pt || !pf || !pd || !io) {
        if (pc) pmm_free_pages(pc, oc);
        if (pt) pmm_free_pages(pt, ot);
        if (pf) pmm_free_pages(pf, of);
        if (pd) pmm_free_pages(pd, od);
        if (io) pmm_free_page(io);
        return -ENOMEM;
    }
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    if (g_swapon_done || g_live) {
        spin_unlock_irqrestore(&g_swap_lk, fl);
        pmm_free_pages(pc, oc); pmm_free_pages(pt, ot);
        pmm_free_pages(pf, of); pmm_free_pages(pd, od);
        pmm_free_page(io);
        return -EBUSY;
    }
    swap_ctr = (uint64_t *)(uintptr_t)pc;
    g_tag    = (uint8_t (*)[AEAD_TAG_LEN])(uintptr_t)pt;
    g_failed = (uint8_t *)(uintptr_t)pf;
    g_dctr   = (uint64_t *)(uintptr_t)pd;
    g_nslots = (uint32_t)ns;
    g_hint   = 0;
    g_iobuf  = io;
    g_swapon_done = 1;
    __atomic_store_n(&g_dev, dev, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&g_swap_lk, fl);
    kputs("[swap] on dev=");
    kputdec((uint64_t)dev);
    kputs(" slots=");
    kputdec(ns);
    kputs("\r\n");
    return (long)ns;
}

/* ---- SYS_SWAP_PROBE (NSI 125, A1.12 point 9, A2.5) -------------------------- */

/* The slot of the caller's swapped-out arena page at va; -1 if it is none. */
static long probe_slot(struct tcb *t, uint64_t va) {
    uint64_t *pte = (va >= VMM_MMAP_BASE && va < VMM_MMAP_TOP) ? sw_leaf(t->mm->cr3, va) : 0;
    uint64_t e = pte ? PTE_GET(pte) : 0;
    if ((e & SW_PRESENT) || !(e & PTE_SW_SWAP))
        return -1;
    uint32_t slot = (uint32_t)((e & SW_ADDR) >> 12);
    return slot < g_nslots ? (long)slot : -1;
}

static long probe_corrupt(struct tcb *t, uint64_t va) {
    mm_lock(t);
    long slot = probe_slot(t, va), r = -EINVAL;
    if (slot >= 0 && !on_disk()) {
        uint64_t fl = spin_lock_irqsave(&g_swap_lk);
        if (g_sealed[slot]) {
            ((volatile uint8_t *)(uintptr_t)g_sealed[slot])[0] ^= 0x01;
            r = 0;
        }
        spin_unlock_irqrestore(&g_swap_lk, fl);
    } else if (slot >= 0) {
        /* The slot cannot be freed while we hold the mm lock: only a swap-in,
         * unmap or teardown of this very entry frees it. */
        kmutex_lock(&g_io_mx);
        if (disk_io(0, (uint32_t)slot, g_iobuf) == 0) {
            ((volatile uint8_t *)(uintptr_t)g_iobuf)[0] ^= 0x01;
            r = disk_io(1, (uint32_t)slot, g_iobuf) == 0 ? 0 : -EIO;
        } else {
            r = -EIO;
        }
        kmutex_unlock(&g_io_mx);
    }
    mm_unlock(t);
    return r;
}

static long probe_snap(struct tcb *t, long op, uint64_t va) {
    uint64_t spare = 0;
    if (op == SWAP_PROBE_SNAP && !g_snap.frame && !(spare = pmm_alloc_page()))
        return -ENOMEM;
    mm_lock(t);
    long slot = probe_slot(t, va), r = -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_swap_lk);
    if (spare && !g_snap.frame) { g_snap.frame = spare; spare = 0; }
    int disk = on_disk();
    int io = 0;                                  /* 1: read into keep, 2: write from keep */
    if (slot >= 0 && (disk || g_sealed[slot])) {
        void *keep = (void *)(uintptr_t)g_snap.frame;
        if (op == SWAP_PROBE_SNAP) {
            if (!disk)
                memcpy(keep, (void *)(uintptr_t)g_sealed[slot], SWAP_PG);
            memcpy(g_snap.tag, g_tag[slot], AEAD_TAG_LEN);
            g_snap.dctr = g_dctr[slot];
            g_snap.slot = (uint32_t)slot;
            g_snap.ok = 1;
            io = disk ? 1 : 0;
            r = 0;
        } else if (g_snap.ok && g_snap.slot != (uint32_t)slot) {
            r = -EAGAIN;                         /* a replay is into the SAME slot */
        } else if (g_snap.ok) {
            if (!disk)
                memcpy((void *)(uintptr_t)g_sealed[slot], keep, SWAP_PG);
            memcpy(g_tag[slot], g_snap.tag, AEAD_TAG_LEN);
            g_dctr[slot] = g_snap.dctr;
            io = disk ? 2 : 0;
            r = 0;
        }
    }
    spin_unlock_irqrestore(&g_swap_lk, fl);
    if (io) {                                    /* the disk half, outside the spinlock */
        kmutex_lock(&g_io_mx);
        if (disk_io(io == 2, (uint32_t)slot, g_snap.frame) != 0)
            r = -EIO;
        kmutex_unlock(&g_io_mx);
    }
    mm_unlock(t);
    if (spare)
        pmm_free_page(spare);
    return r;
}

/* A2.17 arm C2: read every disk slot. A slot is written if any word is
 * nonzero, and a hit if its first 16 bytes are the caller's pattern: disk_io
 * moves whole slot-aligned pages, so a page in clear starts its slot. The I/O
 * mutex is held for one slot at a time. (hits << 32) | written, or -errno. */
static long probe_scan(uint64_t upat) {
    struct tcb *t = current_thread;
    if (!t || !t->is_sovereign)
        return -EPERM;
    if (!on_disk())
        return -ENODEV;
    uint8_t pat[16];
    if (copyin(pat, (const void __user *)(uintptr_t)upat, sizeof pat) < 0)
        return -EFAULT;
    uint64_t hits = 0, written = 0;
    for (uint32_t slot = 0; slot < g_nslots; slot++) {
        kmutex_lock(&g_io_mx);
        int bad = disk_io(0, slot, g_iobuf) != 0;
        const uint64_t *w = (const uint64_t *)(uintptr_t)g_iobuf;
        int nz = 0;
        for (uint32_t i = 0; !bad && i < SWAP_PG / 8 && !nz; i++)
            nz = w[i] != 0;
        int hit = !bad && memcmp((const void *)(uintptr_t)g_iobuf, pat, sizeof pat) == 0;
        kmutex_unlock(&g_io_mx);
        if (bad)
            return -EIO;
        written += (uint64_t)nz;
        hits += (uint64_t)hit;
    }
    return (long)((hits << 32) | written);
}

/* DDR-1230: one turn of reclaim's ring. Each other address space is taken as
 * swap_reclaim_pass takes it and held for one tick, as while one of its pages
 * goes to the disk. Nothing is scanned: page tables that are replaced
 * meanwhile are only counted. */
static spinlock_t g_hold_lk;
static long probe_hold(struct mm *own) {
    uint64_t took = 0, moved = 0;
    unsigned n = mm_ring_count();
    for (unsigned i = 0; i < n; i++) {
        struct mm *m = mm_ring_next();
        if (!m)
            break;
        int held;
        if (rc_take(m, own, &held) && m != own) {
            uint64_t was = __atomic_load_n(&m->cr3, __ATOMIC_ACQUIRE);
            volatile int never = 0;
            uint64_t fl = spin_lock_irqsave(&g_hold_lk);
            (void)sched_block_timeout(&g_hold_lk, &never, 1);
            spin_unlock_irqrestore(&g_hold_lk, fl);
            took++;
            moved += __atomic_load_n(&m->cr3, __ATOMIC_ACQUIRE) != was;
        }
        if (held && m != own)
            kmutex_unlock(&m->lock);
        mm_put(m);
    }
    return (long)((took << 32) | moved);
}

static long sys_swap_probe(long a_op, long a_va, long a_len, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (!t || !t->mm)
        return -EPERM;
    uint64_t va = (uint64_t)a_va & ~0xFFFull;
    long r = 0;
    switch (a_op) {
    case SWAP_PROBE_EVICT:
        mm_lock(t);
        r = swap_evict_locked(t->mm, va);
        mm_unlock(t);
        if (r == SWAP_SKIPPED_PINNED)
            kputs("[swap] evict skipped=pinned\r\n");
        return r;
    case SWAP_PROBE_PIN:
        return uaccess_pin((const void __user *)(uintptr_t)a_va, (size_t)a_len, 1);
    case SWAP_PROBE_UNPIN:
        uaccess_unpin();
        return 0;
    case SWAP_PROBE_CORRUPT:
        return probe_corrupt(t, va);
    case SWAP_PROBE_SNAP:
    case SWAP_PROBE_RESTORE:
        return probe_snap(t, a_op, va);
    case SWAP_PROBE_COUNT:
        return (long)count_get(t->mm->cr3 & SW_ADDR, va);
    case SWAP_PROBE_STATE: {
        mm_lock(t);
        uint64_t *pte = sw_leaf(t->mm->cr3, va);
        r = (pte && !(PTE_GET(pte) & SW_PRESENT) && (PTE_GET(pte) & PTE_SW_SWAP)) ? 1 : 0;
        mm_unlock(t);
        return r;
    }
    case SWAP_PROBE_SWAPON:
        return swap_on();
    case SWAP_PROBE_INUSE:
        return (long)__atomic_load_n(&g_live, __ATOMIC_ACQUIRE);
    case SWAP_PROBE_WATCH:
        return count_watch(t->mm->cr3 & SW_ADDR, va);
    case SWAP_PROBE_SCAN:
        return probe_scan((uint64_t)a_va);
    case SWAP_PROBE_MINFREE:
        if (!t->is_sovereign)
            return -EPERM;
        return (long)__atomic_exchange_n(&g_minfree, ~0ull, __ATOMIC_RELAXED);
    case SWAP_PROBE_HUGE:                        /* DDR-1190 A6.3: own mm, read-only */
        if (va < VMM_MMAP_BASE || va >= VMM_MMAP_TOP)
            return -EINVAL;                      /* A6.8: never the kernel's tables (M24j) */
        mm_lock(t);
        r = vmm_huge_state(t->mm->cr3, va);
        mm_unlock(t);
        return r;
    case SWAP_PROBE_SAMEFRAME: {                 /* DDR-1189 A6.4: own mm, read-only */
        if (!probe_enabled("dynlink"))
            return -EPERM;                       /* not on an installed system */
        uint64_t vb = (uint64_t)a_len & ~0xFFFull;
        if (va < USER_PIE_BASE || va >= VMM_MMAP_TOP || vb < USER_PIE_BASE || vb >= VMM_MMAP_TOP)
            return -EINVAL;                      /* user text and mmap space only */
        mm_lock(t);
        uint64_t *p1 = sw_leaf(t->mm->cr3, va), *p2 = sw_leaf(t->mm->cr3, vb);
        if (!p1 || !p2 || !(*p1 & SW_PRESENT) || !(*p2 & SW_PRESENT))
            r = -EFAULT;
        else
            r = (*p1 & SW_ADDR) == (*p2 & SW_ADDR);
        mm_unlock(t);
        return r;
    }
    case SWAP_PROBE_HOLD:
        if (!probe_enabled("argv"))
            return -EPERM;                       /* not on an installed system */
        return a_va == 1 ? (long)exec_overlaps() : probe_hold(t->mm);
    default:
        return -EINVAL;
    }
}

/* ---- SYS_MEM_SOFTLIMIT (NSI 129, DDR-1190 A4.4) ---------------------------- */
static long sys_mem_softlimit(long a_pid, long a_bytes, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (!t || !t->mm)
        return -EPERM;
    if (a_pid != 0)
        return -EPERM;                           /* M23b: own process only (C2.2) */
    if (a_bytes < 0)
        return -EINVAL;
    mm_lock(t);
    mm_wset_set(t->mm, (uint64_t)a_bytes / SWAP_PG);
    mm_unlock(t);
    return 0;
}

void swap_register(void) {
    syscall_register(SYS_SWAP_PROBE, sys_swap_probe);
    syscall_register(SYS_MEM_SOFTLIMIT, sys_mem_softlimit);
}
