/* kernel/drivers/gpu/virtio_gpu.c — VirtIO-GPU 2D framebuffer (ADR-028, DDR-1242).
 *
 * GET_DISPLAY_INFO -> CREATE_2D -> ATTACH_BACKING -> SET_SCANOUT in the boot
 * thread, one command at a time. After that a frame is one batch: transfers of
 * what changed, SET_SCANOUT, FLUSH. The interrupt ends it and starts the next.
 * At most one frame is at the device, and a buffer stays the device's until its
 * answer has come, however late.
 */
#include "virtio_gpu.h"
#include "virtio.h"
#include "virtio_pci.h"
#include "pmm.h"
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
struct gpu_attach_backing { struct gpu_ctrl_hdr hdr; uint32_t resource_id, nr_entries;
                            uint64_t addr; uint32_t length, padding; };
struct gpu_set_scanout { struct gpu_ctrl_hdr hdr; struct disp_rect r; uint32_t scanout_id, resource_id; };
struct gpu_transfer_2d { struct gpu_ctrl_hdr hdr; struct disp_rect r; uint64_t offset;
                         uint32_t resource_id, padding; };
struct gpu_cursor { struct gpu_ctrl_hdr hdr; uint32_t scanout_id, x, y, padding;
                    uint32_t resource_id, hot_x, hot_y, padding2; };
struct gpu_resource_flush { struct gpu_ctrl_hdr hdr; struct disp_rect r; uint32_t resource_id, padding; };

/* ---- requests -------------------------------------------------------------- */
#define GPU_VECTOR  52u
#define SLOTS       8u                  /* a frame needs LIST + 3 */
#define SLOT_BYTES  512u
#define ANSWER_OFF  64u                 /* no request is longer */
#define ANSWER_MAX  (SLOT_BYTES - ANSWER_OFF)
_Static_assert(sizeof(struct gpu_transfer_2d) <= ANSWER_OFF, "request fits");
_Static_assert(sizeof(struct gpu_resp_display_info) <= ANSWER_MAX, "answer fits");
_Static_assert(SLOTS * SLOT_BYTES <= PAGE_SIZE, "slots fit into a page");

#define LIST        4u                  /* rectangles a resource can lack */
#define WAIT_TICKS  500u                /* 5 s */
#define PIECE       100u                /* 1 s, then the caller looks itself */

struct slot { uint8_t *mem; int head; };        /* head -1: free */

struct lack { struct disp_rect r[LIST]; unsigned n; };

/* A sleeping caller, on its own stack. got: 1, or -EIO. */
struct note { struct note *next; struct tcb *t; uint64_t need; int got; };

static struct {
    struct virtio_pci_dev dev;
    struct virtq vq;                    /* control queue (0) */
    spinlock_t lk;                      /* all below */
    struct slot slot[SLOTS];
    uint8_t *fb;
    uint32_t w, h, stride;
    int up, msix;
    unsigned nres;                      /* host resources 1..nres (DDR-721) */
    unsigned next;                      /* index of the one the next frame fills */
    struct lack lack[2];                /* what each does not have yet */
    unsigned open;                      /* unanswered commands */
    int bad;                            /* one of the frame's was refused */
    uint64_t started, ended;            /* frames */
    struct note *notes;
    uint64_t transfers, kicks, by_irq, by_hand;
    int hold, spoil;                    /* the gate's */
    int image_new, image_out;           /* the pointer's image: to send, in this frame */
} G;

#define IMAGE_RES  3u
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
    int update;                         /* tell the device the image, or none */
    uint32_t want[2], sent[2];
} P;

/* Send what is due. P.lk held. */
static void pointer_next(void) {
    int on = P.there && P.shown;
    if (!P.up || P.busy)
        return;
    if (!P.update && (!on || (P.want[0] == P.sent[0] && P.want[1] == P.sent[1])))
        return;
    memset(P.cmd, 0, sizeof *P.cmd);
    P.cmd->hdr.type = P.update ? VIRTIO_GPU_CMD_UPDATE_CURSOR : VIRTIO_GPU_CMD_MOVE_CURSOR;
    P.cmd->x = P.want[0];
    P.cmd->y = P.want[1];
    P.cmd->resource_id = on ? IMAGE_RES : 0;
    struct virtq_buf buf = { (uint64_t)(uintptr_t)P.cmd, sizeof *P.cmd, 0 };
    int h = virtq_add(&P.vq, &buf, 1);
    if (h < 0)
        return;
    P.busy = 1;
    P.update = 0;
    P.sent[0] = P.want[0];
    P.sent[1] = P.want[1];
    virtq_publish(&P.vq, h);
    virtio_pci_notify(&G.dev, &P.vq, 1);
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
    P.update = 1;
    pointer_reap();
    spin_unlock_irqrestore(&P.lk, fl);
}

void virtio_gpu_pointer_at(uint32_t x, uint32_t y) {
    uint64_t fl = spin_lock_irqsave(&P.lk);
    P.want[0] = x;
    P.want[1] = y;
    if (!P.there) {
        P.there = 1;
        P.update = P.shown;
    }
    pointer_reap();
    spin_unlock_irqrestore(&P.lk, fl);
}

static struct slot *slot_get(void) {
    for (unsigned k = 0; k < SLOTS; k++)
        if (G.slot[k].head < 0)
            return &G.slot[k];
    return 0;
}

/* An empty request in slot s. */
static void *request(struct slot *s, uint32_t type) {
    memset(s->mem, 0, SLOT_BYTES);
    ((struct gpu_ctrl_hdr *)(void *)s->mem)->type = type;
    return s->mem;
}

/* Put slot s's request into the queue. The device sees it after kick(). */
static int put(struct slot *s, uint32_t len, uint32_t answer) {
    uint64_t at = (uint64_t)(uintptr_t)s->mem;
    struct virtq_buf bufs[2] = { { at, len, 0 }, { at + ANSWER_OFF, answer, 1 } };
    s->head = virtq_add(&G.vq, bufs, 2);
    if (s->head < 0)
        return -EIO;
    virtq_publish(&G.vq, s->head);
    G.open++;
    return 0;
}

static void kick(void) {
    G.kicks++;
    virtio_pci_notify(&G.dev, &G.vq, 0);
}

/* The next answer: its type, or 0 when there is none. */
static uint32_t answer(void) {
    uint32_t len;
    int h = virtq_pop_used(&G.vq, &len);
    if (h < 0)
        return 0;
    virtq_free_chain(&G.vq, h);
    G.open--;
    for (unsigned k = 0; k < SLOTS; k++) {
        if (G.slot[k].head == h) {
            G.slot[k].head = -1;
            return ((volatile struct gpu_ctrl_hdr *)(void *)(G.slot[k].mem + ANSWER_OFF))->type;
        }
    }
    return 1;                                   /* no slot of ours: not a success */
}

/* ---- frames ---------------------------------------------------------------- */
static void lacks_all(struct lack *l) {
    l->r[0] = (struct disp_rect){ 0, 0, G.w, G.h };
    l->n = 1;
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
 * device, so every slot is free. */
static void frame_start(void) {
    struct lack *l = &G.lack[G.next];
    uint32_t res = G.next + 1;
    int bad = 0;
    for (unsigned k = 0; k < l->n; k++) {
        struct slot *s = slot_get();
        struct gpu_transfer_2d *t = request(s, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
        t->r = l->r[k];
        t->offset = (uint64_t)t->r.y * G.stride + (uint64_t)t->r.x * 4;
        t->resource_id = G.spoil ? 99 : res;
        G.spoil = 0;
        G.transfers++;
        bad |= put(s, sizeof *t, sizeof(struct gpu_ctrl_hdr));
    }
    l->n = 0;
    if (G.image_new) {
        struct slot *s = slot_get();
        struct gpu_transfer_2d *t = request(s, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
        t->r = (struct disp_rect){ 0, 0, SIDE, SIDE };
        t->resource_id = IMAGE_RES;
        G.image_new = 0;
        G.image_out = 1;
        bad |= put(s, sizeof *t, sizeof(struct gpu_ctrl_hdr));
    }
    if (G.nres == 2) {                          /* DDR-721: a flip, no tearing */
        struct slot *s = slot_get();
        struct gpu_set_scanout *c = request(s, VIRTIO_GPU_CMD_SET_SCANOUT);
        c->r = (struct disp_rect){ 0, 0, G.w, G.h };
        c->resource_id = res;
        bad |= put(s, sizeof *c, sizeof(struct gpu_ctrl_hdr));
        G.next ^= 1;
    }
    struct slot *s = slot_get();
    struct gpu_resource_flush *f = request(s, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    f->r = (struct disp_rect){ 0, 0, G.w, G.h };
    f->resource_id = res;
    bad |= put(s, sizeof *f, sizeof(struct gpu_ctrl_hdr));
    G.bad = bad;
    G.started++;
    kick();
}

/* The device has answered all of the frame's commands. lk held. */
static void frame_end(void) {
    G.ended++;
    if (G.bad) {
        lacks_all(&G.lack[0]);
        lacks_all(&G.lack[1]);
    }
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
    uint32_t type;
    while (!G.hold && (type = answer()) != 0) {
        if (type != VIRTIO_GPU_RESP_OK_NODATA)
            G.bad = 1;
        if (!G.open) {
            (*who)++;
            frame_end();
        }
    }
}

static void gpu_isr(void) {
    uint64_t fl = spin_lock_irqsave(&G.lk);
    if (G.up)
        reap(&G.by_irq);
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
    int say = me.got == 1 && G.nres == 2 && G.ended >= 2 && !said;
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
    for (unsigned res = 0; res < 2; res++) {
        if (!n)
            lacks_all(&G.lack[res]);
        for (unsigned k = 0; k < n; k++)
            lacks(&G.lack[res], &r[k]);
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

uint8_t *virtio_gpu_fb(uint32_t *w, uint32_t *h, uint32_t *stride) {
    if (!G.up) return 0;
    if (w) *w = G.w;
    if (h) *h = G.h;
    if (stride) *stride = G.stride;
    return G.fb;
}

void virtio_gpu_info(struct disp_info *i) {
    uint64_t fl = spin_lock_irqsave(&G.lk);
    i->frames = G.ended;
    i->transfers = G.transfers;
    i->kicks = G.kicks;
    i->by_irq = G.by_irq;
    i->by_hand = G.by_hand;
    for (struct note *n = G.notes; n; n = n->next)
        i->waiting++;
    spin_unlock_irqrestore(&G.lk, fl);
}

long virtio_gpu_test(long op, long arg) {
    static uint64_t released;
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

/* ---- bring-up, in the boot thread ------------------------------------------ */

/* One command. Waits with hlt so that a single-threaded QEMU gets to run
 * (ADR-028). The type of the answer, or 0 after 20 s: then the caller gives up,
 * and the slot stays the device's. */
static uint32_t boot_cmd(struct slot *s, uint32_t len, uint32_t answer_len) {
    if (put(s, len, answer_len))
        return 0;
    kick();
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0" : "=r"(fl) :: "memory");
    uint32_t type = 0;
    for (unsigned t = 0; t < 2000 && !(type = answer()); t++) {
        (void)virtio_pci_isr_ack(&G.dev);       /* a shared INTx line must not stay up */
        __asm__ volatile("sti; hlt; cli");
    }
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");
    if (!type)
        kputs("virtio-gpu: no answer\r\n");
    return type;
}

/* Host resource `id`, w by h pixels, with `at` as its memory. */
static int make_resource(uint32_t id, uint32_t w, uint32_t h, const uint8_t *at) {
    struct slot *s = slot_get();
    struct gpu_create_2d *c = request(s, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c->resource_id = id;
    c->format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    c->width = w;
    c->height = h;
    if (boot_cmd(s, sizeof *c, sizeof(struct gpu_ctrl_hdr)) != VIRTIO_GPU_RESP_OK_NODATA)
        return -EIO;
    struct gpu_attach_backing *a = request(s, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    a->resource_id = id;
    a->nr_entries = 1;
    a->addr = (uint64_t)(uintptr_t)at;
    a->length = w * h * 4;
    return boot_cmd(s, sizeof *a, sizeof(struct gpu_ctrl_hdr)) == VIRTIO_GPU_RESP_OK_NODATA
         ? 0 : -EIO;
}

/* A gradient, sent and shown: the first picture, before any program runs. */
static int first_picture(void) {
    for (uint32_t y = 0; y < G.h; y++) {
        uint8_t *row = G.fb + (uint64_t)y * G.stride;
        for (uint32_t x = 0; x < G.w; x++) {
            row[x * 4 + 0] = (uint8_t)x;                /* B */
            row[x * 4 + 1] = (uint8_t)y;                /* G */
            row[x * 4 + 2] = (uint8_t)((x + y) >> 1);   /* R */
            row[x * 4 + 3] = 0xFF;
        }
    }
    const struct disp_rect all = { 0, 0, G.w, G.h };
    struct slot *s = slot_get();
    struct gpu_set_scanout *c = request(s, VIRTIO_GPU_CMD_SET_SCANOUT);
    c->r = all;
    c->resource_id = 1;
    if (boot_cmd(s, sizeof *c, sizeof(struct gpu_ctrl_hdr)) != VIRTIO_GPU_RESP_OK_NODATA)
        return -EIO;
    struct gpu_transfer_2d *t = request(s, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    t->r = all;
    t->resource_id = 1;
    if (boot_cmd(s, sizeof *t, sizeof(struct gpu_ctrl_hdr)) != VIRTIO_GPU_RESP_OK_NODATA)
        return -EIO;
    struct gpu_resource_flush *f = request(s, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    f->r = all;
    f->resource_id = 1;
    return boot_cmd(s, sizeof *f, sizeof(struct gpu_ctrl_hdr)) == VIRTIO_GPU_RESP_OK_NODATA
         ? 0 : -EIO;
}

void virtio_gpu_init(uint8_t bus, uint8_t dev, uint8_t func) {
    if (G.fb)
        return;                                 /* one device */
    if (virtio_pci_attach(&G.dev, bus, dev, func) != 0) {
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
    uint64_t page = pmm_alloc_page();
    if (!page) { kputs("virtio-gpu: no memory for requests\r\n"); return; }
    for (unsigned k = 0; k < SLOTS; k++) {
        G.slot[k].mem = (uint8_t *)(uintptr_t)page + k * SLOT_BYTES;
        G.slot[k].head = -1;
    }
    msix_register(GPU_VECTOR, gpu_isr);
    G.msix = virtio_pci_msix_setup(&G.dev, GPU_VECTOR, lapic_id(), cursor ? 2 : 1) == 0;
    if (cursor && !G.msix)
        P.vq.avail->flags = 1;                  /* then each move looks for itself */
    virtio_pci_driver_ok(&G.dev);

    /* Scanout 0's size if we can use it, else 1024x768. */
    struct slot *s = slot_get();
    G.w = 1024;
    G.h = 768;
    (void)request(s, VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
    uint32_t type = boot_cmd(s, sizeof(struct gpu_ctrl_hdr), sizeof(struct gpu_resp_display_info));
    if (!type)
        return;
    if (type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
        const struct gpu_disp_one *m =
            &((struct gpu_resp_display_info *)(void *)(s->mem + ANSWER_OFF))->pmodes[0];
        if (m->enabled && m->r.w >= 320 && m->r.w <= 1024 && m->r.h >= 240 && m->r.h <= 768) {
            G.w = m->r.w;
            G.h = m->r.h;
        }
    }
    G.stride = G.w * 4;

    /* The framebuffer comes from the PMM pool (phys == virt). */
    uint32_t bytes = G.stride * G.h;
    unsigned order = 0;
    while ((PAGE_SIZE << order) < bytes)
        order++;
    G.fb = (uint8_t *)(uintptr_t)pmm_alloc_pages(order);
    if (!G.fb) { kputs("virtio-gpu: no framebuffer\r\n"); return; }

    if (make_resource(1, G.w, G.h, G.fb) || first_picture()) {
        kputs("virtio-gpu: bring-up failed\r\n");
        return;
    }
    /* DDR-721: a second host resource over the same memory. Frames fill the one
     * that is not shown, then switch to it. Without it frames go into the first. */
    G.nres = make_resource(2, G.w, G.h, G.fb) ? 1 : 2;
    G.next = G.nres - 1;
    lacks_all(&G.lack[1]);
    /* The pointer: its image, and one page for the command. */
    uint64_t img = cursor ? pmm_alloc_pages(2) : 0, cmd = img ? pmm_alloc_page() : 0;
    if (cmd) {
        P.image = (uint8_t *)(uintptr_t)img;
        P.cmd = (struct gpu_cursor *)(uintptr_t)cmd;
        memset(P.image, 0, DISP_POINTER_BYTES);
        cursor = make_resource(IMAGE_RES, SIDE, SIDE, P.image) == 0;
    }
    if (G.open)
        return;                                 /* an answer is still missing */

    uint64_t fl = spin_lock_irqsave(&G.lk);
    G.up = 1;
    if (G.msix)
        G.vq.avail->flags = 0;
    P.up = cmd && cursor;
    spin_unlock_irqrestore(&G.lk, fl);

    kline k; kline_init(&k);
    kline_s(&k, "PRADYOS_GPU_FB_OK "); kline_d(&k, G.w); kline_s(&k, "x"); kline_d(&k, G.h);
    kline_s(&k, " BGRA scanout0 msix="); kline_d(&k, (uint64_t)G.msix);
    kline_s(&k, " resources="); kline_d(&k, G.nres);
    kline_s(&k, " pointer="); kline_d(&k, (uint64_t)P.up);
    kline_s(&k, "\r\n"); kline_emit(&k);
}
