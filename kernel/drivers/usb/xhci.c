/* kernel/drivers/usb/xhci.c — xHCI host controller and the devices on its ports.
 *
 * DDR-1161 to 1165: bring-up, rings, address, descriptors, endpoints.
 * DDR-1167: the boot keyboard. DDR-1235: P1, only usb_desc.c reads what a
 * device says. P2 (section 11, V1 to V11), the shape of this file:
 *   xhci_init    the PCI scan: starts the controller, sends nothing
 *   the thread   `usb` sets up each connected device and repairs what halts; it
 *                alone sends commands and control requests, one at a time
 *   usb_bulk     a disk's data (P5): the thread that wants it waits here itself
 *   take_events  the interrupt, or the clock tick: always on the boot CPU
 *   xhci_back    after a suspend: every device again, in its old entry (DDR-1243 P3)
 */
#include "arch_ops.h"
#include "xhci.h"
#include "power.h"
#include "usb_desc.h"
#include "usb_disk.h"
#include "usb_hub.h"
#include "usb_kbd.h"
#include "usb_mouse.h"
#include "../input/pointer.h"
#include "console.h"
#include "errno.h"
#include "fwcfg.h"
#include "irq.h"
#include "lapic.h"
#include "pcie.h"
#include "pmm.h"
#include "sched.h"
#include "string.h"
#include "vdso_page.h"
#include "vmm.h"

#define XHCI_BAR_VBASE  0xFFFFD60000000000ull  /* clear of ECAM/virtio/NVMe/GOP */
#define XHCI_BAR_MAP    0x10000u                /* 64 KiB covers QEMU's BAR0 */
#define XHCI_MSIX_VBASE 0xFFFFD61000000000ull
#define XHCI_MSIX_MAP   0x2000u
#define XHCI_MSIX_VEC   51u                     /* one of idt.c's 50 to 63 */

/* Capability registers (offsets from BAR0). */
#define CAP_CAPLENGTH  0x00                     /* byte */
#define CAP_HCSPARAMS1 0x04
#define CAP_HCSPARAMS2 0x08
#define CAP_HCCPARAMS1 0x10
#define CAP_DBOFF      0x14
#define CAP_RTSOFF     0x18
/* Operational registers (offsets from BAR0 + CAPLENGTH). */
#define OP_USBCMD      0x00
#define OP_USBSTS      0x04
#define OP_CRCR        0x18                     /* 64-bit */
#define OP_DCBAAP      0x30                     /* 64-bit */
#define OP_CONFIG      0x38
#define OP_PORTSC(n)   (0x400u + 0x10u * ((n) - 1u))   /* n is 1-based */
/* Interrupter 0. */
#define IR_IMAN        0x00
#define IR_ERSTSZ      0x08
#define IR_ERSTBA      0x10                     /* 64-bit */
#define IR_ERDP        0x18                     /* 64-bit */

#define USBCMD_RS      (1u << 0)
#define USBCMD_HCRST   (1u << 1)
#define USBCMD_INTE    (1u << 2)
#define USBSTS_HCH     (1u << 0)
#define USBSTS_EINT    (1u << 3)
#define USBSTS_CNR     (1u << 11)
#define CRCR_RCS       (1u << 0)
#define CRCR_CA        (1u << 2)
#define CRCR_CRR       (1u << 3)
/* PORTSC change bits are RW1C and PED is write-1-to-disable, so never write
 * back what was read (DDR-1164). */
#define PORTSC_CCS     (1u << 0)
#define PORTSC_PED     (1u << 1)
#define PORTSC_PR      (1u << 4)
#define PORTSC_PP      (1u << 9)
#define PORTSC_SPEED(v) (((v) >> 10) & 0xF)
#define PORTSC_PRC     (1u << 21)

/* DDR-1162: one TRB = 16 bytes. */
struct trb { uint64_t param; uint32_t status; uint32_t control; };
#define RING_TRBS       (PAGE_SIZE / sizeof(struct trb))   /* 256 */
#define TRB_TYPE(t)     ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c) (((c) >> 10) & 0x3F)
#define TRB_SLOT(s)     ((uint32_t)(s) << 24)
#define TRB_EP(dci)     ((uint32_t)(dci) << 16)
#define TRB_ISP         (1u << 2)
#define TRB_IOC         (1u << 5)
#define TRB_IDT         (1u << 6)
#define TRB_IN          (1u << 16)
enum {
    TRB_NORMAL = 1, TRB_SETUP, TRB_DATA, TRB_STATUS, TRB_LINK = 6,
    TRB_ENABLE_SLOT = 9, TRB_DISABLE_SLOT, TRB_ADDRESS_DEV, TRB_CONFIG_EP,
    TRB_EVAL_CTX, TRB_RESET_EP, TRB_STOP_EP, TRB_SET_DEQ,
    TRB_XFER_EVENT = 32, TRB_CMD_DONE,
};
enum { CC_OK = 1, CC_STALL = 6, CC_SHORT = 13, CC_STATE = 19, CC_RING_STOPPED = 24 };
#define EP_CONTROL 4u                           /* endpoint types in a context */
#define EP_INTR_IN 7u
#define EP_BULK(in) ((in) ? 6u : 2u)
#define EP_RUNNING 1u                           /* its state, bits 2:0 of dword 0 */

#define REQUEST_NS     (1000 * MS)              /* V5 */
#define DEVICE_NS      (5000 * MS)
#define STOP_NS        (5000 * MS)              /* xHCI section 4.6.1.2 */
#define MAX_DEV        16u
#define MAX_TRIES      64u                      /* W3 */
#define MAX_HID        2u
#define MAX_HALTS      8u                       /* V11 */
#define MAX_RESETS     8u                       /* S8: how many get a line */

struct ring { struct trb *r; uint64_t p; uint32_t i, cyc; };

struct hid {                        /* a report endpoint: a keyboard's or a mouse's */
    struct ring tr;
    uint8_t *buf; uint64_t buf_p;
    uint64_t cur;                   /* the TRB that waits for a report, or 0 */
    uint32_t dci, mps, exp;
    uint8_t  addr, iface, mouse;
    uint8_t  halted;                /* the handler: this code ended the report */
    uint8_t  row;                   /* halts since the last good report */
    uint8_t  let_go;                /* the thread: release what is held */
    uint32_t gone;                  /* keys or buttons released at the last halt */
    uint32_t n;                     /* good reports */
    int      said;                  /* the first key has been printed */
    struct usb_kbd keys;            /* the handler only: what it holds */
    struct usb_mouse buttons;
};

struct pipe {                       /* a bulk endpoint of a disk (S5) */
    struct ring tr;
    uint64_t cur;                   /* the TRB of the step that runs, or 0 */
    uint32_t dci, mps;
    uint8_t  addr;
    volatile int done;
    uint32_t cc, left;
    struct tcb *waiter;
};

struct usbdev {
    struct usb_place at;            /* at.root 0: this entry is free */
    struct usbdev *up;              /* the hub that it is behind, or 0 */
    struct usb_hub hub;             /* hub.ports 0: not a hub */
    uint8_t is_hub, searched, shut; /* shut: W6, no request to this hub any more */
    uint32_t speed, slot;
    uint64_t end;                   /* V5: when its time is over */
    uint8_t *ctx; uint64_t ctx_p;   /* written by the controller */
    struct ring ep0;
    uint8_t *buf; uint64_t buf_p;
    uint32_t n_hid, halts;
    struct hid hid[MAX_HID];
    uint8_t is_disk, unit;          /* unit: the number of its interface */
    struct pipe pipe[2];            /* a disk: out, in */
    uint8_t *data; uint64_t data_p; /* S6 */
    uint32_t resets;
    uint8_t serial;                 /* the number of its serial number's string, or 0 */
    uint8_t lost;                   /* a disk: gone in a suspend, for its reader to drop */
    uint64_t sum;                   /* what it said about itself: the same device? */
    int fix, fixed;                 /* S9: what a reader wants done, or 0; what came of it */
    struct tcb *fix_for;
};

/* V3: one lock, with interrupts off. It guards the rings, the request, and what
 * the handler and the thread both write in a device. */
static spinlock_t g_lock = SPINLOCK_INIT;
static struct usbdev g_dev[MAX_DEV];
static struct {
    volatile uint8_t *op, *db, *ir;
    struct ring cmd;
    struct trb *evt; uint64_t evt_p;
    uint32_t evt_i, evt_cyc;        /* the handler only */
    uint64_t *dcbaa;
    uint64_t erst_p;
    uint8_t *in; uint64_t in_p;     /* the input context, for one command at a time */
    uint8_t *spare; uint64_t spare_p;   /* answers go here while a reader is held */
    uint8_t bus, dev, func, msix;   /* msix: the capability, or 0 */
    volatile uint32_t *vec;         /* its table */
    uint32_t csz, ports, slots;     /* csz: context size, 32 or 64 */
    uint32_t pages;                 /* what the devices hold */
    uint32_t tried, unused, refused;   /* devices, in the scan */
    int up, poll, dead, work;       /* work: something halted, or a disk needs help */
    int scanned;                    /* every device has had its turn */
    int rest;                       /* the thread waits for work */
    int mute;                       /* test switch `usbcmd`: one doorbell is left out */
    struct tcb *thread;
} X;
/* The request in flight. The thread fills it in, the handler ends it. */
static struct {
    uint64_t trb[3];
    uint32_t n;                     /* how many TRBs; 0: none in flight */
    uint32_t slot;                  /* 0: a command */
    volatile int done;
    int stopped;                    /* the command ring has stopped */
    uint32_t cc, left, new_slot;
} Q;

static inline uint32_t rd32(volatile uint8_t *b, uint32_t off) {
    return *(volatile uint32_t *)(b + off);
}
static inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(b + off) = v;
}
static inline void wr64(volatile uint8_t *b, uint32_t off, uint64_t v) {
    wr32(b, off, (uint32_t)v);
    wr32(b, off + 4, (uint32_t)(v >> 32));
}

static void *zpage(uint64_t *phys) {          /* identity-mapped low memory */
    uint64_t p = pmm_alloc_page();
    if (!p) return 0;
    uint8_t *v = (uint8_t *)(uintptr_t)p;
    for (unsigned i = 0; i < PAGE_SIZE; i++) v[i] = 0;
    *phys = p;
    return v;
}

/* One line in one piece: "<name><value>" up to the first null name. */
struct word { const char *name; uint64_t v; };
#define HEX      (1ull << 63)                 /* print this value in hex */
#define PATH     (1ull << 62)                 /* this one as a path: 5.2.1 (W8) */
#define NO_VALUE (~0ull)
static void line(const struct word *w) {
    kline k;
    kline_init(&k);
    kline_s(&k, "[xhci]");
    for (; w->name; w++) {
        kline_c(&k, ' ');
        kline_s(&k, w->name);
        if (w->v == NO_VALUE) continue;
        if (w->v & HEX) {
            kline_x(&k, w->v & ~HEX);
            continue;
        }
        kline_d(&k, w->v & PATH ? w->v & 0xFF : w->v);
        for (uint64_t r = w->v & PATH ? (w->v & ~PATH) >> 8 : 0; r; r >>= 4) {
            kline_c(&k, '.');
            kline_d(&k, r & 15);
        }
    }
    kline_s(&k, "\r\n");
    kline_emit(&k);
}
#define LINE(...) line((const struct word[]){ __VA_ARGS__, { 0, 0 } })
static uint64_t path(const struct usb_place *p) {
    return PATH | (uint64_t)p->route << 8 | p->root;
}

/* ---- rings ---- */

static void ring_start(struct ring *g) {
    for (uint32_t i = 0; i < RING_TRBS; i++)
        g->r[i] = (struct trb){ 0, 0, 0 };
    g->r[RING_TRBS - 1].param   = g->p;       /* the Link toggles the cycle */
    g->r[RING_TRBS - 1].control = TRB_TYPE(TRB_LINK) | (1u << 1);
    g->i = 0;
    g->cyc = 1;
}

/* Puts one TRB on the ring and returns its address. */
static uint64_t ring_put(struct ring *g, uint64_t param, uint32_t status, uint32_t control) {
    struct trb *t = &g->r[g->i];
    uint64_t at = g->p + g->i * sizeof *t;
    t->param = param;
    t->status = status;
    __atomic_store_n(&t->control, (control & ~1u) | g->cyc, __ATOMIC_RELEASE);
    if (++g->i == RING_TRBS - 1) {            /* hand over the Link */
        t = &g->r[g->i];
        __atomic_store_n(&t->control, (t->control & ~1u) | g->cyc, __ATOMIC_RELEASE);
        g->i = 0;
        g->cyc ^= 1u;
    }
    return at;
}

/* ---- the handler ---- */

static void wake(void) {
    if (X.thread) sched_unblock(X.thread);
}

/* Asks for the next report: one whole packet, so a longer one is no error.
 * g_lock held. */
static void ask(struct usbdev *d, struct hid *h) {
    for (int i = 0; i < 8; i++) h->buf[i] = 0;
    h->cur = ring_put(&h->tr, h->buf_p, h->mps, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    wr32(X.db, 4 * d->slot, h->dci);
}

/* V3: which TRB of the request in flight an event names, from 1; 0: none. */
static uint32_t named(uint32_t slot, uint32_t dci, uint64_t trb) {
    if (slot != Q.slot || dci != (slot ? 1 : 0))
        return 0;
    for (uint32_t i = 0; i < Q.n; i++)
        if (Q.trb[i] == trb) return i + 1;
    return 0;
}

/* The end of the request, if this is it. g_lock held. */
static void on_request(uint32_t slot, uint32_t dci, uint64_t trb, uint32_t cc,
                       uint32_t left, uint32_t new_slot) {
    uint32_t i = named(slot, dci, trb);
    if (!Q.n || !i)
        return;
    if (i < Q.n && (cc == CC_OK || cc == CC_SHORT)) {
        Q.left = left;                        /* the status stage follows */
        return;
    }
    Q.cc = cc;
    Q.new_slot = new_slot;
    Q.n = 0;
    Q.done = 1;
    wake();
}

static uint32_t release(struct hid *h) {      /* how many keys or buttons went up */
    return h->mouse ? usb_mouse_release(&h->buttons) : usb_kbd_release(&h->keys);
}

static void on_command(const struct trb *ev) {
    /* The thread gives a device up: what it holds is let go here, on the boot CPU,
     * before the command that it waits for ends. */
    for (uint32_t i = 0; i < MAX_DEV * MAX_HID; i++) {
        struct hid *h = &g_dev[i / MAX_HID].hid[i % MAX_HID];
        if (__atomic_exchange_n(&h->let_go, 0, __ATOMIC_ACQ_REL))
            release(h);
    }
    spin_lock(&g_lock);
    if (ev->status >> 24 == CC_RING_STOPPED)
        Q.stopped = 1;
    else
        on_request(0, 0, ev->param, ev->status >> 24, 0, ev->control >> 24);
    spin_unlock(&g_lock);
}

static void on_transfer(const struct trb *ev) {
    uint32_t slot = ev->control >> 24, dci = (ev->control >> 16) & 0x1F;
    uint32_t cc = ev->status >> 24, left = ev->status & 0xFFFFFF;
    uint8_t r[8];
    struct hid *h = 0;
    uint64_t port = 0;
    uint32_t len = 0;
    int good = 0, halted = 0;

    spin_lock(&g_lock);
    on_request(slot, dci, ev->param, cc, left, 0);
    for (uint32_t i = 0; i < MAX_DEV * 2; i++) {      /* a step of a disk (S5) */
        struct pipe *p = &g_dev[i / 2].pipe[i % 2];
        if (!p->cur || p->cur != ev->param || g_dev[i / 2].slot != slot || p->dci != dci)
            continue;
        p->cur = 0;
        p->cc = cc;
        p->left = left;
        p->done = 1;
        sched_unblock(p->waiter);
    }
    for (uint32_t i = 0; i < MAX_DEV * MAX_HID; i++) {
        struct usbdev *d = &g_dev[i / MAX_HID];
        struct hid *t = &d->hid[i % MAX_HID];
        if (!t->cur || t->cur != ev->param || d->slot != slot || t->dci != dci)
            continue;
        h = t;
        port = path(&d->at);
        if (cc == CC_OK || cc == CC_SHORT) {
            for (int b = 0; b < 8; b++) r[b] = h->buf[b];
            len = left <= h->mps ? h->mps - left : 0;
            good = len >= (h->mouse ? USB_MOUSE_MIN : 8);   /* a boot report's size */
            if (good) h->row = 0;
            ask(d, h);
        } else {
            h->cur = 0;
            halted = 1;
        }
        break;
    }
    spin_unlock(&g_lock);
    if (!h)
        return;                               /* names nothing that was asked for */
    if (halted) {                             /* V11 */
        uint32_t gone = release(h);
        spin_lock(&g_lock);
        h->gone = gone;
        h->halted = (uint8_t)cc;
        X.work = 1;
        wake();
        spin_unlock(&g_lock);
        return;
    }
    if (!good)
        return;
    if (h->mouse) {
        usb_mouse_report(&h->buttons, r, len);
    } else {
        if (!h->said && r[2]) {
            h->said = 1;
            LINE({ "hid-report cc=", cc }, { "mod=", r[0] }, { "k0=", r[2] }, { "port=", port });
        }
        usb_kbd_report(&h->keys, r);
    }
    if (++h->n == 4)                          /* the ring is being asked again */
        LINE({ "hid-reports n=", 4 }, { "port=", port });
}

/* V4. The boot CPU only, with interrupts off: ps2kbd_feed and the pointer have no
 * lock, and IRQ1 and the tablet are their other writers. At most one ring of
 * events in one run. */
static void take_events(void) {
    uint32_t n = 0;
    if (!X.poll)
        wr32(X.op, OP_USBSTS, USBSTS_EINT);
    for (; n < RING_TRBS; n++) {
        volatile struct trb *e = &X.evt[X.evt_i];
        uint32_t control = __atomic_load_n(&e->control, __ATOMIC_ACQUIRE);
        if ((control & 1u) != X.evt_cyc)
            break;
        struct trb ev = { e->param, e->status, control };
        if (++X.evt_i == RING_TRBS) { X.evt_i = 0; X.evt_cyc ^= 1u; }
        if (TRB_GET_TYPE(control) == TRB_CMD_DONE)
            on_command(&ev);
        else if (TRB_GET_TYPE(control) == TRB_XFER_EVENT)
            on_transfer(&ev);
    }
    /* Bit 3 says that the handler is done. The controller raises the interrupt
     * again if there is more. */
    if (n || !X.poll)
        wr64(X.ir, IR_ERDP, (X.evt_p + X.evt_i * sizeof(struct trb)) | (1u << 3));
}

void xhci_poll(void) {
    if (X.poll)
        take_events();
}

/* ---- the thread: waiting ---- */

static uint64_t ticks(uint64_t ns) {          /* at least so long: the first tick is a part */
    return (ns + 10 * MS - 1) / (10 * MS) + 1;
}

static void nap(uint32_t ms) {
    static volatile int never;
    uint64_t now = ktime_mono_ns(), end = now + ms * MS;
    uint64_t f = spin_lock_irqsave(&g_lock);
    for (; now < end; now = ktime_mono_ns())
        sched_block_timeout(&g_lock, &never, ticks(end - now));
    spin_unlock_irqrestore(&g_lock, f);
}

/* Whether a request may still be sent: 0, or the reason why not. */
static int closed(uint64_t end) {
    return X.dead ? BAD_COMMAND : ktime_mono_ns() >= end ? BAD_LATE : 0;
}

/* Waits for the request in flight: its own second, or the end of the device's
 * time. g_lock held. */
static int await(uint64_t end) {
    int why = BAD_LATE;
    uint64_t now = ktime_mono_ns();
    if (now + REQUEST_NS < end) {
        end = now + REQUEST_NS;
        why = BAD_SILENT;
    }
    for (; !Q.done && now < end; now = ktime_mono_ns())
        sched_block_timeout(&g_lock, &Q.done, ticks(end - now));
    Q.n = 0;                                  /* a late event names nothing */
    return Q.done ? 0 : why;
}

/* ---- the thread: commands ---- */

/* V6: the command in flight does not end. Stops the ring and starts it afresh. */
static void command_stop(void) {
    uint64_t f = spin_lock_irqsave(&g_lock);
    Q.stopped = 0;
    wr64(X.op, OP_CRCR, X.cmd.p | CRCR_CA);
    spin_unlock_irqrestore(&g_lock, f);

    /* CRR says that the ring has stopped. Its event comes last: when that is
     * here too, no older one can name a new command. Some controllers never
     * send it, so ten looks at a stopped ring are enough as well. */
    uint64_t end = ktime_mono_ns() + STOP_NS;
    for (int quiet = 0; quiet < 10; ) {
        nap(10);
        if (!(rd32(X.op, OP_CRCR) & CRCR_CRR)) {
            quiet = __atomic_load_n(&Q.stopped, __ATOMIC_ACQUIRE) ? 10 : quiet + 1;
        } else if (ktime_mono_ns() >= end) {
            LINE({ "FAIL controller", NO_VALUE });
            X.dead = 1;
            return;
        }
    }
    f = spin_lock_irqsave(&g_lock);
    ring_start(&X.cmd);
    wr64(X.op, OP_CRCR, X.cmd.p | CRCR_RCS);
    spin_unlock_irqrestore(&g_lock, f);
}

/* One command. 0, or the reason. Q.cc is the controller's answer, 0 if none came. */
static int send(uint64_t end, uint64_t param, uint32_t control) {
    int why = closed(end);
    Q.cc = Q.new_slot = 0;
    if (why)
        return why;
    uint64_t f = spin_lock_irqsave(&g_lock);
    Q.trb[0] = ring_put(&X.cmd, param, 0, control);
    Q.n = 1;
    Q.slot = 0;
    Q.done = 0;
    if (X.mute && TRB_GET_TYPE(control) == TRB_ADDRESS_DEV)
        X.mute = 0;
    else
        wr32(X.db, 0, 0);
    why = await(end);
    spin_unlock_irqrestore(&g_lock, f);
    if (why) {
        LINE({ "command=", TRB_GET_TYPE(control) }, { "slot=", control >> 24 }, { "aborted", NO_VALUE });
        command_stop();
        return why == BAD_LATE ? why : BAD_COMMAND;
    }
    return Q.cc == CC_OK ? 0 : BAD_COMMAND;
}

/* The same, for a command that ought to work. */
static int command(uint64_t end, uint64_t param, uint32_t control) {
    int r = send(end, param, control);
    if (r && Q.cc)
        LINE({ "command=", TRB_GET_TYPE(control) }, { "slot=", control >> 24 }, { "cc=", Q.cc });
    return r;
}

/* The input context: 0 is the control part, 1 the slot, 1 + DCI an endpoint. */
static uint32_t *in_ctx(uint32_t n) {
    return (uint32_t *)(void *)(X.in + n * X.csz);
}
static void in_start(uint32_t add) {
    for (unsigned i = 0; i < PAGE_SIZE; i++) X.in[i] = 0;
    in_ctx(0)[1] = add;
}
static void in_slot(const struct usbdev *d, uint32_t last_dci) {
    usb_slot_words(&d->at, d->speed, &d->hub, last_dci, in_ctx(1));
}
static void in_ep(uint32_t dci, uint32_t type, uint32_t mps, uint32_t exp, uint32_t esit,
                  const struct ring *g) {
    uint32_t *e = in_ctx(1 + dci);
    e[0] = exp << 16;
    e[1] = 3u << 1 | type << 3 | mps << 16;   /* three tries */
    e[2] = (uint32_t)g->p | 1u;               /* the ring's start, cycle 1 */
    e[3] = (uint32_t)(g->p >> 32);
    /* The average length of a TRB, a guess for bulk, and the bytes per interval. */
    e[4] = ((type & 3u) == 2 ? 3072u : 8u) | esit << 16;
}
static uint32_t *out_ep(const struct usbdev *d, uint32_t dci) {
    return (uint32_t *)(void *)(d->ctx + dci * X.csz);
}

/* V7, V11: a halted endpoint goes on behind the request that failed. */
static int unhalt(struct usbdev *d, const struct ring *g, uint32_t dci) {
    int r = command(d->end, 0, TRB_TYPE(TRB_RESET_EP) | TRB_EP(dci) | TRB_SLOT(d->slot));
    if (r)
        return r;
    return command(d->end, (g->p + g->i * sizeof(struct trb)) | g->cyc,
                   TRB_TYPE(TRB_SET_DEQ) | TRB_EP(dci) | TRB_SLOT(d->slot));
}

/* ---- the thread: control requests ---- */

#define SETUP(rt, rq, val, idx, len) \
    ((uint64_t)(rt) | ((uint64_t)(rq) << 8) | ((uint64_t)(val) << 16) | \
     ((uint64_t)(idx) << 32) | ((uint64_t)(len) << 48))

/* One request on endpoint 0; an answer of up to `len` bytes goes to d->buf. 0, or
 * the reason. A device may send less than was asked for: *got says how much
 * (DDR-1235 U7). */
static int control(struct usbdev *d, uint64_t setup, uint32_t len, uint32_t *got) {
    int why = closed(d->end);
    if (why)
        return why;
    uint64_t f = spin_lock_irqsave(&g_lock);
    uint32_t n = 0;
    Q.trb[n++] = ring_put(&d->ep0, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (len ? 3u << 16 : 0));
    if (len)
        Q.trb[n++] = ring_put(&d->ep0, d->buf_p, len, TRB_TYPE(TRB_DATA) | TRB_ISP | TRB_IN);
    /* The status stage goes the other way than the data; IN when there is none. */
    Q.trb[n++] = ring_put(&d->ep0, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (len ? 0 : TRB_IN));
    Q.n = n;
    Q.slot = d->slot;
    Q.cc = Q.left = 0;
    Q.done = 0;
    wr32(X.db, 4 * d->slot, 1);
    why = await(d->end);
    spin_unlock_irqrestore(&g_lock, f);
    if (why)
        return why;
    if (Q.cc != CC_OK)
        return Q.cc == CC_STALL ? BAD_STALL : BAD_XFER;
    if (got)
        *got = Q.left < len ? len - Q.left : 0;
    return 0;
}

/* ---- the thread: one device ---- */

/* One empty page for a device: after a suspend the one that it has. */
static void *page(uint64_t *phys) {
    void *v = (void *)(uintptr_t)*phys;
    if (v)
        return memset(v, 0, PAGE_SIZE);
    v = zpage(phys);
    X.pages += v != 0;
    return v;
}
static int page_ring(struct ring *g) {
    if (!(g->r = page(&g->p)))
        return BAD_ROOM;
    ring_start(g);
    return 0;
}
static void unpage(uint64_t phys) {
    if (!phys)
        return;
    pmm_free_page(phys);
    X.pages--;
}

/* One request to a hub, about one of its ports; the port's status, if `status` is
 * given. When one fails, no hub of this tree is asked again (W6). */
#define PORT_SET(what, port)   SETUP(0x23, 3, what, port, 0)
#define PORT_CLEAR(what, port) SETUP(0x23, 1, what, port, 0)
#define PORT_STATUS(port)      SETUP(0xA3, 0, 0, port, 4)
enum { PORT_ENABLE = 1, PORT_RESET = 4, PORT_POWER = 8, C_PORT_RESET = 20 };
static int hub_ask(struct usbdev *h, uint64_t end, uint64_t setup, uint32_t *status) {
    uint32_t len = 0;
    if (h->shut)
        return BAD_PORT;
    h->end = end;
    int r = control(h, setup, status ? 4 : 0, &len);
    if (!r && status && len != 4)
        r = BAD_XFER;
    if (r) {
        LINE({ "port=", path(&h->at) }, { "hub failed reason=", (uint32_t)r });
        for (uint32_t i = 0; i < MAX_DEV; i++)
            if (g_dev[i].at.root == h->at.root) g_dev[i].shut = 1;
    } else if (status) {
        const uint8_t *b = h->buf;
        *status = b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    }
    return r;
}

/* Resets a port of a hub (W4). `was` and `now`: its status before and after. */
static int hub_reset(struct usbdev *d, uint32_t *was, uint32_t *now) {
    struct usbdev *h = d->up;
    uint32_t p = usb_hub_port(&d->at);
    uint64_t end = ktime_mono_ns() + REQUEST_NS;
    int r = hub_ask(h, d->end, PORT_STATUS(p), was);
    if (!r) r = hub_ask(h, d->end, PORT_SET(PORT_RESET, p), 0);
    for (*now = 0; !r && !(*now & HUB_WAS_RESET); r = hub_ask(h, d->end, PORT_STATUS(p), now)) {
        if (ktime_mono_ns() >= end)
            return BAD_PORT;
        nap(10);
    }
    return r ? r : hub_ask(h, d->end, PORT_CLEAR(C_PORT_RESET, p), 0);
}

static int root_reset(struct usbdev *d, uint32_t *was, uint32_t *now) {
    uint32_t reg = OP_PORTSC(d->at.root);
    uint64_t end = ktime_mono_ns() + REQUEST_NS;
    *was = rd32(X.op, reg);
    wr32(X.op, reg, PORTSC_PP | PORTSC_PR);
    while (!(rd32(X.op, reg) & PORTSC_PRC)) {
        if (ktime_mono_ns() >= end)
            return BAD_PORT;
        nap(10);
    }
    wr32(X.op, reg, PORTSC_PP | PORTSC_PRC);
    nap(10);                                  /* USB 2.0 section 7.1.7.5 */
    *now = rd32(X.op, reg);
    return 0;
}

/* The speed is known only after the reset. */
static int port_reset(struct usbdev *d) {
    uint32_t was, now, on = d->up ? HUB_ENABLED : PORTSC_PED;
    int r = d->up ? hub_reset(d, &was, &now) : root_reset(d, &was, &now);
    if (r)
        return r;
    if (d->up) {
        nap(10);
        d->speed = usb_hub_speed(now, d->up->speed);
        usb_translator(&d->at, d->speed, &d->up->at, d->up->speed, d->up->slot);
    } else {
        d->speed = PORTSC_SPEED(now);
    }
    LINE({ "port-reset port=", path(&d->at) }, { "ped0=", !!(was & on) }, { "ped=", !!(now & on) },
         { "speed=", d->speed });
    return (now & on) && d->speed ? 0 : BAD_PORT;
}

static int address(struct usbdev *d) {
    int r = command(d->end, 0, TRB_TYPE(TRB_ENABLE_SLOT));
    LINE({ "enable-slot cc=", Q.cc }, { "slot=", Q.new_slot });
    if (r)
        return r;
    if (!Q.new_slot || Q.new_slot > X.slots)
        return BAD_COMMAND;
    d->slot = Q.new_slot;
    d->ctx = page(&d->ctx_p);
    d->buf = page(&d->buf_p);
    if (!d->ctx || !d->buf || page_ring(&d->ep0))
        return BAD_ROOM;
    X.dcbaa[d->slot] = d->ctx_p;
    in_start(3u);                             /* the slot and endpoint 0 */
    in_slot(d, 1);
    in_ep(1, EP_CONTROL, d->speed >= USB_SUPER ? 512 : d->speed == USB_HIGH ? 64 : 8, 0, 0, &d->ep0);
    r = command(d->end, X.in_p, TRB_TYPE(TRB_ADDRESS_DEV) | TRB_SLOT(d->slot));
    LINE({ "address port=", path(&d->at) }, { "slot=", d->slot }, { "cc=", Q.cc });
    if (!r)
        nap(2);                               /* USB 2.0 section 9.2.6.3 */
    return r;
}

/* V9: a full-speed device alone knows the packet size of its endpoint 0. */
static int size0(struct usbdev *d, uint32_t *size) {
    uint32_t len = 0;
    int r = control(d, SETUP(0x80, 6, 0x0100, 0, 8), 8, &len);
    if (r)
        return r;
    int m = usb_parse_mps0(d->buf, len, d->speed);
    if (m < 0)
        return -m;
    *size = (uint32_t)m;
    if (m != 8) {
        in_start(1u << 1);
        in_ep(1, EP_CONTROL, *size, 0, 0, &d->ep0);
        r = command(d->end, X.in_p, TRB_TYPE(TRB_EVAL_CTX) | TRB_SLOT(d->slot));
    }
    /* What the controller uses, not what it was told. */
    LINE({ "port=", path(&d->at) }, { "ep0 size=", out_ep(d, 1)[1] >> 16 });
    return r;
}

/* FNV-1a over what the device says about itself. */
static void add_sum(struct usbdev *d, uint32_t len) {
    for (uint32_t i = 0; i < len; i++)
        d->sum = (d->sum ^ d->buf[i]) * 0x100000001B3ull;
}

/* Two sticks of one model differ in their serial number only. */
static int add_serial(struct usbdev *d) {
    uint32_t len = 0;
    if (!d->is_disk || !d->serial)
        return 0;
    int r = control(d, SETUP(0x80, 6, 0x0300u | d->serial, 0x0409, 255), 255, &len);
    if (r == BAD_STALL)
        return unhalt(d, &d->ep0, 1);
    if (!r)
        add_sum(d, len);
    return r;
}

static int describe(struct usbdev *d, struct usb_config *c) {
    const uint8_t *b = d->buf;
    struct usb_devinfo di;
    uint32_t len = 0, size = 0;
    int r = d->speed == USB_FULL ? size0(d, &size) : 0;
    if (r)
        return r;
    r = control(d, SETUP(0x80, 6, 0x0100, 0, 18), 18, &len);
    if (r)
        return r;
    r = usb_parse_device(b, len, d->speed, &di);
    if (r)
        return -r;
    if (size && di.mps0 != size)
        return USB_BAD_MPS0;
    d->serial = b[16];
    d->sum = 1;
    add_sum(d, len);
    LINE({ "device-desc cc=", CC_OK }, { "len=", len }, { "type=", b[1] },
         { "usb=", HEX | b[2] | (uint64_t)b[3] << 8 }, { "mps0=", b[7] },
         { "vid=", HEX | di.vid }, { "pid=", HEX | di.pid }, { "port=", path(&d->at) });

    /* The configuration: its header first, for the total length. The second
     * answer can say something else than the first: the parser goes by what came
     * last and by how much of it came. */
    r = control(d, SETUP(0x80, 6, 0x0200, 0, 9), 9, &len);
    if (r)
        return r;
    if (len != 9)
        return USB_BAD_LEN;
    uint32_t total = b[2] | (uint32_t)b[3] << 8;
    if (total < 9 || total > USB_MAX_TOTAL)
        return USB_BAD_TOTAL;
    r = control(d, SETUP(0x80, 6, 0x0200, 0, total), total, &len);
    if (r)
        return r;
    r = usb_parse_config(b, len, d->speed, c);
    if (r)
        return -r;
    add_sum(d, len);
    static const struct usb_iface none;
    const struct usb_iface *k = c->n_iface ? &c->iface[0] : &none;
    const struct usb_ep *e = k->n_ep ? &k->ep[0] : &none.ep[0];
    LINE({ "config-desc cc=", CC_OK }, { "total=", len }, { "cfg=", c->value }, { "ifaces=", b[4] },
         { "class=", k->cls }, { "sub=", k->sub }, { "proto=", k->proto }, { "ep=", HEX | e->addr },
         { "attr=", e->type }, { "mps=", e->mps }, { "ival=", e->interval }, { "port=", path(&d->at) });

    r = control(d, SETUP(0x00, 9, c->value, 0, 0), 0, 0);
    if (r)
        return r;
    /* V7: only for the log, and the one request that may be refused. */
    r = control(d, SETUP(0x80, 8, 0, 0, 1), 1, &len);
    uint32_t got = !r && len == 1 ? b[0] : 255;
    if (r == BAD_STALL)
        r = unhalt(d, &d->ep0, 1);
    LINE({ "set-config cfg=", c->value }, { "cc=", CC_OK }, { "got=", got }, { "port=", path(&d->at) });
    return r;
}

/* V10: every interface is offered to the drivers. A hub is class 9 and gets no other
 * driver (W1). The boot devices are class 3, subclass 1: protocol 1 is a keyboard, 2 a
 * mouse. 1 if one of them takes it. */
static int take(struct usbdev *d, const struct usb_iface *f) {
    if (f->cls == 9 && !f->bad && !d->n_hid && usb_hub_allowed(&d->at, d->speed)) {
        d->is_hub = 1;
        return 1;
    }
    const struct usb_ep *e = 0;
    for (uint32_t i = 0; i < f->n_ep && !e; i++)
        if (f->ep[i].type == USB_EP_INTR && (f->ep[i].addr & 0x80))
            e = &f->ep[i];
    if (f->bad || f->cls != 3 || f->sub != 1 || (f->proto != 1 && f->proto != 2) || !e ||
        d->n_hid == MAX_HID || d->is_hub)
        return 0;
    struct hid *h = &d->hid[d->n_hid++];
    h->mouse = f->proto == 2;
    h->iface = f->num;
    h->addr = e->addr;
    h->dci = 2u * (e->addr & 15u) + 1u;
    h->mps = e->mps;
    h->exp = e->exp;
    return 1;
}

/* S3: a disk, if no other driver wants the device. */
static int take_disk(struct usbdev *d, const struct usb_iface *f) {
    const struct usb_ep *e[2] = { 0, 0 };     /* out, in */
    if (f->bad || f->cls != 8 || f->sub != 6 || f->proto != 0x50 || d->is_hub || d->n_hid || d->is_disk)
        return 0;
    for (uint32_t i = 0; i < f->n_ep; i++)
        if (f->ep[i].type == USB_EP_BULK && !e[f->ep[i].addr >> 7])
            e[f->ep[i].addr >> 7] = &f->ep[i];
    if (!e[0] || !e[1])
        return 0;
    for (uint32_t in = 0; in < 2; in++)
        d->pipe[in] = (struct pipe){ .dci = 2u * (e[in]->addr & 15u) + in, .mps = e[in]->mps, .addr = e[in]->addr };
    d->unit = f->num;
    d->is_disk = 1;
    return 1;
}

static void offer(struct usbdev *d, const struct usb_config *c) {
    uint32_t taken = 0;
    for (uint32_t i = 0; i < c->n_iface; i++)
        taken |= (uint32_t)take(d, &c->iface[i]) << i;
    for (uint32_t i = 0; i < c->n_iface; i++) {
        const struct usb_iface *f = &c->iface[i];
        if (!(taken >> i & 1) && !take_disk(d, f))
            LINE({ "port=", path(&d->at) }, { "no-driver class=", f->cls }, { "sub=", f->sub },
                 { "proto=", f->proto });
    }
}

static int describe_hub(struct usbdev *d) {
    uint32_t len = 0;
    int r = control(d, SETUP(0xA0, 6, 0x2900, 0, USB_HUB_DESC), USB_HUB_DESC, &len);
    return r ? r : -usb_parse_hub(d->buf, len, &d->hub);
}

/* Tells the controller about every endpoint that a driver took, and about a hub.
 * `again`: they are there already, and their packets are to be counted from 0 (S8). */
static int configure(struct usbdev *d, int again) {
    uint32_t add = 1, last = 1, n_pipe = d->is_disk ? 2 : 0;
    for (uint32_t i = 0; i < d->n_hid + n_pipe; i++) {
        uint32_t dci = i < d->n_hid ? d->hid[i].dci : d->pipe[i - d->n_hid].dci;
        add |= 1u << dci;
        if (dci > last) last = dci;
    }
    in_start(add);
    in_ctx(0)[0] = again ? add & ~1u : 0;     /* dropped first */
    in_slot(d, last);
    for (uint32_t i = 0; i < d->n_hid; i++) {
        struct hid *h = &d->hid[i];
        in_ep(h->dci, EP_INTR_IN, h->mps, h->exp, h->mps, &h->tr);
    }
    for (uint32_t i = 0; i < n_pipe; i++)
        in_ep(d->pipe[i].dci, EP_BULK(i), d->pipe[i].mps, 0, 0, &d->pipe[i].tr);
    return command(d->end, X.in_p, TRB_TYPE(TRB_CONFIG_EP) | TRB_SLOT(d->slot));
}

/* Starts what the drivers took. A disk has its own start, after the scan (S4). */
static int start(struct usbdev *d) {
    int r;
    for (uint32_t i = 0; i < d->n_hid; i++) {
        struct hid *h = &d->hid[i];
        h->buf = page(&h->buf_p);
        if (!h->buf || page_ring(&h->tr))
            return BAD_ROOM;
    }
    if (d->is_disk) {
        if (!d->data_p) {                     /* else a held reader's data is in it */
            d->data_p = pmm_alloc_pages(USB_DATA_ORDER);
            if (!d->data_p)
                return BAD_ROOM;
            d->data = (uint8_t *)(uintptr_t)d->data_p;
            X.pages += 1u << USB_DATA_ORDER;
        }
        if (page_ring(&d->pipe[0].tr) || page_ring(&d->pipe[1].tr))
            return BAD_ROOM;
    }
    r = configure(d, 0);
    for (uint32_t i = 0; i < d->n_hid; i++)
        LINE({ "configure-ep ep=", HEX | d->hid[i].addr }, { "dci=", d->hid[i].dci },
             { "cc=", Q.cc }, { "port=", path(&d->at) });
    if (r)
        return r;
    if (d->is_hub)
        LINE({ "port=", path(&d->at) }, { "hub ports=", d->hub.ports });
    for (uint32_t i = 0; i < d->n_hid; i++) {
        r = control(d, SETUP(0x21, 0x0B, 0, d->hid[i].iface, 0), 0, 0);
        if (r)
            return r;
        LINE({ "set-protocol cc=", CC_OK }, { "port=", path(&d->at) });
    }
    for (uint32_t i = 0; i < d->n_hid; i++) {
        struct hid *h = &d->hid[i];
        if (h->mouse) pointer_start(1);
        uint64_t f = spin_lock_irqsave(&g_lock);
        ask(d, h);
        spin_unlock_irqrestore(&g_lock, f);
        LINE({ "hid-armed port=", path(&d->at) });
        LINE({ "port=", path(&d->at) }, { h->mouse ? "mouse ep=" : "keyboard ep=", HEX | h->addr });
    }
    return 0;
}

/* Sets up what is at d->at. 0, or the reason why it is not used. */
static int setup(struct usbdev *d) {
    struct usb_config c;
    d->end = ktime_mono_ns() + DEVICE_NS;
    int r = port_reset(d);
    if (!r) r = address(d);
    if (!r) r = describe(d, &c);
    if (r)
        return r;
    offer(d, &c);
    if (d->is_hub && (r = describe_hub(d)))
        return r;
    if ((r = add_serial(d)))
        return r;
    return d->is_hub || d->n_hid || d->is_disk ? start(d) : 0;
}

/* V8: nothing of the device stays in use. Its pages go back only when the
 * controller has said that it is done with them. */
static void give_up(struct usbdev *d) {
    int done = 1;
    uint64_t f = spin_lock_irqsave(&g_lock);
    for (uint32_t i = 0; i < d->n_hid; i++) {
        d->hid[i].cur = 0;
        d->hid[i].halted = 0;
        __atomic_store_n(&d->hid[i].let_go, 1, __ATOMIC_RELEASE);
    }
    d->pipe[0].cur = d->pipe[1].cur = 0;
    spin_unlock_irqrestore(&g_lock, f);
    if (d->slot) {
        for (uint32_t dci = 1; d->ctx && dci < 32; dci++)
            if ((out_ep(d, dci)[0] & 7u) == EP_RUNNING)
                command(NO_END, 0, TRB_TYPE(TRB_STOP_EP) | TRB_EP(dci) | TRB_SLOT(d->slot));
    }
    /* It still answers to its address, and the next one may get the same. So its port
     * goes off, and if a hub does not do that, it keeps its slot (W7). */
    if (d->up)
        done = !hub_ask(d->up, NO_END, PORT_CLEAR(PORT_ENABLE, usb_hub_port(&d->at)), 0);
    if (d->slot && done)
        done = !command(NO_END, 0, TRB_TYPE(TRB_DISABLE_SLOT) | TRB_SLOT(d->slot));
    if (!d->up && !X.dead)
        wr32(X.op, OP_PORTSC(d->at.root), PORTSC_PP | PORTSC_PED);
    if (done) {
        if (d->slot)
            X.dcbaa[d->slot] = 0;
        unpage(d->ctx_p);
        unpage(d->ep0.p);
        unpage(d->buf_p);
        for (uint32_t i = 0; i < d->n_hid; i++) {
            unpage(d->hid[i].tr.p);
            unpage(d->hid[i].buf_p);
        }
        unpage(d->pipe[0].tr.p);
        unpage(d->pipe[1].tr.p);
        if (d->data_p) {
            pmm_free_pages(d->data_p, USB_DATA_ORDER);
            X.pages -= 1u << USB_DATA_ORDER;
        }
    }
    f = spin_lock_irqsave(&g_lock);
    d->at.root = d->hub.ports = 0;
    d->slot = d->n_hid = d->is_disk = 0;
    spin_unlock_irqrestore(&g_lock, f);
}

/* ---- disks ---- */

int usb_bulk(struct usbdev *d, int in, void *b, uint32_t len, uint64_t end, uint32_t *got) {
    struct pipe *p = &d->pipe[in];
    uint64_t f = spin_lock_irqsave(&g_lock);
    if (d->lost) {
        spin_unlock_irqrestore(&g_lock, f);
        *got = 0;
        return BAD_XFER;
    }
    p->done = 0;
    p->waiter = current_thread;
    p->cur = ring_put(&p->tr, (uint64_t)(uintptr_t)b, len,
                      TRB_TYPE(TRB_NORMAL) | TRB_IOC | (in ? TRB_ISP : 0));
    wr32(X.db, 4 * d->slot, p->dci);
    for (uint64_t now = ktime_mono_ns(); !p->done && now < end; now = ktime_mono_ns())
        sched_block_timeout(&g_lock, &p->done, ticks(end - now));
    p->cur = 0;                               /* a late event names nothing */
    uint32_t cc = p->done ? p->cc : 0, left = cc ? p->left : len;
    spin_unlock_irqrestore(&g_lock, f);
    *got = left < len ? len - left : 0;
    return cc == CC_OK || cc == CC_SHORT ? 0 : !cc ? BAD_SILENT : cc == CC_STALL ? BAD_STALL : BAD_XFER;
}

/* Nothing is in flight on this endpoint afterwards. One that has halted cannot be
 * stopped, and it may do so at any time (xHCI section 4.8.3). */
static int quiet(struct usbdev *d, uint32_t dci) {
    uint32_t at = TRB_EP(dci) | TRB_SLOT(d->slot);
    int r = send(d->end, 0, TRB_TYPE(TRB_STOP_EP) | at);
    if (r && Q.cc == CC_STATE)
        r = send(d->end, 0, TRB_TYPE(TRB_RESET_EP) | at);
    return r && Q.cc == CC_STATE ? 0 : r;     /* neither: it had stopped before */
}

#define CLEAR_HALT(addr) SETUP(0x02, 1, 0, addr, 0)

/* S8: both sides start afresh. The standard wants this order. */
static int reset_disk(struct usbdev *d) {
    if (++d->resets <= MAX_RESETS)
        LINE({ "port=", path(&d->at) }, { "disk reset n=", d->resets });
    int r = quiet(d, d->pipe[0].dci);
    if (!r) r = quiet(d, d->pipe[1].dci);
    if (!r) r = control(d, SETUP(0x21, 0xFF, 0, d->unit, 0), 0, 0);
    if (!r) r = control(d, CLEAR_HALT(d->pipe[1].addr), 0, 0);
    if (!r) r = control(d, CLEAR_HALT(d->pipe[0].addr), 0, 0);
    if (r)
        return r;
    ring_start(&d->pipe[0].tr);
    ring_start(&d->pipe[1].tr);
    return configure(d, 1);
}

/* The thread only. */
static int fix(struct usbdev *d, int what) {
    struct pipe *p = &d->pipe[what == USB_CLEAR_IN];
    d->end = ktime_mono_ns() + DEVICE_NS;
    if (d->lost && what != USB_DROP)
        return BAD_PORT;
    if (what == USB_RESET)
        return reset_disk(d);
    if (what == USB_DROP) {
        LINE({ "port=", path(&d->at) }, { "lost", NO_VALUE });
        give_up(d);
        return 0;
    }
    int r = unhalt(d, &p->tr, p->dci);
    return r ? r : control(d, CLEAR_HALT(p->addr), 0, 0);
}

int usb_fix(struct usbdev *d, int what) {
    if (current_thread == X.thread)
        return fix(d, what);
    uint64_t f = spin_lock_irqsave(&g_lock);
    d->fix_for = current_thread;
    d->fix = what;
    X.work = 1;
    wake();
    while (d->fix)                            /* it always ends: V5, V6 */
        sched_block_on(&g_lock);
    int r = d->fixed;
    spin_unlock_irqrestore(&g_lock, f);
    return r;
}

/* What the disks' readers wait for. */
static void fix_disks(void) {
    for (struct usbdev *d = g_dev; d < g_dev + MAX_DEV; d++) {
        uint64_t f = spin_lock_irqsave(&g_lock);
        int what = d->fix;
        spin_unlock_irqrestore(&g_lock, f);
        if (!what)
            continue;
        int r = fix(d, what);
        f = spin_lock_irqsave(&g_lock);
        d->fixed = r;
        d->fix = 0;
        sched_unblock(d->fix_for);
        spin_unlock_irqrestore(&g_lock, f);
    }
}

/* V11: starts halted report endpoints again. */
static void repair(void) {
    for (uint32_t i = 0; i < MAX_DEV * MAX_HID; i++) {
        struct usbdev *d = &g_dev[i / MAX_HID];
        struct hid *h = &d->hid[i % MAX_HID];
        uint64_t f = spin_lock_irqsave(&g_lock);
        uint32_t cc = d->at.root ? h->halted : 0, gone = h->gone;
        spin_unlock_irqrestore(&g_lock, f);
        if (!cc)
            continue;
        int say = d->halts++ < MAX_HALTS;
        if (say)
            LINE({ "port=", path(&d->at) }, { "halted cc=", cc }, { "released=", gone });
        d->end = ktime_mono_ns() + DEVICE_NS;
        int r = ++h->row >= MAX_HALTS;
        if (!r) r = unhalt(d, &h->tr, h->dci);
        if (!r) r = control(d, CLEAR_HALT(h->addr), 0, 0);
        if (r) {
            LINE({ "port=", path(&d->at) }, { "lost", NO_VALUE });
            give_up(d);
            continue;
        }
        if (say)
            LINE({ "port=", path(&d->at) }, { "recovered", NO_VALUE });
        f = spin_lock_irqsave(&g_lock);
        h->halted = 0;
        ask(d, h);
        spin_unlock_irqrestore(&g_lock, f);
    }
}

/* ---- the thread ---- */

/* One device: at a root port, or behind the hub `up`. */
static void attach(struct usbdev *up, struct usb_place at) {
    struct usbdev *d = 0;
    int r = BAD_ROOM;
    X.tried++;
    for (uint32_t i = 0; i < MAX_DEV && !d; i++)
        if (!g_dev[i].at.root) d = &g_dev[i];
    if (d) {
        *d = (struct usbdev){ .at = at, .up = up };
        r = setup(d);
    }
    if (r) {
        LINE({ "port=", path(&at) }, { "refused reason=", (uint32_t)r });
        X.refused++;
    } else if (!d->is_hub && !d->n_hid && !d->is_disk) {
        X.unused++;
        r = 1;
    }
    if (d && r)
        give_up(d);
    repair();
}

/* W3: the next hub to search, or 0. Those nearest to a root port come first. */
static struct usbdev *next_hub(void) {
    struct usbdev *h = 0;
    for (struct usbdev *d = g_dev; d < g_dev + MAX_DEV; d++)
        if (d->hub.ports && !d->searched && !d->shut && (!h || d->at.depth < h->at.depth))
            h = d;
    return h;
}

/* W4: power, time, and then one port after the other. */
static int hub_power(struct usbdev *h) {
    uint64_t end = ktime_mono_ns() + DEVICE_NS;
    int r = 0;
    for (uint32_t p = 1; p <= h->hub.ports && !r; p++)
        r = hub_ask(h, end, PORT_SET(PORT_POWER, p), 0);
    if (!r)
        nap(h->hub.power_ms + 100u);
    return r;
}

static void search(struct usbdev *h) {
    uint32_t st;
    h->searched = 1;
    if (hub_power(h))
        return;
    for (uint32_t p = 1; p <= h->hub.ports && X.tried < MAX_TRIES; p++) {
        if (hub_ask(h, ktime_mono_ns() + DEVICE_NS, PORT_STATUS(p), &st))
            return;
        if (st & HUB_CONNECTED)
            attach(h, usb_behind(&h->at, p));
    }
}

void usb_rest(void) {
    nap(100);
    repair();
    fix_disks();
}

/* S4: what a disk is, and its number. */
static void disk_up(struct usbdev *d) {
    uint32_t index = 0, sectors = 0;
    int r = usb_disk_start(d, d->buf, d->data, &index, &sectors);
    if (r) {
        LINE({ "port=", path(&d->at) }, { "refused reason=", (uint32_t)r });
        X.refused++;
        give_up(d);
    } else {
        LINE({ "port=", path(&d->at) }, { "disk index=", index }, { "sectors=", sectors });
    }
}

static void usb_thread(void *arg) {
    (void)arg;
    X.thread = current_thread;
    nap(100);                                 /* USB 2.0 section 7.1.7.3 */
    for (uint32_t p = 1; p <= X.ports && !X.dead && X.tried < MAX_TRIES; p++)
        if (rd32(X.op, OP_PORTSC(p)) & PORTSC_CCS)
            attach(0, (struct usb_place){ .root = (uint8_t)p });
    for (struct usbdev *h; X.tried < MAX_TRIES && (h = next_hub()); )
        search(h);
    if (X.tried == MAX_TRIES)
        LINE({ "scan stopped tried=", X.tried });
    for (uint32_t i = 0; i < MAX_DEV; i++)
        if (g_dev[i].is_disk)
            disk_up(&g_dev[i]);
    uint32_t used = 0;
    for (uint32_t i = 0; i < MAX_DEV; i++)
        used += g_dev[i].at.root != 0;
    LINE({ "scan done used=", used }, { "unused=", X.unused }, { "refused=", X.refused },
         { "pages=", X.pages });
    __atomic_store_n(&X.scanned, 1, __ATOMIC_RELEASE);
    for (;;) {
        uint64_t f = spin_lock_irqsave(&g_lock);
        X.rest = 1;
        while (!X.work)
            sched_block_on(&g_lock);
        X.work = X.rest = 0;
        spin_unlock_irqrestore(&g_lock, f);
        repair();
        fix_disks();
    }
}

int xhci_scanned(void) {
    return !X.up || __atomic_load_n(&X.scanned, __ATOMIC_ACQUIRE);
}

void xhci_start(void) {
    if (X.up && !sched_create(usb_thread, 0, "usb"))
        kputs("[xhci] FAIL thread\r\n");
}

/* ---- bring-up, in the PCI scan ---- */

/* Bounded wait for (reg & mask) == want. 0 on success, -1 on timeout. */
static int wait_reg(volatile uint8_t *b, uint32_t off, uint32_t mask, uint32_t want) {
    for (uint64_t i = 0; i < 50000000ull; i++) {
        if ((rd32(b, off) & mask) == want)
            return 0;
        arch_relax();
    }
    return -1;
}

static uint64_t bar_base(uint8_t bus, uint8_t dev, uint8_t func, uint8_t idx) {
    uint16_t off = (uint16_t)(0x10 + idx * 4);
    uint32_t lo = pcie_read32(bus, dev, func, off);
    uint64_t base = lo & 0xFFFFFFF0u;
    if (((lo >> 1) & 3) == 2)                 /* 64-bit memory BAR */
        base |= (uint64_t)pcie_read32(bus, dev, func, (uint16_t)(off + 4)) << 32;
    return base;
}

/* DDR-1162: device context array, command ring, event ring. */
static int rings_up(volatile uint8_t *cap) {
    uint64_t dcbaa_p;
    uint64_t *dcbaa = zpage(&dcbaa_p), *erst = zpage(&X.erst_p);
    X.cmd.r = zpage(&X.cmd.p);
    X.evt = zpage(&X.evt_p);
    X.in = zpage(&X.in_p);
    X.spare = zpage(&X.spare_p);
    if (!dcbaa || !erst || !X.cmd.r || !X.evt || !X.in || !X.spare) { kputs("[xhci] FAIL alloc\r\n"); return -1; }

    uint32_t hcs2 = rd32(cap, CAP_HCSPARAMS2);
    uint32_t nsp  = (((hcs2 >> 21) & 0x1F) << 5) | ((hcs2 >> 27) & 0x1F);
    if (nsp) {
        uint64_t sp_p; uint64_t *sp = zpage(&sp_p);
        if (!sp || nsp > PAGE_SIZE / 8) { kputs("[xhci] FAIL scratch\r\n"); return -1; }
        for (uint32_t i = 0; i < nsp; i++) {
            uint64_t pg; if (!zpage(&pg)) { kputs("[xhci] FAIL scratch\r\n"); return -1; }
            sp[i] = pg;
        }
        dcbaa[0] = sp_p;
    }
    X.dcbaa = dcbaa;
    erst[0] = X.evt_p;
    erst[1] = RING_TRBS;
    return 0;
}

/* Tells the controller, just reset, where everything is. */
static void rings_on(void) {
    wr32(X.op, OP_CONFIG, X.slots);
    wr64(X.op, OP_DCBAAP, (uint64_t)(uintptr_t)X.dcbaa);    /* low memory: identity-mapped */

    ring_start(&X.cmd);
    wr64(X.op, OP_CRCR, X.cmd.p | CRCR_RCS);

    /* Event ring, interrupter 0: ERSTSZ, ERDP, then ERSTBA. */
    X.evt_i = 0;
    X.evt_cyc = 1;
    wr32(X.ir, IR_ERSTSZ, 1);
    wr64(X.ir, IR_ERDP, X.evt_p);
    wr64(X.ir, IR_ERSTBA, X.erst_p);
}

/* V4: MSI-X to this CPU, which is the boot CPU, or else its clock tick. */
static void events_on(void) {
    if (X.poll)
        return;
    pcie_msix_program(X.bus, X.dev, X.func, X.msix, X.vec, XHCI_MSIX_VEC, lapic_id());
    pcie_intx_disable(X.bus, X.dev, X.func);
    wr32(X.ir, IR_IMAN, 3u);                  /* enabled, nothing pending */
    wr32(X.op, OP_USBCMD, rd32(X.op, OP_USBCMD) | USBCMD_INTE);
}

static void events_find(void) {
    uint8_t bir = 0; uint32_t table = 0;
    X.msix = pcie_msix_find(X.bus, X.dev, X.func, &bir, &table);
    uint64_t at = X.msix ? bar_base(X.bus, X.dev, X.func, bir) : 0;
    if (!at) {
        X.poll = 1;
        kputs("[xhci] irq=tick\r\n");
        return;
    }
    at += table;
    for (uint32_t off = 0; off < XHCI_MSIX_MAP; off += PAGE_SIZE)
        vmm_map(XHCI_MSIX_VBASE + off, (at & ~(uint64_t)(PAGE_SIZE - 1)) + off, VMM_RW | VMM_PCD);
    X.vec = (volatile uint32_t *)(uintptr_t)(XHCI_MSIX_VBASE + (at & (PAGE_SIZE - 1)));
    msix_register(XHCI_MSIX_VEC, take_events);
    LINE({ "irq=", XHCI_MSIX_VEC });
}

/* The specification wants the controller halted before it is reset. */
static int halt(void) {
    wr32(X.op, OP_USBCMD, rd32(X.op, OP_USBCMD) & ~USBCMD_RS);
    return wait_reg(X.op, OP_USBSTS, USBSTS_HCH, USBSTS_HCH);
}
static int reset(void) {
    wr32(X.op, OP_USBCMD, USBCMD_HCRST);
    return wait_reg(X.op, OP_USBCMD, USBCMD_HCRST, 0) < 0 ? -1 : wait_reg(X.op, OP_USBSTS, USBSTS_CNR, 0);
}
static int go(void) {
    wr32(X.op, OP_USBCMD, rd32(X.op, OP_USBCMD) | USBCMD_RS);
    return wait_reg(X.op, OP_USBSTS, USBSTS_HCH, 0);
}

/* ---- a suspend (DDR-1243 section 10) ---- */

/* -1: the thread `usb` has something to do, and it is held. */
static int xhci_idle(void) {
    uint64_t f = spin_lock_irqsave(&g_lock);
    int idle = !X.rest || X.work ? -1 : 1;
    for (uint32_t i = 0; i < MAX_DEV * 2 && idle > 0; i++)
        if (g_dev[i / 2].pipe[i % 2].cur)
            idle = 0;
    spin_unlock_irqrestore(&g_lock, f);
    return idle;
}

static void xhci_stop(void) {
    (void)halt();                             /* what is wrong shows after the reset */
    for (uint32_t i = 0; i < MAX_DEV * MAX_HID; i++) {
        struct hid *h = &g_dev[i / MAX_HID].hid[i % MAX_HID];
        h->cur = 0;
        h->row = 0;
        if (g_dev[i / MAX_HID].at.root)
            release(h);
    }
}

/* One device again. 0, or why it is lost. */
static int again(struct usbdev *d) {
    struct usb_config c;
    uint64_t was = d->sum;
    if (d->up ? d->up->shut : !(rd32(X.op, OP_PORTSC(d->at.root)) & PORTSC_CCS))
        return BAD_PORT;
    d->end = ktime_mono_ns() + DEVICE_NS;
    int r = port_reset(d);
    if (!r) r = address(d);
    if (!r) r = describe(d, &c);
    if (!r) r = add_serial(d);
    if (!r && d->sum != was)
        r = BAD_OTHER;
    if (!r) r = start(d);
    return !r && d->is_hub ? hub_power(d) : r;
}

static void bring_back(struct usbdev *d) {
    uint8_t *buf = d->buf;
    uint64_t buf_p = d->buf_p;
    d->buf_p = X.spare_p;                     /* a held reader may still look at its own */
    int r = again(d);
    d->buf = buf;
    d->buf_p = buf_p;
    if (!r)
        return;
    LINE({ "port=", path(&d->at) }, { "lost in the suspend reason=", (uint32_t)r });
    if (d->is_hub)
        d->shut = 1;                          /* and so is what is behind it */
    if (d->is_disk)
        d->lost = 1;                          /* its reader gives it up */
    else
        give_up(d);
}

/* The caller does the work of the thread `usb`, which is held. */
static int xhci_back(void) {
    struct tcb *usb = X.thread;
    int bad = halt() < 0 || reset() < 0;
    uint64_t f = spin_lock_irqsave(&g_lock);
    if (!bad) {
        uint64_t *sp = (uint64_t *)(uintptr_t)X.dcbaa[0];
        for (uint32_t i = 0; sp && i < PAGE_SIZE / 8 && sp[i]; i++)
            memset((void *)(uintptr_t)sp[i], 0, PAGE_SIZE);
        memset(X.dcbaa + 1, 0, PAGE_SIZE - 8);
        memset(X.evt, 0, PAGE_SIZE);
        rings_on();
    }
    Q.n = 0;
    X.thread = current_thread;
    spin_unlock_irqrestore(&g_lock, f);
    if (!bad) {
        events_on();
        bad = go() < 0;
    }
    X.dead = bad;                             /* a reset may help one that had died */
    for (uint32_t i = 0; i < MAX_DEV; i++) {
        g_dev[i].slot = 0;
        if (g_dev[i].at.root)
            g_dev[i].shut = 0;
    }
    nap(100);                                 /* USB 2.0 section 7.1.7.3 */
    for (uint32_t depth = 0; depth <= USB_HUB_DEPTH; depth++)
        for (struct usbdev *d = g_dev; d < g_dev + MAX_DEV; d++)
            if (d->at.root && d->at.depth == depth && !d->lost)
                bring_back(d);
    f = spin_lock_irqsave(&g_lock);
    X.thread = usb;
    if (X.work)
        wake();
    spin_unlock_irqrestore(&g_lock, f);
    return bad ? -EIO : 0;
}

void xhci_init(uint8_t bus, uint8_t dev, uint8_t func) {
    if (X.up)
        return;                               /* one controller */

    uint32_t cmd = pcie_read32(bus, dev, func, 0x04);
    cmd |= (1u << 1) | (1u << 2);             /* memory space + bus master */
    pcie_write32(bus, dev, func, 0x04, cmd);

    uint64_t base = bar_base(bus, dev, func, 0);
    if (!base) {
        kputs("[xhci] FAIL bar\r\n");
        return;
    }
    for (uint32_t off = 0; off < XHCI_BAR_MAP; off += PAGE_SIZE)
        vmm_map(XHCI_BAR_VBASE + off, base + off, VMM_RW | VMM_PCD);
    volatile uint8_t *cap = (volatile uint8_t *)XHCI_BAR_VBASE;

    /* CAPLENGTH and HCIVERSION share dword 0. Read it as a dword: QEMU's
     * capability region returns 0 for a 16-bit read at offset 2 (measured). */
    uint32_t cap0 = rd32(cap, CAP_CAPLENGTH);
    uint32_t hcs1 = rd32(cap, CAP_HCSPARAMS1);
    volatile uint8_t *op = cap + (cap0 & 0xFF);
    X.op = op;
    X.bus = bus;
    X.dev = dev;
    X.func = func;
    X.ir = cap + (rd32(cap, CAP_RTSOFF) & ~0x1Fu) + 0x20;
    X.db = cap + (rd32(cap, CAP_DBOFF) & ~0x3u);
    X.csz = (rd32(cap, CAP_HCCPARAMS1) & (1u << 2)) ? 64 : 32;
    X.slots = hcs1 & 0xFF;
    X.ports = hcs1 >> 24;

    if (halt() < 0) {
        kputs("[xhci] FAIL halt\r\n");
        return;
    }
    if (reset() < 0) {
        kputs("[xhci] FAIL reset\r\n");
        return;
    }
    LINE({ "up hciver=", HEX | cap0 >> 16 }, { "slots=", X.slots }, { "ports=", X.ports });

    unsigned connected = 0;
    for (uint32_t p = 1; p <= X.ports; p++) {
        uint32_t sc = rd32(op, OP_PORTSC(p));
        if (!(sc & PORTSC_CCS))
            continue;
        connected++;
        LINE({ "port=", p }, { "ccs=", 1 }, { "speed=", PORTSC_SPEED(sc) });
    }
    LINE({ "connected=", connected });

    if (rings_up(cap) < 0)
        return;
    rings_on();
    X.mute = probe_enabled("usbcmd");         /* DDR-1235 D4 */
    events_find();
    events_on();
    if (go() < 0) { kputs("[xhci] FAIL run\r\n"); return; }
    kputs("[xhci] running\r\n");
    X.up = 1;
    power_register(&(const struct power_driver){ "xhci", xhci_idle, xhci_stop, xhci_back });
}
