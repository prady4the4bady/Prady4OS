/* kernel/drivers/nvme/nvme.c — NVMe driver (DDR-765 bring-up + DDR-766 block I/O).
 *
 * Detects one NVMe controller (PCIe class 0x01 / subclass 0x08), maps BAR0
 * uncached, enables the controller, and stands up an admin queue to run Identify
 * Controller + Identify Namespace (DDR-765). DDR-766 then creates one I/O queue
 * pair and registers the namespace as a generic block device ("nvme0"), with a
 * boot self-test that round-trips a scratch LBA.
 *
 * DDR-1241: an I/O request sleeps until the MSI-X interrupt. Up to eight are in
 * flight, each in a slot with its own buffer, all under one lock. The admin queue
 * is polled, and so is I/O until nvme_init returns, because the boot thread must
 * not sleep; every such wait is bounded. PMM pages are page-aligned and
 * identity-mapped (phys == pointer), so a page's address is its DMA address too.
 */
#include "nvme.h"
#include "power.h"
#include "../fwcfg/fwcfg.h"   /* testdisks(): DDR-1224 */
#include "pcie.h"
#include "vmm.h"
#include "pmm.h"
#include "blk.h"
#include "console.h"
#include "irq.h"        /* DDR-774b: msix_register */
#include "lapic.h"      /* DDR-774b: lapic_id for the MSI-X message address */
#include "rgroup.h"     /* DDR-1225 P5a: who read this */
#include "sched.h"      /* DDR-1241: sched_block_timeout */
#include "spinlock.h"
#include "errno.h"
#include "string.h"
#include "vdso_page.h"   /* ktime_mono_ns */

/* BAR0-relative controller registers (NVMe 1.x). */
#define NVME_CAP   0x00      /* u64: MQES[15:0], DSTRD[35:32], TO[31:24] */
#define NVME_VS    0x08
#define NVME_CC    0x14
#define NVME_CSTS  0x1C
#define NVME_AQA   0x24
#define NVME_ASQ   0x28      /* u64 */
#define NVME_ACQ   0x30      /* u64 */
#define NVME_DBBASE 0x1000   /* doorbell array base */

#define CC_EN      (1u << 0)
#define CC_SHN        (3u << 14)       /* shutdown notification */
#define CC_SHN_NORMAL (1u << 14)
#define CSTS_SHST      (3u << 2)
#define CSTS_SHST_DONE (2u << 2)
#define CSTS_RDY   (1u << 0)

/* Admin + I/O queues are 64 entries — one 4 KiB page holds both the 64-byte SQ
 * entries and the 16-byte CQ entries. AQA / Create-Queue sizes encode depth-1. */
#define Q_DEPTH    64
#define IO_QID     1

/* Distinct high-VA window for the NVMe BAR (virtio's map_bar uses a different
 * base). Two pages cover the register block + the doorbells at 0x1000. */
#define NVME_BAR_VBASE 0xFFFFD20000000000ull
#define NVME_BAR_MAP   0x2000u

/* DDR-774b: MSI-X. The table's BAR index + offset are runtime values, so it gets
 * its own 2-page uncached window rather than growing the BAR0 register mapping
 * (2 pages because the table offset is only 8-byte aligned by spec, so a 16-byte
 * entry can straddle a page). Vector 50 is free — DDR-771 moved virtio-blk to
 * 56-63, and idt.c gates 0-63 with MSIX_VEC_COUNT=14 covering 50-63. */
#define NVME_MSIX_VBASE 0xFFFFD21000000000ull
#define NVME_MSIX_MAP   0x2000u
#define NVME_MSIX_VEC   50u
/* DDR-774c: Create I/O CQ CDW11[31:16] "Interrupt Vector" is an INDEX INTO THE
 * MSI-X TABLE, not the x86 interrupt vector. We program table entry 0 (whose
 * message-data field carries x86 vector NVME_MSIX_VEC), so the IV field must be
 * 0. Passing the x86 vector here (the DDR-774b bug) pointed the controller at an
 * unprogrammed, masked table entry — hence irqs=0. */
#define NVME_MSIX_ENTRY 0u

/* NVMe submission-queue entry (64 bytes). We fill only the fields admin/NVM
 * commands need (opcode/CID, NSID, PRP1, CDW10..12). */
struct nvme_sqe {
    uint32_t cdw0;      /* opcode[7:0] | fuse[9:8] | psdt[15:14] | CID[31:16] */
    uint32_t nsid;
    uint64_t rsvd2;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
};

struct nvme_cqe {
    uint32_t cdw0;
    uint32_t rsvd;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;    /* bit0 = phase; bits 15:1 = status field */
};

struct nvme_queue {
    struct nvme_sqe *sq;
    struct nvme_cqe *cq;
    uint16_t sq_tail;
    uint16_t cq_head;
    uint8_t  phase;     /* expected phase bit for the next CQE */
    uint16_t qid;
};

/* DDR-1241 §2. A slot's number is its command's CID. */
#define NVME_NSLOT      8u
#define NVME_SLOT_ORDER 3u                     /* 8 pages: 32 KiB */
#define NVME_SLOT_PAGES (1u << NVME_SLOT_ORDER)
#define NVME_SLOT_LBAS  (NVME_SLOT_PAGES * (PAGE_SIZE / 512u))
#define NVME_WAIT_TICKS 500u                   /* a request, or a wait for a slot */
#define NVME_PIECE      100u                   /* then look at the queue by hand */

enum { SLOT_FREE, SLOT_HELD, SLOT_SENT, SLOT_LATE };   /* LATE: its caller gave up */

struct nvme_slot {
    int          state;
    volatile int done;
    uint16_t     status;
    uint8_t      psi;                          /* counted in g_psi_io_wait */
    struct tcb  *waiter;
    uint64_t     buf;                          /* NVME_SLOT_PAGES pages, for good */
    uint64_t     list;                         /* PRP list: pages 1 and up of buf */
};

/* One thread waiting for a slot; lies on its stack, linked under the lock. */
struct nvme_want {
    struct nvme_want *next;
    struct tcb       *t;
    volatile int      got;                     /* slot + 1 */
};

struct nvme {
    volatile uint8_t *bar;
    uint32_t dstrd;                 /* doorbell stride shift from CAP */
    struct nvme_queue admin;
    struct nvme_queue io;
    uint16_t cid;
    uint8_t  ready;                 /* controller enabled + Identify done */
    uint8_t  io_ready;              /* I/O queue up + registered */
    /* DDR-1241: everything from here to `stray`, and queue io, under lk. */
    spinlock_t lk;
    struct nvme_slot slot[NVME_NSLOT];
    unsigned nslot;
    struct nvme_want *want_head, *want_tail;
    uint32_t inflight, peak;
    uint32_t by_irq, by_hand, tmo, late, stray;
    uint32_t max_lbas;              /* one command: the slot, or the controller's MDTS */
    uint8_t  msix;
    uint8_t  can_sleep;             /* nvme_init has returned */
    volatile uint32_t *msix_entry;  /* its vector control is [3] */
    uint8_t  bus, dev, func, msix_cap;
    uint64_t nsze;                  /* namespace size in LBAs */
    uint32_t lba_bytes;             /* logical block size */
    char     model[41];
    struct blk_device bd;
};

static struct nvme g_nvme;          /* single controller this slice */

static volatile uint32_t g_nvme_irqs;
static uint32_t nvme_reap(struct nvme *n);

/* The LAPIC EOI is done by the MSI-X dispatch in idt.c. */
static void nvme_msix_isr(void) {
    struct nvme *n = &g_nvme;
    uint64_t fl = spin_lock_irqsave(&n->lk);
    g_nvme_irqs++;
    n->by_irq += nvme_reap(n);
    spin_unlock_irqrestore(&n->lk, fl);
}

/* Physical base of BAR `idx` (handles a 64-bit memory BAR), or 0. */
static uint64_t nvme_bar_base(uint8_t bus, uint8_t dev, uint8_t func, uint8_t idx) {
    uint16_t off = (uint16_t)(0x10 + idx * 4);
    uint32_t lo = pcie_read32(bus, dev, func, off);
    if (((lo >> 1) & 3) == 2) {                     /* 64-bit memory BAR */
        uint32_t hi = pcie_read32(bus, dev, func, (uint16_t)(off + 4));
        return (uint64_t)(lo & 0xFFFFFFF0u) | ((uint64_t)hi << 32);
    }
    return lo & 0xFFFFFFF0u;
}

static void nvme_msix_on(struct nvme *n) {
    pcie_msix_program(n->bus, n->dev, n->func, n->msix_cap, n->msix_entry,
                      (uint8_t)NVME_MSIX_VEC, lapic_id());
    pcie_intx_disable(n->bus, n->dev, n->func);
}

/* Locate, map and program the controller's MSI-X entry 0 for NVME_MSIX_VEC.
 * Returns 0 on success. */
static int nvme_msix_setup(struct nvme *n, uint8_t bus, uint8_t dev, uint8_t func) {
    uint8_t bir; uint32_t table_off;
    uint8_t cap = pcie_msix_find(bus, dev, func, &bir, &table_off);
    if (!cap)
        return -1;
    uint64_t bbase = nvme_bar_base(bus, dev, func, bir);
    if (!bbase)
        return -1;

    uint64_t page = (bbase + table_off) & ~(uint64_t)(PAGE_SIZE - 1);
    for (uint32_t off = 0; off < NVME_MSIX_MAP; off += PAGE_SIZE)
        vmm_map(NVME_MSIX_VBASE + off, page + off, VMM_RW | VMM_PCD);
    volatile uint32_t *entry0 =
        (volatile uint32_t *)(uintptr_t)(NVME_MSIX_VBASE + ((bbase + table_off) & (PAGE_SIZE - 1)));

    msix_register(NVME_MSIX_VEC, nvme_msix_isr);
    n->msix_entry = entry0;
    n->msix_cap = cap;
    nvme_msix_on(n);
    return 0;
}

static inline uint32_t rd32(struct nvme *n, uint32_t off) {
    return *(volatile uint32_t *)(n->bar + off);
}
static inline void wr32(struct nvme *n, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(n->bar + off) = v;
}
static inline uint64_t rd64(struct nvme *n, uint32_t off) {
    return *(volatile uint64_t *)(n->bar + off);
}
/* ASQ/ACQ as two 32-bit writes — controllers may latch lo then hi. */
static inline void wr64(struct nvme *n, uint32_t off, uint64_t v) {
    *(volatile uint32_t *)(n->bar + off)     = (uint32_t)v;
    *(volatile uint32_t *)(n->bar + off + 4) = (uint32_t)(v >> 32);
}

/* Doorbell offsets for a queue (2*qid = SQ tail, 2*qid+1 = CQ head). */
static inline uint32_t sq_db(struct nvme *n, uint16_t qid) {
    return NVME_DBBASE + (2u * qid) * (4u << n->dstrd);
}
static inline uint32_t cq_db(struct nvme *n, uint16_t qid) {
    return NVME_DBBASE + (2u * qid + 1u) * (4u << n->dstrd);
}

static void zero_page(void *p) {
    uint64_t *q = (uint64_t *)p;
    for (unsigned i = 0; i < PAGE_SIZE / sizeof(uint64_t); i++)
        q[i] = 0;
}

/* Bounded busy-wait for (rd32(reg) & mask) == want. 0 on success, -1 timeout.
 * Independent of the timer (may not be ticking here). */
static int wait_reg(struct nvme *n, uint32_t reg, uint32_t mask, uint32_t want) {
    for (uint64_t i = 0; i < 50000000ull; i++) {
        if ((rd32(n, reg) & mask) == want)
            return 0;
        __asm__ volatile("pause");
    }
    return -1;
}

/* Write one command and ring the doorbell. The I/O queue: lk held. It cannot be
 * full, there are fewer slots than entries. */
static void nvme_send(struct nvme *n, struct nvme_queue *q, uint16_t cid, uint8_t opcode,
                      uint32_t nsid, uint64_t prp1, uint64_t prp2,
                      uint32_t cdw10, uint32_t cdw11, uint32_t cdw12) {
    struct nvme_sqe *e = &q->sq[q->sq_tail];
    memset(e, 0, sizeof *e);
    e->cdw0  = (uint32_t)opcode | ((uint32_t)cid << 16);
    e->nsid  = nsid;
    e->prp1  = prp1;
    e->prp2  = prp2;
    e->cdw10 = cdw10;
    e->cdw11 = cdw11;
    e->cdw12 = cdw12;
    q->sq_tail = (uint16_t)((q->sq_tail + 1) % Q_DEPTH);
    __asm__ volatile("" ::: "memory");                 /* the entry before the doorbell */
    wr32(n, sq_db(n, q->qid), q->sq_tail);
}

/* The next completion of q, or 0. The caller rings the head doorbell. */
static int nvme_next(struct nvme_queue *q, uint16_t *cid, uint16_t *status) {
    volatile struct nvme_cqe *c = &q->cq[q->cq_head];
    uint16_t st = c->status;
    if ((st & 1) != q->phase)
        return 0;
    *cid = c->cid;
    *status = (uint16_t)(st >> 1);                     /* strip phase bit */
    q->cq_head = (uint16_t)((q->cq_head + 1) % Q_DEPTH);
    if (q->cq_head == 0)
        q->phase ^= 1;                                 /* wrapped: toggle phase */
    return 1;
}

/* One admin command, polled: only one thread sends them, at boot or after a
 * suspend. The CQE
 * status field (0 = success), or 0xFFFF when nothing came. */
static uint16_t nvme_admin(struct nvme *n, uint8_t opcode, uint32_t nsid, uint64_t prp1,
                           uint32_t cdw10, uint32_t cdw11) {
    uint16_t cid, status;
    nvme_send(n, &n->admin, n->cid++, opcode, nsid, prp1, 0, cdw10, cdw11, 0);
    for (uint64_t i = 0; i < 50000000ull; i++) {
        if (nvme_next(&n->admin, &cid, &status)) {
            wr32(n, cq_db(n, 0), n->admin.cq_head);
            return status;
        }
        __asm__ volatile("pause");
    }
    return 0xFFFF;
}

/* DDR-1241 §2: hand a slot straight to the oldest waiter, or free it. lk held. */
static void slot_put(struct nvme *n, unsigned s) {
    struct nvme_want *w = n->want_head;
    if (w) {
        n->want_head = w->next;
        if (!n->want_head)
            n->want_tail = 0;
        n->slot[s].state = SLOT_HELD;
        w->got = (int)s + 1;
        sched_unblock(w->t);
        return;
    }
    n->slot[s].state = SLOT_FREE;
    n->inflight--;
}

/* A slot for the caller, or -EIO after NVME_WAIT_TICKS. */
static int slot_get(struct nvme *n) {
    uint64_t fl = spin_lock_irqsave(&n->lk);
    for (unsigned s = 0; s < n->nslot; s++) {
        if (n->slot[s].state == SLOT_FREE) {
            n->slot[s].state = SLOT_HELD;
            if (++n->inflight > n->peak)
                n->peak = n->inflight;
            spin_unlock_irqrestore(&n->lk, fl);
            return (int)s;
        }
    }
    if (!n->can_sleep) {                               /* boot: nobody else has one */
        spin_unlock_irqrestore(&n->lk, fl);
        return -EIO;
    }
    struct nvme_want w = { 0, current_thread, 0 };
    if (n->want_tail)
        n->want_tail->next = &w;
    else
        n->want_head = &w;
    n->want_tail = &w;
    uint64_t end = g_ticks + NVME_WAIT_TICKS;
    while (!w.got && g_ticks < end)
        (void)sched_block_timeout(&n->lk, &w.got, end - g_ticks);
    if (!w.got) {
        struct nvme_want *p = 0, *e = n->want_head;
        while (e != &w) {
            p = e;
            e = e->next;
        }
        if (p)
            p->next = w.next;
        else
            n->want_head = w.next;
        if (n->want_tail == &w)
            n->want_tail = p;
    }
    spin_unlock_irqrestore(&n->lk, fl);
    return w.got ? w.got - 1 : -EIO;
}

/* The request no longer waits for the disk, one way or the other. lk held. */
static void slot_unpsi(struct nvme_slot *sl) {
    if (sl->psi)
        __atomic_sub_fetch(&g_psi_io_wait, 1, __ATOMIC_RELAXED);
    sl->psi = 0;
}

/* Walk the I/O completion queue. How many requests it finished. lk held. */
static uint32_t nvme_reap(struct nvme *n) {
    uint32_t seen = 0, fin = 0;
    uint16_t cid, status;
    while (nvme_next(&n->io, &cid, &status)) {
        struct nvme_slot *sl = cid < n->nslot ? &n->slot[cid] : 0;
        seen++;
        if (sl && sl->state == SLOT_SENT) {
            sl->state = SLOT_HELD;
            sl->status = status;
            slot_unpsi(sl);
            sl->done = 1;
            if (sl->waiter)
                sched_unblock(sl->waiter);
            fin++;
        } else if (sl && sl->state == SLOT_LATE) {
            n->late++;
            slot_put(n, cid);
        } else {
            n->stray++;
        }
    }
    if (seen)
        wr32(n, cq_db(n, IO_QID), n->io.cq_head);
    return fin;
}

/* Send slot s's command and wait. 0, -1 when the disk refused it, -EIO when no
 * answer came in time: then the slot is the disk's until the answer comes. */
static int slot_run(struct nvme *n, unsigned s, uint8_t opcode, uint64_t prp1,
                    uint64_t prp2, uint64_t lba, uint32_t cdw12) {
    struct nvme_slot *sl = &n->slot[s];
    uint64_t fl = spin_lock_irqsave(&n->lk);
    sl->state = SLOT_SENT;
    sl->done = 0;
    sl->waiter = n->can_sleep ? current_thread : 0;
    sl->psi = n->can_sleep && opcode == 0x02;
    if (sl->psi)
        __atomic_add_fetch(&g_psi_io_wait, 1, __ATOMIC_RELAXED);
    nvme_send(n, &n->io, (uint16_t)s, opcode, 1, prp1, prp2,
              (uint32_t)lba, (uint32_t)(lba >> 32), cdw12);

    if (!n->can_sleep) {
        for (uint64_t i = 0; i < 50000000ull && !sl->done; i++) {
            (void)nvme_reap(n);
            spin_unlock_irqrestore(&n->lk, fl);        /* let the interrupt in */
            __asm__ volatile("pause");
            fl = spin_lock_irqsave(&n->lk);
        }
    } else {
        uint64_t end = g_ticks + NVME_WAIT_TICKS;
        while (!sl->done && g_ticks < end) {
            int r = sched_block_timeout(&n->lk, &sl->done, n->msix ? NVME_PIECE : 1);
            if (r == -ETIMEDOUT)
                n->by_hand += nvme_reap(n);            /* the interrupt was lost */
        }
    }
    int r;
    sl->waiter = 0;
    if (sl->done) {
        r = sl->status ? -1 : 0;
    } else {
        sl->state = SLOT_LATE;
        slot_unpsi(sl);
        n->tmo++;
        r = -EIO;
    }
    spin_unlock_irqrestore(&n->lk, fl);
    if (r == -EIO) {
        kline k; kline_init(&k);
        kline_s(&k, "[nvme] no answer, lba=");
        kline_d(&k, lba);
        kline_s(&k, "\r\n"); kline_emit(&k);
    }
    return r;
}

static void slot_release(struct nvme *n, unsigned s) {
    uint64_t fl = spin_lock_irqsave(&n->lk);
    slot_put(n, s);
    spin_unlock_irqrestore(&n->lk, fl);
}

static void queue_empty(struct nvme_queue *q) {
    zero_page(q->sq);
    zero_page(q->cq);
    q->sq_tail = 0;
    q->cq_head = 0;
    q->phase = 1;                       /* CQEs start phase 0 → first pass sets 1 */
}

/* Allocate + init a queue's SQ/CQ pages. Returns 0 on success, -1 on no memory. */
static int queue_alloc(struct nvme_queue *q, uint16_t qid) {
    uint64_t sq_phys = pmm_alloc_page();
    uint64_t cq_phys = pmm_alloc_page();
    if (!sq_phys || !cq_phys)
        return -1;
    q->sq = (struct nvme_sqe *)(uintptr_t)sq_phys;
    q->cq = (struct nvme_cqe *)(uintptr_t)cq_phys;
    q->qid = qid;
    queue_empty(q);
    return 0;
}

/* The slots' memory. How many slots there are. */
static unsigned slots_alloc(struct nvme *n) {
    for (n->nslot = 0; n->nslot < NVME_NSLOT; n->nslot++) {
        struct nvme_slot *sl = &n->slot[n->nslot];
        sl->buf = pmm_alloc_pages(NVME_SLOT_ORDER);
        sl->list = sl->buf ? pmm_alloc_page() : 0;
        if (!sl->list) {
            if (sl->buf)
                pmm_free_pages(sl->buf, NVME_SLOT_ORDER);
            break;
        }
        for (unsigned i = 1; i < NVME_SLOT_PAGES; i++)
            ((uint64_t *)(uintptr_t)sl->list)[i - 1] = sl->buf + (uint64_t)i * PAGE_SIZE;
    }
    return n->nslot;
}

/* Read (0x02) or write (0x01) `sectors` 512-byte LBAs, through the slot's buffer:
 * the disk never sees the caller's memory (DDR-1241 §1 D4). */
static int nvme_io(struct nvme *n, int is_write, uint64_t lba,
                   uint64_t buf_phys, uint32_t sectors) {
    if (!n->io_ready)
        return -1;
    while (sectors) {
        uint32_t this = sectors > n->max_lbas ? n->max_lbas : sectors;
        uint32_t nbytes = this * 512u;
        int s = slot_get(n);
        if (s < 0)
            return s;
        struct nvme_slot *sl = &n->slot[s];
        void *mine = (void *)(uintptr_t)sl->buf, *his = (void *)(uintptr_t)buf_phys;
        if (is_write)
            memcpy(mine, his, nbytes);
        uint64_t prp2 = nbytes <= PAGE_SIZE ? 0
                      : nbytes <= 2 * PAGE_SIZE ? sl->buf + PAGE_SIZE : sl->list;
        int r = slot_run(n, (unsigned)s, is_write ? 0x01 : 0x02, sl->buf, prp2,
                         lba, this - 1);
        if (r == -EIO)
            return r;                                  /* the slot is not ours */
        if (r == 0 && !is_write)
            memcpy(his, mine, nbytes);
        slot_release(n, (unsigned)s);
        if (r)
            return r;
        buf_phys += nbytes;
        lba      += this;
        sectors  -= this;
    }
    return 0;
}

/* DDR-1143 §10.2: NVM Flush (opcode 0x00), NSID 1, no data pointer. */
static int nvme_bd_flush(struct blk_device *bd) {
    struct nvme *n = (struct nvme *)bd->drv;
    if (!n->io_ready)
        return -1;
    int s = slot_get(n);
    if (s < 0)
        return s;
    int r = slot_run(n, (unsigned)s, 0x00, 0, 0, 0, 0);
    if (r != -EIO)
        slot_release(n, (unsigned)s);
    return r ? -1 : 0;
}

static int nvme_bd_read(struct blk_device *bd, uint64_t lba, void *buf, uint32_t count) {
    int r = nvme_io((struct nvme *)bd->drv, 0, lba, (uint64_t)(uintptr_t)buf, count);
    if (r == 0)
        rg_io_charge((uint64_t)count * 512);      /* DDR-1225 §12.3 */
    return r;
}
static int nvme_bd_write(struct blk_device *bd, uint64_t lba, const void *buf, uint32_t count) {
    return nvme_io((struct nvme *)bd->drv, 1, lba, (uint64_t)(uintptr_t)buf, count);
}

/* Round-trip a scratch region through the I/O path (DDR-766 gate): write a known
 * pattern to LBA 100 (8 sectors = one 4 KiB page), read it back, and verify. Uses
 * the dedicated nvme.img — never the boot/FAT/SFS disks. DDR-1224: only when the
 * disks are marked as test fixtures; it writes LBAs 100 to 139. */
#define NVME_SELFTEST_LBA 100u
static void nvme_rw_selftest(struct nvme *n) {
    uint64_t wp = pmm_alloc_page();
    uint64_t rp = pmm_alloc_page();
    if (!wp || !rp) {
        if (wp) pmm_free_page(wp);
        if (rp) pmm_free_page(rp);
        return;
    }
    uint32_t *w = (uint32_t *)(uintptr_t)wp;
    uint32_t *r = (uint32_t *)(uintptr_t)rp;
    for (unsigned i = 0; i < PAGE_SIZE / 4; i++) {
        w[i] = 0xA5000000u + i;
        r[i] = 0;
    }
    int ok = nvme_io(n, 1, NVME_SELFTEST_LBA, wp, 8) == 0 &&
             nvme_io(n, 0, NVME_SELFTEST_LBA, rp, 8) == 0;
    if (ok) {
        for (unsigned i = 0; i < PAGE_SIZE / 4; i++) {
            if (r[i] != w[i]) { ok = 0; break; }
        }
    }
    kputs(ok ? "PRADYOS_NVME_RW_OK\r\n" : "PRADYOS_NVME_RW_FAIL\r\n");
    pmm_free_page(wp);
    pmm_free_page(rp);

    /* DDR-772: 16 KiB (4-page) round-trip — through a PRP list, in one command
     * if the controller takes 16 KiB. */
    uint64_t wq = pmm_alloc_pages(2);   /* 16 KiB contiguous */
    uint64_t rq = pmm_alloc_pages(2);
    if (wq && rq) {
        uint32_t *wl = (uint32_t *)(uintptr_t)wq;
        uint32_t *rl = (uint32_t *)(uintptr_t)rq;
        for (unsigned i = 0; i < (4 * PAGE_SIZE) / 4; i++) { wl[i] = 0x5EED0000u + i; rl[i] = 0; }
        int pok = nvme_io(n, 1, NVME_SELFTEST_LBA + 8, wq, 32) == 0 &&
                  nvme_io(n, 0, NVME_SELFTEST_LBA + 8, rq, 32) == 0;
        if (pok)
            for (unsigned i = 0; i < (4 * PAGE_SIZE) / 4; i++)
                if (rl[i] != wl[i]) { pok = 0; break; }
        kputs(pok ? "PRADYOS_NVME_PRP_OK\r\n" : "PRADYOS_NVME_PRP_FAIL\r\n");
    }
    if (wq) pmm_free_pages(wq, 2);
    if (rq) pmm_free_pages(rq, 2);
}

/* DDR-1224: the disk is not ours to write. One read of the same sectors. */
static void nvme_ro_selftest(struct nvme *n) {
    uint64_t rp = pmm_alloc_page();
    if (!rp)
        return;
    kputs(nvme_io(n, 0, NVME_SELFTEST_LBA, rp, 8) == 0
          ? "[nvme] read OK, write test skipped: no test disks\r\n"
          : "[nvme] read failed, write test skipped: no test disks\r\n");
    pmm_free_page(rp);
}

static void nvme_selftest(struct nvme *n) {
    if (testdisks())
        nvme_rw_selftest(n);
    else
        nvme_ro_selftest(n);

    /* DDR-1143 §10.2: the controller must accept an NVM Flush. */
    kputs(nvme_bd_flush(&n->bd) == 0 ? "PRADYOS_NVME_FLUSH_OK\r\n"
                                     : "PRADYOS_NVME_FLUSH_FAIL\r\n");

    /* DDR-774c (c-1): prove MSI-X completions are actually DELIVERED. I/O is
     * polled at boot, so the final command's interrupt may still be in flight
     * when we get here — settle with a BOUNDED spin (S2) so the assertion is
     * deterministic rather than timing-dependent. Every earlier command's
     * interrupt has long since been raised, so this normally exits immediately. */
    for (uint64_t i = 0; i < 1000000ull && g_nvme_irqs == 0; i++)
        __asm__ volatile("pause");
    kputs("[nvme] irqs="); kputdec(g_nvme_irqs); kputs("\r\n");
    kputs(g_nvme_irqs ? "PRADYOS_NVME_IRQ_OK\r\n" : "PRADYOS_NVME_IRQ_FAIL\r\n");
}

/* Clear EN, wait for RDY=0. */
static int nvme_off(struct nvme *n) {
    wr32(n, NVME_CC, rd32(n, NVME_CC) & ~CC_EN);
    return wait_reg(n, NVME_CSTS, CSTS_RDY, 0);
}

/* The controller is off: give it the admin queue and enable it. */
static int nvme_on(struct nvme *n) {
    wr32(n, NVME_AQA, ((Q_DEPTH - 1) << 16) | (Q_DEPTH - 1));
    wr64(n, NVME_ASQ, (uint64_t)(uintptr_t)n->admin.sq);
    wr64(n, NVME_ACQ, (uint64_t)(uintptr_t)n->admin.cq);

    /* Enable: IOCQES=4 (16B), IOSQES=6 (64B), MPS=0 (4 KiB), CSS=0 (NVM). */
    wr32(n, NVME_CC, (4u << 20) | (6u << 16) | (0u << 7) | (0u << 4) | CC_EN);
    return wait_reg(n, NVME_CSTS, CSTS_RDY, CSTS_RDY);
}

/* Create the I/O queue pair. MSI-X is armed before, so that the completion queue
 * gets its interrupt. */
static int nvme_io_queues(struct nvme *n) {
    /* Create I/O Completion Queue (admin 0x05): PC=1, plus IEN + interrupt vector
     * (cdw11 bit 1 and bits 31:16) once MSI-X is armed. */
    uint32_t cq_cdw11 = 1u /*PC*/;
    if (n->msix)
        cq_cdw11 |= (1u << 1) | ((uint32_t)NVME_MSIX_ENTRY << 16); /* IEN | IV */
    uint16_t st = nvme_admin(n, 0x05, 0, (uint64_t)(uintptr_t)n->io.cq,
                             ((Q_DEPTH - 1) << 16) | IO_QID, cq_cdw11);
    if (st != 0) {
        kputs("[nvme] create-iocq failed status="); kputhex(st); kputs("\r\n");
        return -1;
    }
    /* Create I/O Submission Queue (admin 0x01): PC=1, CQID=IO_QID. */
    st = nvme_admin(n, 0x01, 0, (uint64_t)(uintptr_t)n->io.sq,
                    ((Q_DEPTH - 1) << 16) | IO_QID, 1u | ((uint32_t)IO_QID << 16));
    if (st != 0) {
        kputs("[nvme] create-iosq failed status="); kputhex(st); kputs("\r\n");
        return -1;
    }
    return 0;
}

/* ---- DDR-1243 §9: over a suspend ---- */
/* The threads that wait for an answer are held, so this looks for it. */
static int nvme_idle(void) {
    struct nvme *n = &g_nvme;
    int idle = 1;
    uint64_t fl = spin_lock_irqsave(&n->lk);
    n->by_hand += nvme_reap(n);
    for (unsigned s = 0; s < n->nslot; s++)
        idle &= n->slot[s].state != SLOT_SENT;
    spin_unlock_irqrestore(&n->lk, fl);
    return idle;
}

static void nvme_stop(void) {
    struct nvme *n = &g_nvme;
    uint64_t end = ktime_mono_ns() + 1000000000ull;
    wr32(n, NVME_CC, (rd32(n, NVME_CC) & ~CC_SHN) | CC_SHN_NORMAL);
    while ((rd32(n, NVME_CSTS) & CSTS_SHST) != CSTS_SHST_DONE && ktime_mono_ns() < end)
        __asm__ volatile("pause");
    (void)nvme_off(n);
}

static int nvme_start(void) {
    struct nvme *n = &g_nvme;
    uint64_t fl = spin_lock_irqsave(&n->lk);
    queue_empty(&n->admin);
    queue_empty(&n->io);
    for (unsigned s = 0; s < n->nslot; s++)
        if (n->slot[s].state == SLOT_LATE)
            slot_put(n, s);                    /* its answer never comes now */
    spin_unlock_irqrestore(&n->lk, fl);
    n->io_ready = 0;
    if (nvme_off(n) < 0 || nvme_on(n) < 0)
        return -EIO;
    if (n->msix)
        nvme_msix_on(n);
    if (nvme_io_queues(n) < 0)
        return -EIO;
    n->io_ready = 1;
    return 0;
}

void nvme_init(uint8_t bus, uint8_t dev, uint8_t func) {
    struct nvme *n = &g_nvme;
    if (n->ready)
        return;                          /* one controller this slice */
    n->bus = bus;
    n->dev = dev;
    n->func = func;

    /* PCI command: enable memory space + bus master (DMA). */
    uint32_t cmd = pcie_read32(bus, dev, func, 0x04);
    cmd |= (1u << 1) | (1u << 2);
    pcie_write32(bus, dev, func, 0x04, cmd);

    /* BAR0 → physical base (handle a 64-bit memory BAR). */
    uint32_t lo = pcie_read32(bus, dev, func, 0x10);
    uint64_t base;
    if (((lo >> 1) & 3) == 2) {
        uint32_t hi = pcie_read32(bus, dev, func, 0x14);
        base = (uint64_t)(lo & 0xFFFFFFF0u) | ((uint64_t)hi << 32);
    } else {
        base = lo & 0xFFFFFFF0u;
    }
    if (!base) {
        kputs("[nvme] no BAR0\r\n");
        return;
    }

    for (uint32_t off = 0; off < NVME_BAR_MAP; off += PAGE_SIZE)
        vmm_map(NVME_BAR_VBASE + off, base + off, VMM_RW | VMM_PCD);
    n->bar = (volatile uint8_t *)NVME_BAR_VBASE;

    uint64_t cap = rd64(n, NVME_CAP);
    n->dstrd = (uint32_t)((cap >> 32) & 0xF);

    if (nvme_off(n) < 0) {
        kputs("[nvme] reset stuck\r\n");
        return;
    }

    if (queue_alloc(&n->admin, 0) < 0) {
        kputs("[nvme] no queue mem\r\n");
        return;
    }
    n->cid = 0;

    if (nvme_on(n) < 0) {
        kputs("[nvme] controller not ready\r\n");
        return;
    }

    uint64_t data_phys = pmm_alloc_page();
    if (!data_phys) {
        kputs("[nvme] no data mem\r\n");
        return;
    }
    uint8_t *data = (uint8_t *)(uintptr_t)data_phys;

    /* Identify Controller (opcode 0x06, CNS=1). Model = bytes 24..63. */
    zero_page(data);
    uint16_t st = nvme_admin(n, 0x06, 0, data_phys, 1, 0);
    if (st != 0) {
        kputs("[nvme] identify-ctrl failed status="); kputhex(st); kputs("\r\n");
        return;
    }
    /* DDR-1241: MDTS, byte 77: the largest transfer is 2^MDTS pages, 0 = no limit. */
    n->max_lbas = NVME_SLOT_LBAS;
    if (data[77] && data[77] < NVME_SLOT_ORDER)
        n->max_lbas = (PAGE_SIZE / 512u) << data[77];
    for (int i = 0; i < 40; i++)
        n->model[i] = (char)data[24 + i];
    n->model[40] = 0;
    for (int i = 39; i >= 0 && n->model[i] == ' '; i--)
        n->model[i] = 0;

    /* Identify Namespace (CNS=0, NSID=1). NSZE @0 (u64); LBA size from the active
     * format lbaf[FLBAS&0xf], LBADS = bits 16..23 → 2^LBADS bytes. */
    zero_page(data);
    st = nvme_admin(n, 0x06, 1, data_phys, 0, 0);
    if (st != 0) {
        kputs("[nvme] identify-ns failed status="); kputhex(st); kputs("\r\n");
        return;
    }
    n->nsze = *(uint64_t *)&data[0];
    uint8_t flbas = data[26] & 0xF;
    uint32_t lbaf = *(uint32_t *)&data[128 + 4 * flbas];
    uint32_t lbads = (lbaf >> 16) & 0xFF;
    n->lba_bytes = (lbads < 32) ? (1u << lbads) : 512u;

    n->ready = 1;
    kputs("[nvme] ");
    kputs(n->model[0] ? n->model : "(unknown)");
    kputs(" ns1 ");
    kputdec(n->nsze);
    kputs(" LBAs x ");
    kputdec(n->lba_bytes);
    kputs(" B\r\n");

    /* DDR-766: create one I/O queue pair and register the block device. The
     * block layer is 512-byte-sector; support only 512-byte LBAs this slice. */
    if (n->lba_bytes != 512) {
        kputs("[nvme] LBA size != 512, block I/O skipped\r\n");
        return;
    }
    if (queue_alloc(&n->io, IO_QID) < 0) {
        kputs("[nvme] no io-queue mem\r\n");
        return;
    }
    if (!slots_alloc(n)) {
        kputs("[nvme] no slot mem\r\n");
        return;
    }
    /* DDR-774b: arm MSI-X before creating the CQ, so the CQ can be created with
     * IEN + vector in one shot. Failure is non-fatal: a request then looks at the
     * queue every tick. */
    n->msix = (nvme_msix_setup(n, bus, dev, func) == 0);
    if (n->msix) {
        { kline k; kline_init(&k);                   /* DDR-1055 */
          kline_s(&k, "[nvme] msix vec=");
          kline_d(&k, NVME_MSIX_VEC);
          kline_s(&k, "\r\n"); kline_emit(&k); }
    } else {
        kputs("[nvme] msix unavailable, polling only\r\n");
    }

    if (nvme_io_queues(n) < 0)
        return;
    n->io_ready = 1;

    n->bd.name = "nvme0";
    n->bd.capacity_sectors = n->nsze;   /* 512-byte LBAs == block-layer sectors */
    n->bd.read = nvme_bd_read;
    n->bd.write = nvme_bd_write;
    n->bd.flush = nvme_bd_flush;
    n->bd.drv = n;
    blk_register(&n->bd);
    power_register(&(const struct power_driver){ "nvme", nvme_idle, nvme_stop, nvme_start });
    kputs("[nvme] registered nvme0 (");
    kputdec(n->nsze);
    kputs(" sectors)\r\n");

    nvme_selftest(n);
    n->can_sleep = 1;                   /* the threads that read come later */
}

/* ---- DDR-1241 §3: the arms of smoke-nvme-irq, opt-in probes ---- */
#define NVT_THREADS 12u
#define NVT_ROUNDS  24u
#define NVT_LBA     1024u                      /* thread t: 64 sectors from here on */

static struct {
    uint64_t w, r;                             /* two buffers of 32 KiB */
    int rc;
    uint64_t t0, dt, cpu;
} g_nvt[NVT_THREADS];
static uint32_t g_nvt_ended, g_nvt_ok, g_nvt_bad;

static void nvt_say(const char *name, const char *const *key, const long *val, unsigned cnt) {
    kline k; kline_init(&k);
    kline_s(&k, name);
    for (unsigned i = 0; i < cnt; i++) {
        kline_s(&k, " "); kline_s(&k, key[i]); kline_s(&k, "=");
        if (val[i] < 0)
            kline_s(&k, "-");
        kline_d(&k, (uint64_t)(val[i] < 0 ? -val[i] : val[i]));
    }
    kline_s(&k, "\r\n"); kline_emit(&k);
}

static int nvt_join(uint32_t want, uint64_t ticks) {
    uint64_t end = g_ticks + ticks;
    while (__atomic_load_n(&g_nvt_ended, __ATOMIC_ACQUIRE) < want && g_ticks < end)
        yield();
    return __atomic_load_n(&g_nvt_ended, __ATOMIC_ACQUIRE) == want;
}

static void nvt_nap(uint64_t ticks) {
    uint64_t end = g_ticks + ticks;
    while (g_ticks < end)
        yield();
}

static void nvt_writer(void *arg) {
    unsigned t = (unsigned)(uintptr_t)arg;
    uint32_t *w = (uint32_t *)(uintptr_t)g_nvt[t].w, *r = (uint32_t *)(uintptr_t)g_nvt[t].r;
    uint64_t lba = NVT_LBA + (uint64_t)t * NVME_SLOT_LBAS;
    int ok = 1;
    for (uint32_t round = 0; round < NVT_ROUNDS && ok; round++) {
        for (uint32_t i = 0; i < NVME_SLOT_LBAS * 128u; i++) {
            w[i] = 0x5A000000u | (t << 20) | (round << 14) | i;
            r[i] = 0;
        }
        if (nvme_io(&g_nvme, 1, lba, g_nvt[t].w, NVME_SLOT_LBAS) ||
            nvme_io(&g_nvme, 0, lba, g_nvt[t].r, NVME_SLOT_LBAS)) {
            ok = 0;
            break;
        }
        for (uint32_t i = 0; i < NVME_SLOT_LBAS * 128u; i++)
            if (r[i] != w[i]) {
                __atomic_add_fetch(&g_nvt_bad, 1, __ATOMIC_RELAXED);
                ok = 0;
                break;
            }
    }
    __atomic_add_fetch(&g_nvt_ok, (uint32_t)ok, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_nvt_ended, 1, __ATOMIC_RELEASE);
}

/* One read of a page, timed. */
static void nvt_reader(void *arg) {
    unsigned t = (unsigned)(uintptr_t)arg;
    uint64_t cpu0 = current_thread->run_ticks;
    g_nvt[t].t0 = g_ticks;
    g_nvt[t].rc = nvme_io(&g_nvme, 0, NVT_LBA + (uint64_t)t * 8u, g_nvt[t].r, 8);
    g_nvt[t].dt = g_ticks - g_nvt[t].t0;
    g_nvt[t].cpu = current_thread->run_ticks - cpu0;
    __atomic_add_fetch(&g_nvt_ended, 1, __ATOMIC_RELEASE);
}

static int nvt_mem(void) {
    if (!g_nvme.io_ready || !testdisks()) {
        kputs("NV_FAIL no test disk\r\n");
        return 0;
    }
    for (unsigned t = 0; t < NVT_THREADS; t++) {
        g_nvt[t].w = pmm_alloc_pages(NVME_SLOT_ORDER);
        g_nvt[t].r = pmm_alloc_pages(NVME_SLOT_ORDER);
        if (!g_nvt[t].w || !g_nvt[t].r) {
            kputs("NV_FAIL no memory\r\n");
            return 0;
        }
    }
    return 1;
}

static void nvt_mask(int on) {
    if (g_nvme.msix_entry)
        g_nvme.msix_entry[3] = on ? 1u : 0u;
}

/* DDR-1243 §9.3: how many answers came by interrupt, and without one. */
void nvme_counts(uint32_t *irq, uint32_t *hand) {
    *irq = g_nvme.by_irq;
    *hand = g_nvme.by_hand;
}

/* Boot 1: N1 to N6. */
void nvme_io_probe(void) {
    struct nvme *n = &g_nvme;
    if (!nvt_mem())
        return;
    n->peak = 0;
    uint32_t irq0 = n->by_irq, hand0 = n->by_hand;
    g_nvt_ended = 0;
    unsigned made = 0;
    for (unsigned t = 0; t < NVT_THREADS; t++)
        made += sched_create(nvt_writer, (void *)(uintptr_t)t, "nvw") != 0;
    int all = nvt_join(made, 6000);
    nvt_say("NV_N1", (const char *const[]){ "all", "ok", "bad", "many", "peak" },
            (const long[]){ all, (long)g_nvt_ok, (long)g_nvt_bad,
                            n->peak >= 2 && n->peak <= NVME_NSLOT, (long)n->peak }, 5);
    nvt_say("NV_N2", (const char *const[]){ "max" }, (const long[]){ (long)n->max_lbas }, 1);
    nvt_say("NV_N3", (const char *const[]){ "irq", "hand", "stray" },
            (const long[]){ (long)(n->by_irq - irq0), (long)(n->by_hand - hand0),
                            (long)n->stray }, 3);
    if (!all)
        return;                                /* the buffers are still in use */

    hand0 = n->by_hand;
    nvt_mask(1);
    int r = nvme_io(n, 0, NVT_LBA, g_nvt[0].r, 8);
    nvt_mask(0);
    nvt_say("NV_N4", (const char *const[]){ "r", "hand" },
            (const long[]){ r, (long)(n->by_hand - hand0) }, 2);

    uint8_t had = n->msix;
    nvt_mask(1);
    n->msix = 0;
    uint64_t t0 = g_ticks;
    r = nvme_io(n, 0, NVT_LBA, g_nvt[0].r, 8);
    uint64_t dt = g_ticks - t0;
    n->msix = had;
    nvt_mask(0);
    nvt_say("NV_N5", (const char *const[]){ "r", "quick" },
            (const long[]){ r, dt <= 10 }, 2);

    r = nvme_io(n, 0, n->nsze, g_nvt[0].r, 8);
    int r2 = nvme_io(n, 0, NVT_LBA, g_nvt[0].r, 8);
    nvt_say("NV_N6", (const char *const[]){ "r", "next" }, (const long[]){ r, r2 }, 2);
}

/* Boot 2: N7 to N10, on a disk that QEMU slows down to one request a second. */
void nvme_slow_probe(void) {
    struct nvme *n = &g_nvme;
    if (!nvt_mem())
        return;
    /* Every sector the readers use holds its own number. */
    uint32_t *w = (uint32_t *)(uintptr_t)g_nvt[0].w;
    for (uint32_t i = 0; i < 128u * NVME_SLOT_LBAS; i++)
        w[i] = 0x51000000u | (i / 128u);
    int up = nvme_io(n, 1, NVT_LBA, g_nvt[0].w, NVME_SLOT_LBAS);
    int up2 = nvme_io(n, 1, NVT_LBA + NVME_SLOT_LBAS, g_nvt[0].w, 32);

    /* Use up QEMU's burst: read until one is slow. That one is N7. */
    unsigned tries = 0;
    do {
        g_nvt_ended = 0;
        if (!sched_create(nvt_reader, (void *)0, "nvr") || !nvt_join(1, 1000))
            break;
    } while (g_nvt[0].dt < 20 && ++tries < 60);
    nvt_say("NV_N7", (const char *const[]){ "up", "r", "slow", "asleep" },
            (const long[]){ up == 0 && up2 == 0, g_nvt[0].rc, g_nvt[0].dt >= 20,
                            g_nvt[0].cpu <= 5 }, 4);
    nvt_say("NV_N7T", (const char *const[]){ "tries", "ticks", "cpu" },
            (const long[]){ (long)tries, (long)g_nvt[0].dt, (long)g_nvt[0].cpu }, 3);

    /* Eight at once; the last ones give up after five seconds. */
    for (unsigned t = 0; t < NVME_NSLOT; t++) {
        g_nvt[t].rc = 1;
        memset((void *)(uintptr_t)g_nvt[t].r, 0xEE, PAGE_SIZE);
    }
    uint32_t tmo0 = n->tmo, late0 = n->late;
    g_nvt_ended = 0;
    unsigned made = 0;
    for (unsigned t = 0; t < NVME_NSLOT; t++)
        made += sched_create(nvt_reader, (void *)(uintptr_t)t, "nvr") != 0;
    uint64_t end = g_ticks + 1500;
    while (n->tmo == tmo0 && g_ticks < end)
        yield();
    /* N9: every free slot is used once while the late answers are still out. */
    uint32_t *r9 = (uint32_t *)(uintptr_t)g_nvt[8].r;
    int rc9 = nvme_io(n, 0, NVT_LBA + NVME_SLOT_LBAS + 8u, g_nvt[8].r, 8);
    int mine = rc9 == 0;
    for (uint32_t i = 0; i < 1024u; i++)
        mine &= r9[i] == (0x51000000u | (8u + i / 128u));
    int all = nvt_join(made, 1500);
    uint32_t tmo = n->tmo - tmo0;
    nvt_say("NV_N8", (const char *const[]){ "all", "some" },
            (const long[]){ all, tmo > 0 && tmo < 8 }, 2);
    nvt_say("NV_N9", (const char *const[]){ "r", "mine" }, (const long[]){ rc9, mine }, 2);
    end = g_ticks + 1500;
    while (n->late - late0 < n->tmo - tmo0 && g_ticks < end)
        yield();
    nvt_nap(20);
    unsigned unfree = 0, dirty = 0, wrong = 0;
    for (unsigned s = 0; s < n->nslot; s++)
        unfree += n->slot[s].state != SLOT_FREE;
    for (unsigned t = 0; t < NVME_NSLOT; t++) {
        uint32_t *r = (uint32_t *)(uintptr_t)g_nvt[t].r;
        for (uint32_t i = 0; i < 1024u; i++) {
            if (g_nvt[t].rc && r[i] != 0xEEEEEEEEu) { dirty++; break; }
            if (!g_nvt[t].rc && r[i] != (0x51000000u | (t * 8u + i / 128u))) { wrong++; break; }
        }
    }
    nvt_say("NV_N10", (const char *const[]){ "late", "unfree", "dirty", "wrong" },
            (const long[]){ n->late - late0 == n->tmo - tmo0, (long)unfree, (long)dirty,
                            (long)wrong }, 4);
    nvt_say("NV_N10T", (const char *const[]){ "tmo", "late", "stray" },
            (const long[]){ (long)tmo, (long)(n->late - late0), (long)n->stray }, 3);
}
