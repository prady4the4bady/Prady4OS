/* kernel/drivers/input/virtio_input.c — virtio-input tablets, mice (DDR-705) and
 * touch screens (DDR-1245), up to four devices.
 *
 * Reuses the virtio-pci/virtq transport. Sets up the eventq (queue 0) with a pool
 * of writable 8-byte buffers; the device writes one virtio_input_event per buffer
 * and returns it on the used ring. The IRQ handler hands events to the pointer
 * (pointer.c, DDR-1235 P3) or, from a touch screen, to touch.c, and re-arms the
 * buffer (same pattern as the virtio-net RX path).
 */
#include "virtio_input.h"
#include "virtio.h"
#include "virtio_pci.h"
#include "power.h"
#include "errno.h"
#include "pmm.h"
#include "console.h"
#include "irq.h"             /* irq_register / pic_unmask / msix_register */
#include "lapic.h"           /* DDR-714C2: lapic_id() — MSI-X destination */
#include "pointer.h"
#include "touch.h"

extern void irq_register(unsigned irq, void (*fn)(void));   /* kernel/idt.c */

/* Linux input event codes (subset). */
#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_REL 0x02
#define EV_ABS 0x03
#define REL_X     0x00
#define REL_Y     0x01
#define REL_WHEEL 0x08   /* DDR-725: vertical wheel, ±1 per detent */
#define ABS_X  0x00
#define ABS_Y  0x01
#define ABS_MT_SLOT        0x2f
#define ABS_MT_POSITION_X  0x35
#define ABS_MT_POSITION_Y  0x36
#define ABS_MT_TRACKING_ID 0x39
#define BTN_LEFT 0x110

struct virtio_input_event {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} __attribute__((packed));
_Static_assert(sizeof(struct virtio_input_event) == 8, "virtio_input_event = 8 bytes");

#define VI_NBUF 32

#define VI_MAX  4

/* A finger as the device last reported it. id -1: none. */
struct contact { int32_t id; uint32_t raw[2]; };

static struct vi {
    struct virtio_pci_dev dev;
    struct virtq vq;
    uint64_t pool;            /* PMM page: VI_NBUF * 8-byte event buffers */
    uint32_t held;            /* the buttons this device holds (DDR-1235 M3) */
    int      touch;
    uint32_t max[2];          /* touch: the largest value across and down */
    uint32_t slot;            /* touch: the one that the next values are for */
    struct contact finger[TOUCH_SLOTS];
} g_in[VI_MAX];
static unsigned g_n;          /* devices in use */
static int g_touch;           /* one of them is a touch screen */

/* The device's configuration. */
#define CFG_EV_BITS  0x11     /* subsel: event type; a bit for each code */
#define CFG_ABS_INFO 0x12     /* subsel: axis; min, max, ... as 32 bits each */

static unsigned config(struct vi *v, uint8_t select, uint8_t subsel) {
    v->dev.devcfg[0] = select;
    v->dev.devcfg[1] = subsel;
    return v->dev.devcfg[2];                    /* bytes that follow at 8 */
}

static int has(struct vi *v, uint8_t type, unsigned code) {
    return config(v, CFG_EV_BITS, type) > code / 8
        && (v->dev.devcfg[8 + code / 8] >> (code % 8) & 1);
}

static uint32_t largest(struct vi *v, uint8_t axis) {
    if (config(v, CFG_ABS_INFO, axis) < 8)
        return 0;
    return *(volatile uint32_t *)(uintptr_t)(v->dev.devcfg + 12);
}

static uint32_t step(uint32_t raw, uint32_t max) {
    if (raw > max) raw = max;
    return (uint32_t)((uint64_t)raw * (POINTER_STEPS - 1) / max);
}

static void no_fingers(struct vi *v) {
    v->slot = 0;
    for (unsigned i = 0; i < TOUCH_SLOTS; i++)
        v->finger[i].id = -1;
}

static void touch_event(struct vi *v, const struct virtio_input_event *e) {
    if (e->type == EV_SYN) {
        for (unsigned i = 0; i < TOUCH_SLOTS; i++) {
            const uint32_t at[2] = { step(v->finger[i].raw[0], v->max[0]),
                                     step(v->finger[i].raw[1], v->max[1]) };
            touch_slot(i, v->finger[i].id, at);
        }
        touch_report();
    } else if (e->type == EV_ABS && e->code == ABS_MT_SLOT) {
        v->slot = e->value;
    } else if (e->type == EV_ABS && v->slot < TOUCH_SLOTS) {
        struct contact *f = &v->finger[v->slot];
        if (e->code == ABS_MT_TRACKING_ID)
            f->id = (int32_t)e->value;
        else if (e->code == ABS_MT_POSITION_X || e->code == ABS_MT_POSITION_Y)
            f->raw[e->code == ABS_MT_POSITION_Y] = e->value;
    }
}

static void fold_event(struct vi *v, const struct virtio_input_event *e) {
    switch (e->type) {
    case EV_ABS:
        if (e->code == ABS_X || e->code == ABS_Y) pointer_to(e->code == ABS_Y, e->value);
        break;
    case EV_REL:                          /* relative mice */
        if (e->code == REL_X) pointer_by((int)e->value, 0);
        else if (e->code == REL_Y) pointer_by(0, (int)e->value);
        else if (e->code == REL_WHEEL) pointer_wheel((int)e->value);     /* DDR-725 */
        break;
    case EV_KEY:
        if (e->code >= BTN_LEFT && e->code <= BTN_LEFT + 2) {
            uint32_t bit = 1u << (e->code - BTN_LEFT);
            uint32_t now = e->value ? v->held | bit : v->held & ~bit;
            pointer_buttons(v->held, now);
            v->held = now;
        }
        break;
    case EV_SYN:
        pointer_moved();                  /* the report is complete (DDR-1242) */
        break;
    default: break;
    }
}

/* DDR-1025: does a single IRQ drain carry BOTH the press and the release?
 * SYS_MOUSE_POLL exposes current state, not an event queue (DDR-941), so if one
 * drain sets and then clears the button, ring 3 can NEVER observe it -- not
 * because it polled too slowly, but because there was no instant between the two
 * at which it could have looked. The 200 ms the injector waits between the two
 * QMP commands is irrelevant if the guest drains both in one go. */
static volatile uint32_t g_btn_same_drain;
uint32_t virtio_input_btn_same_drain(void) {
    return __atomic_load_n(&g_btn_same_drain, __ATOMIC_RELAXED);
}


/* All buffers that one device has filled. */
static void drain(struct vi *v) {
    uint32_t len;
    int head;
    int budget = 256;                     /* bound work per IRQ */
    int saw_press = 0;                    /* DDR-1025 */
    while (budget-- > 0 && (head = virtq_pop_used(&v->vq, &len)) >= 0) {
        uint64_t buf = v->vq.desc[head].addr;
        virtq_free_chain(&v->vq, head);
        if (len >= sizeof(struct virtio_input_event)) {
            uint32_t b0 = v->held;
            (v->touch ? touch_event : fold_event)(v, (const struct virtio_input_event *)(uintptr_t)buf);
            /* DDR-1025: a press then a release inside ONE drain leaves no
             * instant at which ring 3 could have polled a button-down state. */
            if (!b0 && v->held) saw_press = 1;
            if (saw_press && b0 && !v->held)
                __atomic_add_fetch(&g_btn_same_drain, 1, __ATOMIC_RELAXED);
        }
        struct virtq_buf rb = { buf, sizeof(struct virtio_input_event), 1 };  /* re-arm */
        int h = virtq_add(&v->vq, &rb, 1);
        if (h >= 0)
            virtq_publish(&v->vq, h);
    }
    virtio_pci_notify(&v->dev, &v->vq, 0);
}

/* MSI-X (DDR-714C2): the devices share the vector, so it looks at each. */
static void input_complete(void) {
    for (unsigned i = 0; i < g_n; i++)
        drain(&g_in[i]);
}

static void input_irq(void) {                  /* INTx: shared line — ack-gated */
    for (unsigned i = 0; i < g_n; i++)
        if (virtio_pci_isr_ack(&g_in[i].dev) & 1)
            drain(&g_in[i]);
}

/* Give all event buffers to the device. */
static void input_arm(struct vi *v) {
    for (int i = 0; i < VI_NBUF; i++) {
        struct virtq_buf eb = { v->pool + (uint64_t)i * sizeof(struct virtio_input_event),
                                sizeof(struct virtio_input_event), 1 };
        int h = virtq_add(&v->vq, &eb, 1);
        if (h >= 0)
            virtq_publish(&v->vq, h);
    }
}

/* DDR-1243 */
static int input_idle(void) {
    return 1;                             /* an event is not work under way */
}

static void input_stop(void) {
    for (unsigned i = 0; i < g_n; i++)
        virtio_pci_stop(&g_in[i].dev);
}

static int input_start(void) {
    int bad = 0;
    touch_forget();                       /* the lifting would not be reported */
    for (unsigned i = 0; i < g_n; i++) {
        struct vi *v = &g_in[i];
        struct virtq *const q[] = { &v->vq };
        no_fingers(v);
        pointer_buttons(v->held, 0);      /* nor the release */
        v->held = 0;
        if (virtio_pci_restart(&v->dev, q, 1) != 0) {
            bad = -EIO;
            continue;
        }
        input_arm(v);
        virtio_pci_driver_ok(&v->dev);
        virtio_pci_notify(&v->dev, &v->vq, 0);
    }
    return bad;
}

/* A touch screen, a pointer, or -1 for a device that is neither. */
static int kind(struct vi *v) {
    if (has(v, EV_ABS, ABS_MT_POSITION_X) && has(v, EV_ABS, ABS_MT_POSITION_Y)) {
        v->max[0] = largest(v, ABS_MT_POSITION_X);
        v->max[1] = largest(v, ABS_MT_POSITION_Y);
        return v->max[0] && v->max[1] ? 1 : -1;
    }
    return has(v, EV_ABS, ABS_X) || has(v, EV_REL, REL_X) ? 0 : -1;
}

void virtio_input_init(uint8_t bus, uint8_t dev, uint8_t func) {
    if (g_n >= VI_MAX)
        return;
    struct vi *v = &g_in[g_n];
    if (virtio_pci_attach(&v->dev, bus, dev, func) != 0) {
        kputs("virtio-input: attach failed\r\n");
        return;
    }
    if (!(virtio_pci_negotiate(&v->dev, VIRTIO_F_VERSION_1) & VIRTIO_F_VERSION_1)) {
        kputs("virtio-input: modern negotiation failed\r\n");
        return;
    }
    int k = v->dev.devcfg ? kind(v) : -1;
    if (k < 0 || (k && g_touch)) {        /* contacts of two screens are not told apart */
        kputs("virtio-input: not a pointer, or a second touch screen\r\n");
        virtio_pci_stop(&v->dev);
        return;
    }
    if (virtio_pci_setup_queue(&v->dev, &v->vq, 0) != 0) {     /* eventq */
        kputs("virtio-input: eventq setup failed\r\n");
        return;
    }
    v->pool = pmm_alloc_page();
    if (!v->pool) { kputs("virtio-input: no buffer pool\r\n"); return; }
    v->touch = k;
    no_fingers(v);

    input_arm(v);
    /* DDR-714C2: vector 55, event queue only (queue 0); INTx fallback. */
    int msix = (virtio_pci_msix_setup(&v->dev, 55, lapic_id(), 1) == 0);
    __atomic_store_n(&g_n, g_n + 1, __ATOMIC_RELEASE);     /* before its first interrupt */
    if (msix) {
        msix_register(55, input_complete);
    } else {
        irq_register(v->dev.irq, input_irq);
        pic_unmask(v->dev.irq);
    }
    virtio_pci_driver_ok(&v->dev);
    virtio_pci_notify(&v->dev, &v->vq, 0);
    pointer_start(!k);                    /* a finger needs no picture */
    if (k)
        g_touch = 1;
    static const struct power_driver pw = { "virtio-input", input_idle, input_stop, input_start };
    if (g_n == 1)
        power_register(&pw);
    kputs(k ? "[input] virtio touch screen up (eventq armed)" : "[input] virtio pointer up (eventq armed)");
    kputs(msix ? " msix vec=55\r\n" : "\r\n");
}
