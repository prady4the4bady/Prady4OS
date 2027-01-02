/* kernel/drivers/gpu/virtio_gpu.c — VirtIO-GPU 2D framebuffer (ADR-028, DDR-1242).
 *
 * GET_DISPLAY_INFO -> CREATE_2D -> ATTACH_BACKING -> SET_SCANOUT in the boot
 * thread, one command at a time. After that a frame is one batch: transfers of
 * what changed, SET_SCANOUT for each output, FLUSH. The interrupt ends it and
 * starts the next. At most one frame is at the device, and a buffer stays the
 * device's until its answer has come, however late.
 *
 * One framebuffer covers all outputs in use, side by side. When the device
 * reports other outputs, a program asks for the switch (virtio_gpu_switch): a
 * new framebuffer takes the place of the old between two frames.
 */
#include "virtio_gpu.h"
#include "display.h"
#include "virtio.h"
#include "virtio_pci.h"
#include "power.h"
#include "pmm.h"
#include "kheap.h"
#include "console.h"
#include "string.h"
#include "errno.h"
#include "irq.h"
#include "lapic.h"
#include "sched.h"
#include "spinlock.h"

/* ---- 2D control protocol (virtio 1.1 §5.7) -------------------------------- */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO       0x0100
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D     0x0101
#define VIRTIO_GPU_CMD_RESOURCE_UNREF         0x0102
#define VIRTIO_GPU_CMD_SET_SCANOUT            0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH         0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D    0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VIRTIO_GPU_CMD_UPDATE_CURSOR          0x0300
#define VIRTIO_GPU_CMD_MOVE_CURSOR            0x0301
#define VIRTIO_GPU_RESP_OK_NODATA             0x1100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO       0x1101
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM      1

struct gpu_ctrl_hdr {
    uint32_t type, flags;
    uint64_t fence_id;
    uint32_t ctx_id, padding;
};
struct gpu_disp_one { struct disp_rect r; uint32_t enabled, flags; };
struct gpu_resp_display_info { struct gpu_ctrl_hdr hdr; struct gpu_disp_one pmodes[16]; };
struct gpu_create_2d { struct gpu_ctrl_hdr hdr; uint32_t resource_id, format, width, height; };
struct gpu_attach_backing { struct gpu_ctrl_hdr hdr; uint32_t resource_id, nr_entries; };
struct gpu_mem { uint64_t addr; uint32_t length, padding; };      /* nr_entries of these follow */
struct gpu_unref { struct gpu_ctrl_hdr hdr; uint32_t resource_id, padding; };
struct gpu_config { uint32_t events_read, events_clear, num_scanouts, num_capsets; };
#define EVENT_DISPLAY 1u
struct gpu_set_scanout { struct gpu_ctrl_hdr hdr; struct disp_rect r; uint32_t scanout_id, resource_id; };
struct gpu_transfer_2d { struct gpu_ctrl_hdr hdr; struct disp_rect r; uint64_t offset;
                         uint32_t resource_id, padding; };
struct gpu_cursor { struct gpu_ctrl_hdr hdr; uint32_t scanout_id, x, y, padding;
                    uint32_t resource_id, hot_x, hot_y, padding2; };
struct gpu_resource_flush { struct gpu_ctrl_hdr hdr; struct disp_rect r; uint32_t resource_id, padding; };

/* ---- requests -------------------------------------------------------------- */
#define GPU_VECTOR  52u
#define SLOTS       16u                 /* a frame needs LIST + 1 + OUTPUTS + 1; one asks */
#define SLOT_BYTES  512u
#define ANSWER_OFF  64u                 /* no request is longer */
#define ANSWER_MAX  (SLOT_BYTES - ANSWER_OFF)
_Static_assert(sizeof(struct gpu_transfer_2d) <= ANSWER_OFF, "request fits");
_Static_assert(sizeof(struct gpu_resp_display_info) <= ANSWER_MAX, "answer fits");
_Static_assert(SLOTS * SLOT_BYTES <= 2 * PAGE_SIZE, "slots fit into two pages");

#define OUTPUTS     DISP_OUTPUTS
#define MAX_PAGES   VIRTIO_GPU_MAX_PAGES
#define PER_PAGE    (PAGE_SIZE / sizeof(struct gpu_mem))
#define MEM_PAGES   (MAX_PAGES / PER_PAGE)
_Static_assert(4 + 1 + OUTPUTS + 1 + 2 <= SLOTS, "enough slots");

#define LIST        4u                  /* rectangles a resource can lack */
#define WAIT_TICKS  500u                /* 5 s */
#define SLOT_TAKEN  (-2)                /* by one_slot(), not in the queue yet */
#define PIECE       100u                /* 1 s, then the caller looks itself */

/* One command that a thread sleeps for, on its stack. type: the answer's. */
struct one { struct tcb *t; int type; };

enum kind { FRAME, ASK, ONE };
struct slot { uint8_t *mem; int head; enum kind kind; struct one *who; };   /* head -1: free */

struct lack { struct disp_rect r[LIST]; unsigned n; };

/* A sleeping caller, on its own stack. got: 1, or -EIO. */
struct note { struct note *next; struct tcb *t; uint64_t need; int got; };

/* A framebuffer, its host resources (DDR-721: two, filled in turn, so that a
 * flip shows no half picture) and the part that each output shows. */
struct screen {
    uint32_t w, h, stride, pages;
    struct gpu_mem *mem[MEM_PAGES];     /* its pages, as the device wants them */
    uint32_t id[2];
    unsigned nres, next;                /* resources; the one the next frame fills */
    struct lack lack[2];                /* what each does not have yet */
    struct disp_rect out[OUTPUTS];      /* w 0: dark */
    int fresh;                          /* the dark outputs are not told yet */
};

static struct {
    struct virtio_pci_dev dev;
    struct virtq vq;                    /* control queue (0) */
    spinlock_t lk;                      /* all below */
    struct slot slot[SLOTS];
    struct screen scr[2], *s;           /* s: the one that is shown */
    uint32_t gen;                       /* goes up at each switch */
    uint32_t next_id;
    int up, msix;
    unsigned outputs;                   /* the device has */
    uint32_t now[OUTPUTS][2];           /* what it reported last; 0: nothing plugged in */
    uint64_t changes;
    int asked, ask_again;
    unsigned open;                      /* unanswered commands of the frame */
    int bad;                            /* one of them was refused */
    uint64_t started, ended;            /* frames */
    struct note *notes;
    int switching;                      /* a thread is in virtio_gpu_switch() */
    uint64_t transfers, kicks, by_irq, by_hand;
    int hold, spoil;                    /* the gate's */
    int image_new, image_out;           /* the pointer's image: to send, in this frame */
} G;

#define IMAGE_RES  3u                   /* the framebuffers' ids go up from here */
#define SIDE       DISP_POINTER_SIDE

/* The pointer (DDR-1242 section 5). At most one command is at the device; `want`
 * is the newest position. Lock order: G.lk, then P.lk. */
static struct {
    spinlock_t lk;
    struct virtq vq;                    /* cursor queue (1) */
    struct gpu_cursor *cmd;
    uint8_t *image;
    int up, busy;
    int there, shown;                   /* there is a mouse; a program wants it */
    int update;                         /* tell the device the image */
    uint32_t want[2], sent[2];          /* on the desktop; on the output `on` */
    struct disp_rect out[OUTPUTS];      /* as in the shown screen */
    int on;                             /* the output that shows it, or -1 */
} P = { .on = -1 };

/* The output at a place on the desktop, and the place on it. Below a smaller
 * output there is no picture: its lowest line then. P.lk held. */
static int pointer_output(uint32_t at[2]) {
    for (unsigned k = 0; k < OUTPUTS; k++) {
        const struct disp_rect *o = &P.out[k];
        if (at[0] < o->x || at[0] - o->x >= o->w)
            continue;
        at[0] -= o->x;
        if (at[1] >= o->h)
            at[1] = o->h - 1;
        return (int)k;
    }
    return -1;
}

static void pointer_send(uint32_t type, int output, uint32_t res, const uint32_t at[2]) {
    memset(P.cmd, 0, sizeof *P.cmd);
    P.cmd->hdr.type = type;
    P.cmd->scanout_id = (uint32_t)output;
    P.cmd->x = at[0];
    P.cmd->y = at[1];
    P.cmd->resource_id = res;
    struct virtq_buf buf = { (uint64_t)(uintptr_t)P.cmd, sizeof *P.cmd, 0 };
    int h = virtq_add(&P.vq, &buf, 1);      /* there is room: one command at a time */
    P.busy = 1;
    P.sent[0] = at[0];
    P.sent[1] = at[1];
    virtq_publish(&P.vq, h);
    virtio_pci_notify(&G.dev, &P.vq, 1);
}

/* Send what is due. P.lk held. */
static void pointer_next(void) {
    if (!P.up || P.busy)
        return;
    uint32_t at[2] = { P.want[0], P.want[1] };
    int k = P.there && P.shown ? pointer_output(at) : -1;
    if (P.on >= 0 && P.on != k) {               /* take it from the output it left */
        pointer_send(VIRTIO_GPU_CMD_UPDATE_CURSOR, P.on, 0, P.sent);
        P.on = -1;
    } else if (k >= 0 && (P.on != k || P.update)) {
        pointer_send(VIRTIO_GPU_CMD_UPDATE_CURSOR, k, IMAGE_RES, at);
        P.on = k;
        P.update = 0;
    } else if (k >= 0 && (at[0] != P.sent[0] || at[1] != P.sent[1])) {
        pointer_send(VIRTIO_GPU_CMD_MOVE_CURSOR, k, IMAGE_RES, at);
    }
}

/* Look at the answers, then send what waited for them. P.lk held. */
static void pointer_reap(void) {
    uint32_t len;
    int h;
    while (P.up && !__atomic_load_n(&G.hold, __ATOMIC_RELAXED) &&
           (h = virtq_pop_used(&P.vq, &len)) >= 0) {
        virtq_free_chain(&P.vq, h);
        P.busy = 0;
    }
    pointer_next();
}

static void pointer_set(int shown) {
    uint64_t fl = spin_lock_irqsave(&P.lk);
    P.shown = shown;
    P.update = shown;
    pointer_reap();
    spin_unlock_irqrestore(&P.lk, fl);
}

void virtio_gpu_pointer_at(uint32_t x, uint32_t y) {
    uint64_t fl = spin_lock_irqsave(&P.lk);
    P.want[0] = x;
    P.want[1] = y;
    P.there = 1;
    pointer_reap();
    spin_unlock_irqrestore(&P.lk, fl);
}

void virtio_gpu_pointer_gone(void) {
    uint64_t fl = spin_lock_irqsave(&P.lk);
    P.there = 0;
    pointer_reap();
    spin_unlock_irqrestore(&P.lk, fl);
}

void virtio_gpu_inside(uint32_t at[2]) {
    uint32_t on[2] = { at[0], at[1] };
    uint64_t fl = spin_lock_irqsave(&P.lk);
    if (pointer_output(on) >= 0)
        at[1] = on[1];
    spin_unlock_irqrestore(&P.lk, fl);
}

/* The shown screen has these outputs from now on. */
static void pointer_outputs(const struct disp_rect *out) {
    uint64_t fl = spin_lock_irqsave(&P.lk);
    memcpy(P.out, out, sizeof P.out);
    if (P.on >= 0 && !P.out[P.on].w)
        P.on = -1;                              /* went dark, and the pointer with it */
    spin_unlock_irqrestore(&P.lk, fl);
}

/* Not SLOT_TAKEN: a switch writes a request there while frames go on. */
static struct slot *slot_get(void) {
    for (unsigned k = 0; k < SLOTS; k++)
        if (G.slot[k].head == -1)
            return &G.slot[k];
    return 0;
}

/* An empty request in slot s. */
static void *request(struct slot *s, uint32_t type) {
    memset(s->mem, 0, SLOT_BYTES);
    ((struct gpu_ctrl_hdr *)(void *)s->mem)->type = type;
    return s->mem;
}

/* Put slot s's request into the queue; `of`: with that screen's pages after it.
 * The device sees it after kick(). */
static int put(struct slot *s, enum kind kind, uint32_t len, const struct screen *of,
               uint32_t answer) {
    uint64_t at = (uint64_t)(uintptr_t)s->mem;
    struct virtq_buf bufs[2 + MEM_PAGES] = { { at, len, 0 } };
    int n = 1;
    for (uint32_t left = of ? of->pages : 0, k = 0; left; k++) {
        uint32_t here = left < PER_PAGE ? left : (uint32_t)PER_PAGE;
        bufs[n++] = (struct virtq_buf){ (uint64_t)(uintptr_t)of->mem[k],
                                        here * (uint32_t)sizeof(struct gpu_mem), 0 };
        left -= here;
    }
    bufs[n++] = (struct virtq_buf){ at + ANSWER_OFF, answer, 1 };
    s->head = virtq_add(&G.vq, bufs, n);
    if (s->head < 0)
        return -EIO;
    s->kind = kind;
    virtq_publish(&G.vq, s->head);
    if (kind == FRAME)
        G.open++;
    return 0;
}

static void kick(void) {
    G.kicks++;
    virtio_pci_notify(&G.dev, &G.vq, 0);
}

/* The slot of the next answer, or 0 when there is none. The slot is free again;
 * its answer can be read until the lock is let go. */
static struct slot *answered(void) {
    uint32_t len;
    int h;
    while ((h = virtq_pop_used(&G.vq, &len)) >= 0) {
        virtq_free_chain(&G.vq, h);
        for (unsigned k = 0; k < SLOTS; k++) {
            if (G.slot[k].head == h) {
                G.slot[k].head = -1;
                return &G.slot[k];
            }
        }
    }
    return 0;
}

static uint32_t type_of(const struct slot *s) {
    return ((volatile struct gpu_ctrl_hdr *)(void *)(s->mem + ANSWER_OFF))->type;
}

/* ---- outputs --------------------------------------------------------------- */
/* Ask for the outputs. lk held. */
static void ask(void) {
    struct slot *s = G.asked ? 0 : slot_get();
    G.ask_again = !s;
    if (!s)
        return;
    (void)request(s, VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
    if (put(s, ASK, sizeof(struct gpu_ctrl_hdr), 0, sizeof(struct gpu_resp_display_info)) == 0) {
        G.asked = 1;
        kick();
    }
}

/* Read the answer to ask(). lk held. */
static void outputs_read(const struct slot *s) {
    const struct gpu_disp_one *m =
        ((const struct gpu_resp_display_info *)(const void *)(s->mem + ANSWER_OFF))->pmodes;
    int other = 0;
    if (type_of(s) != VIRTIO_GPU_RESP_OK_DISPLAY_INFO)
        return;
    for (unsigned k = 0; k < G.outputs; k++) {
        uint32_t w = m[k].enabled ? m[k].r.w : 0, h = m[k].enabled ? m[k].r.h : 0;
        other |= w != G.now[k][0] || h != G.now[k][1];
        G.now[k][0] = w;
        G.now[k][1] = h;
    }
    G.changes += other;
}

/* Has the device something to say? lk held. */
static void events(void) {
    volatile struct gpu_config *c = (volatile struct gpu_config *)(volatile void *)G.dev.devcfg;
    if (c->events_read & EVENT_DISPLAY) {
        c->events_clear = EVENT_DISPLAY;
        ask();
    }
}

/* ---- frames ---------------------------------------------------------------- */
static void lacks_all(struct screen *s) {
    for (unsigned k = 0; k < 2; k++) {
        s->lack[k].r[0] = (struct disp_rect){ 0, 0, s->w, s->h };
        s->lack[k].n = 1;
    }
    s->fresh = 1;
}

static void join(struct disp_rect *a, const struct disp_rect *b) {
    uint32_t x2 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    uint32_t y2 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
    if (b->x < a->x) a->x = b->x;
    if (b->y < a->y) a->y = b->y;
    a->w = x2 - a->x;
    a->h = y2 - a->y;
}

static void lacks(struct lack *l, const struct disp_rect *r) {
    if (l->n < LIST) {
        l->r[l->n++] = *r;
        return;
    }
    while (l->n > 1)
        join(&l->r[0], &l->r[--l->n]);
    join(&l->r[0], r);
}

/* Send what the next resource lacks and show it. lk held, no frame at the
 * device, so enough slots are free. */
static void frame_start(void) {
    struct screen *scr = G.s;
    struct lack *l = &scr->lack[scr->next];
    uint32_t res = scr->id[scr->next];
    int bad = 0;
    for (unsigned k = 0; k < l->n; k++) {
        struct slot *s = slot_get();
        struct gpu_transfer_2d *t = request(s, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
        t->r = l->r[k];
        t->offset = (uint64_t)t->r.y * scr->stride + (uint64_t)t->r.x * 4;
        t->resource_id = G.spoil ? 0xFFFFu : res;
        G.spoil = 0;
        G.transfers++;
        bad |= put(s, FRAME, sizeof *t, 0, sizeof(struct gpu_ctrl_hdr));
    }
    l->n = 0;
    if (G.image_new) {
        struct slot *s = slot_get();
        struct gpu_transfer_2d *t = request(s, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
        t->r = (struct disp_rect){ 0, 0, SIDE, SIDE };
        t->resource_id = IMAGE_RES;
        G.image_new = 0;
        G.image_out = 1;
        bad |= put(s, FRAME, sizeof *t, 0, sizeof(struct gpu_ctrl_hdr));
    }
    for (unsigned k = 0; k < G.outputs; k++) {
        if (!scr->out[k].w && !scr->fresh)
            continue;
        struct slot *s = slot_get();
        struct gpu_set_scanout *c = request(s, VIRTIO_GPU_CMD_SET_SCANOUT);
        c->r = scr->out[k];
        c->scanout_id = k;
        c->resource_id = scr->out[k].w ? res : 0;
        bad |= put(s, FRAME, sizeof *c, 0, sizeof(struct gpu_ctrl_hdr));
    }
    scr->fresh = 0;
    scr->next = (scr->next + 1) % scr->nres;
    struct slot *s = slot_get();
    struct gpu_resource_flush *f = request(s, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    f->r = (struct disp_rect){ 0, 0, scr->w, scr->h };
    f->resource_id = res;
    bad |= put(s, FRAME, sizeof *f, 0, sizeof(struct gpu_ctrl_hdr));
    G.bad = bad;
    G.started++;
    kick();
}

/* The device has answered all of the frame's commands. lk held. */
static void frame_end(void) {
    G.ended++;
    if (G.bad)
        lacks_all(G.s);
    if (G.image_out) {
        G.image_out = 0;
        if (G.bad)
            G.image_new = 1;
        else
            pointer_set(1);
    }
    struct note **p = &G.notes;
    while (*p) {
        struct note *n = *p;
        if (n->need > G.ended) {
            p = &n->next;
            continue;
        }
        *p = n->next;
        n->got = G.bad ? -EIO : 1;
        sched_unblock(n->t);
    }
    if (G.notes)
        frame_start();
}

/* Look at the answers. lk held. */
static void reap(uint64_t *who) {
    struct slot *s;
    while (!G.hold && (s = answered()) != 0) {
        if (s->kind == ASK) {
            G.asked = 0;
            outputs_read(s);
        } else if (s->kind == ONE) {
            if (s->who) {
                s->who->type = (int)type_of(s);
                sched_unblock(s->who->t);
            }
        } else {
            if (type_of(s) != VIRTIO_GPU_RESP_OK_NODATA)
                G.bad = 1;
            if (!--G.open) {
                (*who)++;
                frame_end();
            }
        }
    }
    if (G.ask_again)
        ask();
}

static void gpu_isr(void) {
    uint64_t fl = spin_lock_irqsave(&G.lk);
    if (G.up) {
        events();                               /* on the same vector */
        reap(&G.by_irq);
    }
    spin_unlock_irqrestore(&G.lk, fl);
    fl = spin_lock_irqsave(&P.lk);
    pointer_reap();
    spin_unlock_irqrestore(&P.lk, fl);
}

/* Sleep until the first frame that starts from now on has ended. G.lk held; lets
 * go of it. */
static int next_frame(uint64_t fl) {
    struct note me = { G.notes, current_thread, G.started + 1, 0 };
    G.notes = &me;
    if (!G.open)
        frame_start();
    uint64_t end = g_ticks + WAIT_TICKS;
    while (!me.got && g_ticks < end) {
        if (sched_block_timeout(&G.lk, &me.got, G.msix ? PIECE : 1) == -ETIMEDOUT)
            reap(&G.by_hand);                   /* the interrupt was lost */
    }
    if (!me.got) {
        struct note **p = &G.notes;
        while (*p != &me)
            p = &(*p)->next;
        *p = me.next;
    }
    static int said;
    int say = me.got == 1 && G.s->nres == 2 && G.ended >= 2 && !said;
    said |= say;
    spin_unlock_irqrestore(&G.lk, fl);
    if (say)
        kputs("[gpu] page-flip OK\r\n");        /* both resources were shown */
    return me.got == 1 ? 0 : -EIO;
}

int virtio_gpu_present(const struct disp_rect *r, unsigned n) {
    if (!G.up)
        return -EIO;
    uint64_t fl = spin_lock_irqsave(&G.lk);
    if (!display_rects_ok(r, n, G.s->w, G.s->h)) {
        spin_unlock_irqrestore(&G.lk, fl);
        return -EINVAL;
    }
    if (!n)
        lacks_all(G.s);
    for (unsigned k = 0; k < n; k++) {
        lacks(&G.s->lack[0], &r[k]);
        lacks(&G.s->lack[1], &r[k]);
    }
    return next_frame(fl);
}

/* Two programs that set an image at once may mix them for one frame: the later
 * of the two sends its own whole image after that. */
uint8_t *virtio_gpu_pointer_image(void) {
    return P.up ? P.image : 0;
}

int virtio_gpu_pointer_show(void) {
    uint64_t fl = spin_lock_irqsave(&G.lk);
    G.image_new = 1;
    return next_frame(fl);
}

void virtio_gpu_pointer_hide(void) {
    pointer_set(0);
}

int virtio_gpu_size(uint32_t *w, uint32_t *h, uint32_t *stride) {
    if (!G.up) return 0;
    uint64_t fl = spin_lock_irqsave(&G.lk);
    if (w) *w = G.s->w;
    if (h) *h = G.s->h;
    if (stride) *stride = G.s->stride;
    spin_unlock_irqrestore(&G.lk, fl);
    return 1;
}

static uint64_t page_of(const struct screen *s, uint32_t i) {
    return s->mem[i / PER_PAGE][i % PER_PAGE].addr;
}

uint64_t virtio_gpu_page(uint32_t *gen, uint32_t i) {
    uint64_t at = VIRTIO_GPU_AGAIN;
    uint64_t fl = spin_lock_irqsave(&G.lk);
    if (!i)
        *gen = G.gen;
    if (*gen == G.gen)
        at = i < G.s->pages ? page_of(G.s, i) : 0;
    if (at && at != VIRTIO_GPU_AGAIN)
        pmm_incref(at);
    spin_unlock_irqrestore(&G.lk, fl);
    return at;
}

void virtio_gpu_info(struct disp_info *i) {
    uint64_t fl = spin_lock_irqsave(&G.lk);
    if (G.up && !G.msix) {                      /* no interrupt says it */
        events();
        reap(&G.by_hand);
    }
    i->frames = G.ended;
    i->transfers = G.transfers;
    i->kicks = G.kicks;
    i->by_irq = G.by_irq;
    i->by_hand = G.by_hand;
    i->changes = G.changes;
    for (struct note *n = G.notes; n; n = n->next)
        i->waiting++;
    spin_unlock_irqrestore(&G.lk, fl);
}

void virtio_gpu_outputs(struct disp_rect out[DISP_OUTPUTS]) {
    uint64_t fl = spin_lock_irqsave(&G.lk);
    memcpy(out, G.s->out, sizeof G.s->out);
    spin_unlock_irqrestore(&G.lk, fl);
}

static struct slot *one_slot(void);

/* DISP_SLOT (DDR-1242 6.2): is a slot that a switch has taken left alone? */
static long slot_test(long take) {
    static struct slot *mine;
    if (take) {
        struct slot *s = mine ? 0 : one_slot();
        if (!s)
            return -EBUSY;
        memset(s->mem, 0xA5, SLOT_BYTES);
        mine = s;
        return 0;
    }
    if (!mine)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&G.lk);
    long same = mine->head == SLOT_TAKEN;
    for (unsigned k = 0; k < SLOT_BYTES; k++)
        same &= mine->mem[k] == 0xA5;
    if (mine->head == SLOT_TAKEN)
        mine->head = -1;
    mine = 0;
    spin_unlock_irqrestore(&G.lk, fl);
    return same;
}

long virtio_gpu_test(long op, long arg) {
    static uint64_t released;
    if (op == DISP_SLOT && G.up)
        return slot_test(arg);
    long r = 0;
    uint64_t fl = spin_lock_irqsave(&G.lk);
    if (!G.up) {
        r = -ENODEV;
    } else if (op == DISP_HOLD) {
        __atomic_store_n(&G.hold, arg != 0, __ATOMIC_RELAXED);
        reap(&released);
        uint64_t pf = spin_lock_irqsave(&P.lk);
        pointer_reap();
        spin_unlock_irqrestore(&P.lk, pf);
    } else if (op == DISP_IRQ) {
        G.vq.avail->flags = arg ? 0 : 1;        /* VIRTQ_AVAIL_F_NO_INTERRUPT */
    } else if (op == DISP_SPOIL) {
        G.spoil = 1;
    } else {
        r = -EINVAL;
    }
    spin_unlock_irqrestore(&G.lk, fl);
    return r;
}

/* ---- one command at a time: bring-up, and making and removing a screen ------- */

/* In the boot thread, which must not sleep: waits with hlt, so that a
 * single-threaded QEMU gets to run (ADR-028), for up to 20 s. */
static uint32_t boot_wait(const struct slot *s) {
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0" : "=r"(fl) :: "memory");
    const struct slot *got = 0;
    for (unsigned t = 0; t < 2000 && (got = answered()) == 0; t++) {
        (void)virtio_pci_isr_ack(&G.dev);       /* a shared INTx line must not stay up */
        __asm__ volatile("sti; hlt; cli");
    }
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");
    return got == s ? type_of(s) : 0;
}

/* Send slot s's request and wait for its answer: the type, or 0 when none came.
 * Then the slot, and the memory that the request names, stay the device's. */
static uint32_t one(struct slot *s, uint32_t len, const struct screen *of, uint32_t answer) {
    struct one me = { current_thread, 0 };
    uint32_t type;
    if (!G.up) {
        if (put(s, ONE, len, of, answer))
            return 0;
        kick();
        type = boot_wait(s);
    } else {
        uint64_t fl = spin_lock_irqsave(&G.lk);
        s->who = &me;
        if (put(s, ONE, len, of, answer) == 0) {
            kick();
            uint64_t end = g_ticks + WAIT_TICKS;
            while (!me.type && g_ticks < end)
                if (sched_block_timeout(&G.lk, &me.type, G.msix ? PIECE : 1) == -ETIMEDOUT)
                    reap(&G.by_hand);
        }
        s->who = 0;
        spin_unlock_irqrestore(&G.lk, fl);
        type = (uint32_t)me.type;
    }
    if (!type)
        kputs("virtio-gpu: no answer\r\n");
    return type;
}

/* A free slot for one(). Only the boot thread or the thread that switches takes
 * one, and frames leave enough of them. */
static struct slot *one_slot(void) {
    uint64_t fl = spin_lock_irqsave(&G.lk);
    struct slot *s = slot_get();
    if (s) {
        s->head = SLOT_TAKEN;
        s->who = 0;
    }
    spin_unlock_irqrestore(&G.lk, fl);
    return s;
}

static int done(uint32_t type) {
    return type == VIRTIO_GPU_RESP_OK_NODATA ? 0 : type ? -EIO : -ETIMEDOUT;
}

static int resource_make(uint32_t id, uint32_t w, uint32_t h, const struct screen *of) {
    struct slot *s = one_slot();
    if (!s)
        return -EIO;
    struct gpu_create_2d *c = request(s, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c->resource_id = id;
    c->format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    c->width = w;
    c->height = h;
    int rc = done(one(s, sizeof *c, 0, sizeof(struct gpu_ctrl_hdr)));
    if (rc || !(s = one_slot()))
        return rc ? rc : -EIO;
    struct gpu_attach_backing *a = request(s, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    a->resource_id = id;
    a->nr_entries = of->pages;
    return done(one(s, sizeof *a, of, sizeof(struct gpu_ctrl_hdr)));
}

static int resource_drop(uint32_t id) {
    struct slot *s = one_slot();
    if (!s)
        return -EIO;
    struct gpu_unref *u = request(s, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    u->resource_id = id;
    /* A refusal means that there is no such resource. */
    return one(s, sizeof *u, 0, sizeof(struct gpu_ctrl_hdr)) ? 0 : -ETIMEDOUT;
}

static void pages_drop(struct screen *s) {
    for (uint32_t i = 0; i < s->pages; i++)
        ptnode_free((void *)(uintptr_t)page_of(s, i));      /* a program that maps it keeps it */
    s->pages = 0;
    for (unsigned k = 0; k < MEM_PAGES; k++) {
        if (s->mem[k])
            pmm_free_page((uint64_t)(uintptr_t)s->mem[k]);
        s->mem[k] = 0;
    }
}

static int pages_make(struct screen *s, uint32_t n) {
    for (; s->pages < n; s->pages++) {
        struct gpu_mem **m = &s->mem[s->pages / PER_PAGE];
        uint64_t at;
        if (!*m) {
            at = pmm_alloc_page();
            if (!at)
                return -ENOMEM;
            *m = (struct gpu_mem *)(uintptr_t)at;
        }
        at = (uint64_t)(uintptr_t)ptnode_alloc();       /* zeroed; freed like a user page */
        if (!at)
            return -ENOMEM;
        (*m)[s->pages % PER_PAGE] = (struct gpu_mem){ at, PAGE_SIZE, 0 };
    }
    return 0;
}

/* Forget a screen that is not shown. When the device does not answer, its memory
 * is never used again: the device may still read it. */
static void screen_drop(struct screen *s) {
    int lost = 0;
    for (unsigned k = 0; k < 2; k++)
        if (s->id[k])
            lost |= resource_drop(s->id[k]);
    if (lost) {
        s->pages = 0;
        memset(s->mem, 0, sizeof s->mem);
    }
    pages_drop(s);
}

/* Memory and host resources for a screen whose outputs, w and h are set. */
static int screen_make(struct screen *s) {
    s->stride = s->w * 4;
    s->nres = s->next = 0;
    s->id[0] = s->id[1] = 0;
    int rc = pages_make(s, (s->stride * s->h + PAGE_SIZE - 1) / PAGE_SIZE);
    for (unsigned k = 0; k < 2 && !rc; k++) {
        s->id[k] = ++G.next_id;
        rc = resource_make(s->id[k], s->w, s->h, s);
        s->nres += !rc;
    }
    if (rc == -EIO && s->nres)                  /* one is enough, without the flip */
        rc = 0;
    if (rc)
        screen_drop(s);
    lacks_all(s);
    return rc;
}

/* Which outputs to use, and where. lk held. */
static void layout(struct screen *s) {
    memset(s->out, 0, sizeof s->out);
    s->w = s->h = 0;
    for (unsigned k = 0; k < G.outputs; k++) {
        uint32_t w = G.now[k][0], h = G.now[k][1], high = h > s->h ? h : s->h;
        if (w < 320 || w > 4096 || h < 240 || h > 2160)
            continue;
        if ((uint64_t)(s->w + w) * high * 4 > (uint64_t)MAX_PAGES * PAGE_SIZE)
            break;
        s->out[k] = (struct disp_rect){ s->w, 0, w, h };
        s->w += w;
        s->h = high;
    }
    if (!s->w) {
        s->out[0] = (struct disp_rect){ 0, 0, 1024, 768 };
        s->w = 1024;
        s->h = 768;
    }
}

int virtio_gpu_switch(void) {
    if (!G.up)
        return -ENODEV;
    uint64_t fl = spin_lock_irqsave(&G.lk);
    if (G.switching) {
        spin_unlock_irqrestore(&G.lk, fl);
        return -EBUSY;
    }
    struct screen *old = G.s, *new = old == &G.scr[0] ? &G.scr[1] : &G.scr[0];
    layout(new);
    int same = memcmp(new->out, old->out, sizeof new->out) == 0;
    G.switching = !same;
    spin_unlock_irqrestore(&G.lk, fl);
    if (same)
        return 0;

    int rc = screen_make(new);
    if (rc == 0) {
        /* A frame of the old one may be at the device. The next is of the new one,
         * and the old one goes only after that. */
        fl = spin_lock_irqsave(&G.lk);
        G.s = new;
        G.gen++;
        pointer_outputs(new->out);
        rc = next_frame(fl);
        screen_drop(old);
    }
    __atomic_store_n(&G.switching, 0, __ATOMIC_RELEASE);
    return rc;
}

/* DDR-1243. The device forgets its resources; what the screens show is all in
 * memory. */
static struct screen g_image;                   /* the pointer's: only its pages are used */

static int gpu_idle(void) {
    uint64_t fl = spin_lock_irqsave(&G.lk);
    int idle = !G.switching && !G.notes && virtq_idle(&G.vq);
    uint64_t pf = spin_lock_irqsave(&P.lk);
    idle = idle && (!P.up || virtq_idle(&P.vq));
    spin_unlock_irqrestore(&P.lk, pf);
    spin_unlock_irqrestore(&G.lk, fl);
    return idle;
}

static void gpu_stop(void) {
    virtio_pci_stop(&G.dev);
}

static int gpu_start(void) {
    struct virtq *const q[] = { &G.vq, &P.vq };
    int pointer = P.up;
    P.up = 0;                                   /* its queue waits for the image */
    if (virtio_pci_restart(&G.dev, q, pointer ? 2 : 1) != 0)
        return -EIO;
    virtio_pci_driver_ok(&G.dev);
    int rc = 0;
    for (unsigned k = 0; k < G.s->nres && !rc; k++)
        rc = resource_make(G.s->id[k], G.s->w, G.s->h, G.s);
    if (!rc && pointer)
        rc = resource_make(IMAGE_RES, SIDE, SIDE, &g_image);
    if (rc)
        return rc;
    uint64_t fl = spin_lock_irqsave(&G.lk);
    lacks_all(G.s);
    uint64_t pf = spin_lock_irqsave(&P.lk);
    P.on = -1;
    P.up = pointer;
    G.image_new = pointer && P.shown;           /* a hidden one stays hidden */
    spin_unlock_irqrestore(&P.lk, pf);
    ask();                                      /* another screen may be plugged in */
    return next_frame(fl);
}

/* A gradient, sent and shown: the first picture, before any program runs. */
static int first_picture(void) {
    const struct screen *scr = G.s;
    for (uint32_t y = 0; y < scr->h; y++) {
        for (uint32_t x = 0; x < scr->w; x++) {
            uint32_t at = y * scr->stride + x * 4;
            uint8_t *px = (uint8_t *)(uintptr_t)page_of(scr, at / PAGE_SIZE) + at % PAGE_SIZE;
            px[0] = (uint8_t)x;                 /* B */
            px[1] = (uint8_t)y;                 /* G */
            px[2] = (uint8_t)((x + y) >> 1);    /* R */
            px[3] = 0xFF;
        }
    }
    struct slot *s = slot_get();
    struct gpu_set_scanout *c = request(s, VIRTIO_GPU_CMD_SET_SCANOUT);
    c->r = scr->out[0];
    c->resource_id = scr->id[0];
    int rc = done(one(s, sizeof *c, 0, sizeof(struct gpu_ctrl_hdr)));
    if (rc)
        return rc;
    struct gpu_transfer_2d *t = request(s, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    t->r = scr->out[0];
    t->resource_id = scr->id[0];
    rc = done(one(s, sizeof *t, 0, sizeof(struct gpu_ctrl_hdr)));
    if (rc)
        return rc;
    struct gpu_resource_flush *f = request(s, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    f->r = scr->out[0];
    f->resource_id = scr->id[0];
    return done(one(s, sizeof *f, 0, sizeof(struct gpu_ctrl_hdr)));
}

void virtio_gpu_init(uint8_t bus, uint8_t dev, uint8_t func) {
    if (G.s)
        return;                                 /* one device */
    if (virtio_pci_attach(&G.dev, bus, dev, func) != 0 || !G.dev.devcfg) {
        kputs("virtio-gpu: attach failed\r\n");
        return;
    }
    if (!(virtio_pci_negotiate(&G.dev, VIRTIO_F_VERSION_1) & VIRTIO_F_VERSION_1)) {
        kputs("virtio-gpu: modern negotiation failed\r\n");
        return;
    }
    if (virtio_pci_setup_queue(&G.dev, &G.vq, 0) != 0) {
        kputs("virtio-gpu: control queue setup failed\r\n");
        return;
    }
    G.vq.avail->flags = 1;                      /* no interrupts while booting */
    int cursor = virtio_pci_setup_queue(&G.dev, &P.vq, 1) == 0;
    uint64_t mem = pmm_alloc_pages(1);
    if (!mem) { kputs("virtio-gpu: no memory for requests\r\n"); return; }
    for (unsigned k = 0; k < SLOTS; k++) {
        G.slot[k].mem = (uint8_t *)(uintptr_t)mem + k * SLOT_BYTES;
        G.slot[k].head = -1;
    }
    msix_register(GPU_VECTOR, gpu_isr);
    G.msix = virtio_pci_msix_setup(&G.dev, GPU_VECTOR, lapic_id(), cursor ? 2 : 1) == 0;
    if (G.msix && virtio_pci_msix_config(&G.dev))
        kputs("virtio-gpu: no interrupt for display changes\r\n");
    if (cursor && !G.msix)
        P.vq.avail->flags = 1;                  /* then each move looks for itself */
    virtio_pci_driver_ok(&G.dev);
    G.outputs = ((volatile struct gpu_config *)(volatile void *)G.dev.devcfg)->num_scanouts;
    if (G.outputs > OUTPUTS)
        G.outputs = OUTPUTS;

    /* The first output's size if it is not too large for the programs that start
     * with the system, else 1024x768. A program may switch later. */
    struct slot *s = slot_get();
    struct screen *scr = &G.scr[0];
    G.s = scr;
    G.next_id = IMAGE_RES;
    (void)request(s, VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
    if (!one(s, sizeof(struct gpu_ctrl_hdr), 0, sizeof(struct gpu_resp_display_info)))
        return;
    outputs_read(s);
    G.changes = 0;
    int fits = G.now[0][0] >= 320 && G.now[0][0] <= 1024 && G.now[0][1] >= 240 && G.now[0][1] <= 768;
    scr->w = fits ? G.now[0][0] : 1024;
    scr->h = fits ? G.now[0][1] : 768;
    scr->out[0] = (struct disp_rect){ 0, 0, scr->w, scr->h };
    int rc = screen_make(scr);
    if (rc || (rc = first_picture()) != 0) {
        kputs(rc == -ENOMEM ? "virtio-gpu: no framebuffer\r\n" : "virtio-gpu: bring-up failed\r\n");
        return;
    }
    scr->lack[0].n = 0;                         /* first_picture() sent it */
    scr->next = scr->nres - 1;

    /* The pointer: its image, and one page for the command. */
    uint64_t img = cursor ? pmm_alloc_pages(2) : 0, cmd = img ? pmm_alloc_page() : 0;
    uint64_t list = cmd ? pmm_alloc_page() : 0;
    if (list) {
        P.image = (uint8_t *)(uintptr_t)img;
        P.cmd = (struct gpu_cursor *)(uintptr_t)cmd;
        memset(P.image, 0, DISP_POINTER_BYTES);
        g_image.mem[0] = (struct gpu_mem *)(uintptr_t)list;
        g_image.mem[0][0] = (struct gpu_mem){ img, DISP_POINTER_BYTES, 0 };
        g_image.pages = 1;
        cursor = resource_make(IMAGE_RES, SIDE, SIDE, &g_image) == 0;
    }
    for (unsigned k = 0; k < SLOTS; k++)
        if (G.slot[k].head != -1)
            return;                             /* an answer is still missing */

    pointer_outputs(scr->out);
    uint64_t fl = spin_lock_irqsave(&G.lk);
    P.up = list && cursor;
    G.up = 1;
    if (G.msix)
        G.vq.avail->flags = 0;
    events();                                   /* what came before the first interrupt */
    spin_unlock_irqrestore(&G.lk, fl);
    static const struct power_driver pw = { "virtio-gpu", gpu_idle, gpu_stop, gpu_start };
    power_register(&pw);

    kline k; kline_init(&k);
    kline_s(&k, "PRADYOS_GPU_FB_OK "); kline_d(&k, scr->w); kline_s(&k, "x"); kline_d(&k, scr->h);
    kline_s(&k, " BGRA scanout0 msix="); kline_d(&k, (uint64_t)G.msix);
    kline_s(&k, " resources="); kline_d(&k, scr->nres);
    kline_s(&k, " pointer="); kline_d(&k, (uint64_t)P.up);
    kline_s(&k, "\r\n"); kline_emit(&k);
}
