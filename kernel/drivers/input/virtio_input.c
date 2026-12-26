/* kernel/drivers/input/virtio_input.c — virtio-input tablet or mouse (DDR-705).
 *
 * Reuses the virtio-pci/virtq transport. Sets up the eventq (queue 0) with a pool
 * of writable 8-byte buffers; the device writes one virtio_input_event per buffer
 * and returns it on the used ring. The IRQ handler hands events to the pointer
 * (pointer.c, DDR-1235 P3) and re-arms the buffer (same pattern as the
 * virtio-net RX path).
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
#define BTN_LEFT 0x110

struct virtio_input_event {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} __attribute__((packed));
_Static_assert(sizeof(struct virtio_input_event) == 8, "virtio_input_event = 8 bytes");

#define VI_NBUF 32

static struct virtio_pci_dev g_dev;
static struct virtq g_vq;
static uint64_t g_pool;           /* PMM page: VI_NBUF * 8-byte event buffers */
static int g_up;
static uint32_t g_held;           /* the buttons this device holds (DDR-1235 M3) */

static void fold_event(const struct virtio_input_event *e) {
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
            uint32_t now = e->value ? g_held | bit : g_held & ~bit;
            pointer_buttons(g_held, now);
            g_held = now;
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


/* Completion body, shared by INTx and MSI-X (DDR-714C2). */
static void input_complete(void) {
    uint32_t len;
    int head;
    int budget = 256;                     /* bound work per IRQ */
    int saw_press = 0;                    /* DDR-1025 */
    while (budget-- > 0 && (head = virtq_pop_used(&g_vq, &len)) >= 0) {
        uint64_t buf = g_vq.desc[head].addr;
        virtq_free_chain(&g_vq, head);
        if (len >= sizeof(struct virtio_input_event)) {
            uint32_t b0 = g_held;
            fold_event((const struct virtio_input_event *)(uintptr_t)buf);
            /* DDR-1025: a press then a release inside ONE drain leaves no
             * instant at which ring 3 could have polled a button-down state. */
            if (!b0 && g_held) saw_press = 1;
            if (saw_press && b0 && !g_held)
                __atomic_add_fetch(&g_btn_same_drain, 1, __ATOMIC_RELAXED);
        }
        struct virtq_buf rb = { buf, sizeof(struct virtio_input_event), 1 };  /* re-arm */
        int h = virtq_add(&g_vq, &rb, 1);
        if (h >= 0)
            virtq_publish(&g_vq, h);
    }
    virtio_pci_notify(&g_dev, &g_vq, 0);
}

static void input_irq(void) {                  /* INTx: shared line — ack-gated */
    uint8_t isr = virtio_pci_isr_ack(&g_dev);
    if (!(isr & 1))
        return;
    input_complete();
}

/* Give all event buffers to the device. */
static void input_arm(void) {
    for (int i = 0; i < VI_NBUF; i++) {
        struct virtq_buf eb = { g_pool + (uint64_t)i * sizeof(struct virtio_input_event),
                                sizeof(struct virtio_input_event), 1 };
        int h = virtq_add(&g_vq, &eb, 1);
        if (h >= 0)
            virtq_publish(&g_vq, h);
    }
}

/* DDR-1243 */
static int input_idle(void) {
    return 1;                             /* an event is not work under way */
}

static void input_stop(void) {
    virtio_pci_stop(&g_dev);
}

static int input_start(void) {
    struct virtq *const q[] = { &g_vq };
    if (virtio_pci_restart(&g_dev, q, 1) != 0)
        return -EIO;
    g_held = 0;                           /* the release would not be reported */
    input_arm();
    virtio_pci_driver_ok(&g_dev);
    virtio_pci_notify(&g_dev, &g_vq, 0);
    return 0;
}

void virtio_input_init(uint8_t bus, uint8_t dev, uint8_t func) {
    if (g_up)
        return;                           /* one pointer is enough (ignore extras) */
    if (virtio_pci_attach(&g_dev, bus, dev, func) != 0) {
        kputs("virtio-input: attach failed\r\n");
        return;
    }
    if (!(virtio_pci_negotiate(&g_dev, VIRTIO_F_VERSION_1) & VIRTIO_F_VERSION_1)) {
        kputs("virtio-input: modern negotiation failed\r\n");
        return;
    }
    if (virtio_pci_setup_queue(&g_dev, &g_vq, 0) != 0) {     /* eventq */
        kputs("virtio-input: eventq setup failed\r\n");
        return;
    }
    g_pool = pmm_alloc_page();
    if (!g_pool) { kputs("virtio-input: no buffer pool\r\n"); return; }

    input_arm();
    /* DDR-714C2: vector 55, event queue only (queue 0); INTx fallback. */
    int msix = (virtio_pci_msix_setup(&g_dev, 55, lapic_id(), 1) == 0);
    if (msix) {
        msix_register(55, input_complete);
    } else {
        irq_register(g_dev.irq, input_irq);
        pic_unmask(g_dev.irq);
    }
    virtio_pci_driver_ok(&g_dev);
    virtio_pci_notify(&g_dev, &g_vq, 0);
    g_up = 1;
    pointer_start();
    static const struct power_driver pw = { "virtio-input", input_idle, input_stop, input_start };
    power_register(&pw);
    kputs(msix ? "[input] virtio pointer up (eventq armed) msix vec=55\r\n"
               : "[input] virtio pointer up (eventq armed)\r\n");
}
