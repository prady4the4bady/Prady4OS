/* kernel/drivers/gpu/vga.c -- a picture without UEFI on the VGA cards of emulators (DDR-1281 P1).
 *
 * Two 16-bit ports, index and value. Bochs had them first; QEMU and VirtualBox have
 * them too. A card without enough memory changes the numbers or says nothing, so
 * what counts is what the registers say afterwards. */
#include "vga.h"
#include "errno.h"
#include "io.h"
#include "pcie.h"

enum { R_ID, R_WIDTH, R_HEIGHT, R_BITS, R_ON, R_BANK, R_LINE, R_LINES, R_X, R_Y };
#define ON        0x01u
#define LINEAR    0x40u                 /* the picture memory in one piece at its BAR */
#define KEEP      0x80u                 /* do not clear it */
#define VERSION   0xB0C4u               /* the newest that all three cards know */

static const struct { uint16_t vendor, device; uint8_t bar; } cards[] = {
    { 0x1234, 0x1111, 0x10 },           /* QEMU, Bochs */
    { 0x80EE, 0xBEEF, 0x10 },           /* VirtualBox: VBoxVGA, VBoxSVGA */
    { 0x15AD, 0x0405, 0x14 },           /* VMware SVGA II; VirtualBox: VMSVGA */
};
static const uint16_t sizes[][2] = { { 1280, 800 }, { 1024, 768 }, { 800, 600 } };

static void put(unsigned reg, unsigned v) {
    outw(0x1CE, (uint16_t)reg);
    outw(0x1CF, (uint16_t)v);
}
static unsigned get(unsigned reg) {
    outw(0x1CE, (uint16_t)reg);
    return inw(0x1CF);
}

static int mode(unsigned w, unsigned h, unsigned keep) {
    put(R_ON, 0);
    put(R_WIDTH, w);
    put(R_HEIGHT, h);
    put(R_BITS, 32);
    put(R_LINE, w);
    put(R_X, 0);
    put(R_Y, 0);
    put(R_ON, ON | LINEAR | keep);
    if (get(R_WIDTH) == w && get(R_HEIGHT) == h && get(R_BITS) == 32 && get(R_LINE) == w &&
        get(R_X) == 0 && get(R_Y) == 0 && (get(R_ON) & (ON | LINEAR)) == (ON | LINEAR))
        return 0;
    put(R_ON, 0);
    return -EIO;
}

static uint64_t memory(const struct pcie_device *d, uint8_t bar) {
    uint32_t lo = pcie_read32(d->bus, d->dev, d->func, bar);
    if (lo & 1)
        return 0;                       /* ports */
    uint64_t at = lo & ~0xFu;
    if ((lo >> 1 & 3) == 2)
        at |= (uint64_t)pcie_read32(d->bus, d->dev, d->func, bar + 4) << 32;
    return at;
}

int vga_start(struct boot_fb *fb) {
    for (unsigned i = 0; i < pcie_device_count(); i++) {
        const struct pcie_device *d = pcie_device_get(i);
        unsigned k = 0;
        while (k < 3 && (d->vendor_id != cards[k].vendor || d->device_id != cards[k].device))
            k++;
        if (k == 3)
            continue;
        uint64_t at = memory(d, cards[k].bar);
        put(R_ID, VERSION);
        if (!at || get(R_ID) != VERSION)
            return -1;
        uint32_t cmd = pcie_read32(d->bus, d->dev, d->func, 0x04) & 0xFFFFu;
        pcie_write32(d->bus, d->dev, d->func, 0x04, cmd | 2);
        for (k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
            if (mode(sizes[k][0], sizes[k][1], 0) != 0)
                continue;
            fb->format = BOOT_FB_FMT_BGRX;
            fb->base = at;
            fb->width = fb->stride_px = sizes[k][0];
            fb->height = sizes[k][1];
            return 1;
        }
        return -1;
    }
    return 0;
}

int vga_again(const struct boot_fb *fb) {
    put(R_ID, VERSION);
    return mode(fb->width, fb->height, KEEP);
}
