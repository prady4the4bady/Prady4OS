/* DDR-1235 section 13.3, arms N1 to N3: the hub driver's arithmetic on the build
 * host. The words of N3 are worked out by hand from xHCI section 6.2.2. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "usb_desc.h"
#include "usb_hub.h"

static int bad;
#define CHECK(name, ok) do { if (!(ok)) { printf("[usbhub] %s FAIL\n", name); bad = 1; } } while (0)

/* N1. Each input ends at the end of a page: a read behind it ends the test. */
static uint8_t *page_end;
static int parse(const uint8_t *b, uint32_t n, struct usb_hub *h) {
    memset(h, 0xEE, sizeof *h);
    if (n) memcpy(page_end - n, b, n);
    return usb_parse_hub(page_end - n, n, h);
}

static void n1(void) {
    static const uint8_t qemu[] = { 10, 0x29, 8, 0x0A, 0, 1, 0, 0, 0, 0xFF };
    static const uint8_t high[] = { 9, 0x29, 4, 0xE9, 0, 50, 100, 0, 0xFF };
    static const uint8_t many[] = { 71, 0x29, 255, 0x20, 0, 255, 0 };
    struct usb_hub h;
    long size = sysconf(_SC_PAGESIZE);
    uint8_t *p = mmap(0, 2 * (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + size, (size_t)size, PROT_NONE)) {
        CHECK("N1 pages", 0);
        return;
    }
    page_end = p + size;
    CHECK("N1 qemu", !parse(qemu, sizeof qemu, &h) && h.ports == 8 && h.think == 0 && h.power_ms == 2);
    CHECK("N1 high", !parse(high, sizeof high, &h) && h.ports == 4 && h.think == 3 && h.power_ms == 100);
    CHECK("N1 many", !parse(many, sizeof many, &h) && h.ports == 15 && h.think == 1 && h.power_ms == 510);
    for (uint32_t n = 0; n < 7; n++)
        CHECK("N1 short", parse(qemu, n, &h) == -USB_BAD_HUB);
    for (int i = 0; i < 3; i++) {
        static const uint8_t put[3] = { 6, 0x2A, 0 };       /* length, type, ports */
        uint8_t b[sizeof qemu];
        memcpy(b, qemu, sizeof b);
        b[i] = put[i];
        CHECK("N1 field", parse(b, sizeof b, &h) == -USB_BAD_HUB);
    }
}

static void n2(void) {
    CHECK("N2 full", usb_hub_speed(0x00100103, USB_FULL) == USB_FULL);
    CHECK("N2 low", usb_hub_speed(0x00100303, USB_FULL) == USB_LOW);
    CHECK("N2 high", usb_hub_speed(0x00100503, USB_HIGH) == USB_HIGH);
    CHECK("N2 low behind high", usb_hub_speed(0x00100303, USB_HIGH) == USB_LOW);
    CHECK("N2 high behind full", usb_hub_speed(0x00100503, USB_FULL) == 0);
}

/* N3. `up` is the line of the hub that the device is behind, or -1. */
static const struct spot {
    int up;
    uint32_t port, speed, slot, last;
    struct usb_hub hub;
    uint32_t w[3];
} SPOT[] = {
    /* a keyboard at root port 5 */
    { -1,  5, USB_HIGH, 9, 3, { 0, 0, 0 },  { 0x18300000, 0x00050000, 0 } },
    /* a high-speed hub at 5; behind it a mouse, a stick and a full-speed hub */
    { -1,  5, USB_HIGH, 1, 1, { 4, 2, 0 },  { 0x0C300000, 0x04050000, 0x00020000 } },
    {  1,  3, USB_LOW,  9, 3, { 0, 0, 0 },  { 0x18200003, 0x00050000, 0x00000301 } },
    {  1,  2, USB_HIGH, 9, 4, { 0, 0, 0 },  { 0x20300002, 0x00050000, 0 } },
    {  1,  4, USB_FULL, 2, 1, { 4, 3, 0 },  { 0x0C100004, 0x04050000, 0x00000401 } },
    /* behind that one: the high-speed hub still translates */
    {  4,  1, USB_LOW,  9, 3, { 0, 0, 0 },  { 0x18200014, 0x00050000, 0x00000401 } },
    /* a full-speed hub at 6: nobody has to translate */
    { -1,  6, USB_FULL, 3, 1, { 8, 0, 0 },  { 0x0C100000, 0x08060000, 0 } },
    {  6,  8, USB_FULL, 9, 3, { 0, 0, 0 },  { 0x18100008, 0x00060000, 0 } },
    /* a second high-speed hub behind the first: the nearer one translates */
    {  1,  1, USB_HIGH, 4, 1, { 7, 0, 0 },  { 0x0C300001, 0x07050000, 0 } },
    {  8,  7, USB_LOW,  9, 3, { 0, 0, 0 },  { 0x18200071, 0x00050000, 0x00000704 } },
    /* the largest numbers: root port 15, 15 ports, slot 64 */
    { -1, 15, USB_HIGH, 64, 1, { 15, 3, 0 }, { 0x0C300000, 0x0F0F0000, 0x00030000 } },
    { 10, 15, USB_FULL, 9, 31, { 0, 0, 0 }, { 0xF810000F, 0x000F0000, 0x00000F40 } },
};
#define SPOTS (sizeof SPOT / sizeof SPOT[0])

static void n3(void) {
    static struct usb_place at[SPOTS];
    for (unsigned i = 0; i < SPOTS; i++) {
        const struct spot *s = &SPOT[i];
        if (s->up < 0) {
            at[i] = (struct usb_place){ .root = (uint8_t)s->port };
        } else {
            const struct spot *u = &SPOT[s->up];
            CHECK("N3 hub", usb_hub_allowed(&at[s->up], u->speed));
            at[i] = usb_behind(&at[s->up], s->port);
            usb_translator(&at[i], s->speed, &at[s->up], u->speed, u->slot);
        }
        uint32_t w[3];
        usb_slot_words(&at[i], s->speed, &s->hub, s->last, w);
        if (memcmp(w, s->w, sizeof w)) {
            printf("[usbhub] N3 FAIL: place %u: %08x %08x %08x\n", i, w[0], w[1], w[2]);
            bad = 1;
        }
    }
    /* Five hubs at 5, 5.2, 5.2.3, 5.2.3.4 and 5.2.3.4.1. The device at port 2 of
     * the last one can be anything but a hub. */
    static const uint8_t down[] = { 2, 3, 4, 1, 2 };
    static const struct usb_hub none;
    struct usb_place p = { .root = 5 };
    uint32_t w[3];
    for (unsigned i = 0; i < sizeof down; i++) {
        CHECK("N3 depth", usb_hub_allowed(&p, USB_FULL));
        p = usb_behind(&p, down[i]);
        CHECK("N3 port", usb_hub_port(&p) == down[i]);
    }
    usb_slot_words(&p, USB_FULL, &none, 3, w);
    CHECK("N3 five levels", w[0] == 0x18121432 && w[1] == 0x00050000 && w[2] == 0);
    CHECK("N3 sixth hub", !usb_hub_allowed(&p, USB_FULL) && !usb_hub_allowed(&p, USB_HIGH));
    p = (struct usb_place){ .root = 1 };
    CHECK("N3 hub speed", !usb_hub_allowed(&p, USB_LOW) && !usb_hub_allowed(&p, USB_SUPER));
}

int main(void) {
    n1();
    n2();
    n3();
    if (!bad)
        printf("[usbhub] N1 to N3 ok\n");
    return bad;
}
