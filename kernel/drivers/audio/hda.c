/* kernel/drivers/audio/hda.c -- DDR-1241 §5.2/§5.3 (C4.4 P2): an Intel HD Audio
 * controller with one output stream, 48 kHz, two channels, 16 bit.
 * hda_init runs in the PCI scan of the boot thread: it polls, with bounds, and
 * does not sleep. Nothing here raises an interrupt; the tick looks after the ring. */
#include <stdint.h>
#include <string.h>
#include "hda.h"
#include "power.h"
#include "hda_codec.h"
#include "../pcie/pcie.h"
#include "console.h"
#include "errno.h"
#include "pmm.h"
#include "vmm.h"

#define HDA_BAR_VBASE 0xFFFFD70000000000ull     /* clear of ECAM/virtio/NVMe/GOP/xHCI */
#define HDA_BAR_MAP   0x4000u

#define GCAP      0x00
#define GCTL      0x08
#define STATESTS  0x0E
#define INTCTL    0x20
#define CORBLBASE 0x40
#define CORBUBASE 0x44
#define CORBWP    0x48
#define CORBRP    0x4A
#define CORBCTL   0x4C
#define CORBSIZE  0x4E
#define RIRBLBASE 0x50
#define RIRBUBASE 0x54
#define RIRBWP    0x58
#define RINTCNT   0x5A
#define RIRBCTL   0x5C
#define RIRBSTS   0x5D
#define RIRBSIZE  0x5E
/* of a stream */
#define SD_CTL    0x00
#define SD_LPIB   0x04
#define SD_CBL    0x08
#define SD_LVI    0x0C
#define SD_FMT    0x12
#define SD_BDPL   0x18
#define SD_BDPU   0x1C
#define SD_RUN    (1u << 1)

#define TAG       1u
#define FMT       0x0011u       /* 48 kHz, 16 bit, two channels */
#define SPINS     1000000u      /* register reads: about a second */

struct bdl { uint64_t addr; uint32_t len, ioc; };

static struct {
    volatile uint8_t  *bar;
    volatile uint32_t *corb, *rirb;
    unsigned ncorb, nrirb, wp, rp;
    uint32_t sd;                /* the output stream's registers */
    uint8_t  cad;
    int16_t *ring;
    uint64_t page, list;        /* of the command rings, of the stream's periods */
    uint8_t  bus, dev, func;
} H;

static uint8_t  rd8(uint32_t o)  { return *(H.bar + o); }
static uint16_t rd16(uint32_t o) { return *(volatile uint16_t *)(H.bar + o); }
static uint32_t rd32(uint32_t o) { return *(volatile uint32_t *)(H.bar + o); }
static void wr8(uint32_t o, uint8_t v)   { *(H.bar + o) = v; }
static void wr16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(H.bar + o) = v; }
static void wr32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(H.bar + o) = v; }

/* Entries of a CORB or RIRB, set to the largest size it offers. 0: neither. */
static unsigned ring_size(uint32_t reg) {
    uint8_t v = rd8(reg);
    if (v & 0x40) { wr8(reg, 2); return 256; }
    if (v & 0x20) { wr8(reg, 1); return 16; }
    return 0;
}

static int wait32(uint32_t reg, uint32_t mask, uint32_t want) {
    for (unsigned i = 0; i < SPINS; i++) {
        if ((rd32(reg) & mask) == want)
            return 0;
        __asm__ volatile("pause");
    }
    return -1;
}

/* One verb and its answer. */
static int verb(void *ctx, uint8_t nid, uint32_t v, uint32_t *r) {
    (void)ctx;
    H.wp = (H.wp + 1) % H.ncorb;
    H.corb[H.wp] = (uint32_t)H.cad << 28 | (uint32_t)nid << 20 | v;
    __asm__ volatile("" ::: "memory");
    wr16(CORBWP, (uint16_t)H.wp);
    for (unsigned i = 0; i < SPINS; i++) {
        if ((rd16(RIRBWP) & 0xFF) % H.nrirb == H.rp) {
            __asm__ volatile("pause");
            continue;
        }
        H.rp = (H.rp + 1) % H.nrirb;
        uint32_t val = H.rirb[2 * H.rp], ex = H.rirb[2 * H.rp + 1];
        wr8(RIRBSTS, 5);                            /* room for the next answer */
        if ((ex & (1u << 4)) || (ex & 0xF) != H.cad)
            continue;                               /* not an answer to this */
        *r = val;
        return 0;
    }
    return -1;
}

static int rings_start(uint64_t page) {
    H.corb = (volatile uint32_t *)(uintptr_t)page;
    H.rirb = (volatile uint32_t *)(uintptr_t)(page + 2048);
    wr8(CORBCTL, 0);
    wr8(RIRBCTL, 0);
    H.ncorb = ring_size(CORBSIZE);
    H.nrirb = ring_size(RIRBSIZE);
    if (!H.ncorb || !H.nrirb)
        return -1;
    wr32(CORBLBASE, (uint32_t)page);
    wr32(CORBUBASE, (uint32_t)(page >> 32));
    wr32(RIRBLBASE, (uint32_t)(page + 2048));
    wr32(RIRBUBASE, (uint32_t)((page + 2048) >> 32));
    wr16(CORBWP, 0);
    wr16(CORBRP, 0x8000);                           /* reset, then let go */
    for (unsigned i = 0; i < SPINS && !(rd16(CORBRP) & 0x8000); i++)
        __asm__ volatile("pause");
    wr16(CORBRP, 0);
    wr16(RIRBWP, 0x8000);
    wr16(RINTCNT, 1);
    H.wp = H.rp = 0;
    wr8(CORBCTL, 2);
    wr8(RIRBCTL, 3);    /* run, and note each answer in RIRBSTS; INTCTL stays 0 */
    return 0;
}

static int stream_setup(uint64_t ring, struct bdl *b) {
    wr32(H.sd + SD_CTL, 1);                         /* reset */
    if (wait32(H.sd + SD_CTL, 1, 1) < 0)
        return -1;
    wr32(H.sd + SD_CTL, 0);
    if (wait32(H.sd + SD_CTL, 1, 0) < 0)
        return -1;
    for (unsigned i = 0; i < HDA_PERIODS; i++)
        b[i] = (struct bdl){ ring + i * HDA_PERIOD_BYTES, HDA_PERIOD_BYTES, 0 };
    wr32(H.sd + SD_CTL, TAG << 20);
    wr32(H.sd + SD_CBL, HDA_PERIODS * HDA_PERIOD_BYTES);
    wr16(H.sd + SD_LVI, HDA_PERIODS - 1);
    wr16(H.sd + SD_FMT, FMT);
    wr32(H.sd + SD_BDPL, (uint32_t)(uintptr_t)b);
    wr32(H.sd + SD_BDPU, (uint32_t)((uint64_t)(uintptr_t)b >> 32));
    return 0;
}

static void say(const char *what, int pins) {
    kline k; kline_init(&k);
    kline_s(&k, "[hda] "); kline_s(&k, what);
    if (pins > 0) {
        kline_s(&k, " codec="); kline_d(&k, H.cad);
        kline_s(&k, " pins="); kline_d(&k, (uint64_t)pins);
    }
    kline_s(&k, "\r\n"); kline_emit(&k);
}

/* Out of reset. Which codecs answered; -1: the reset does not work. */
static int card_on(void) {
    pcie_intx_disable(H.bus, H.dev, H.func);
    if ((pcie_read32(H.bus, H.dev, H.func, 0x00) & 0xFFFF) == 0x8086)
        /* traffic class 0, so that reads see the caches */
        pcie_write32(H.bus, H.dev, H.func, 0x44,
                     pcie_read32(H.bus, H.dev, H.func, 0x44) & ~7u);
    wr32(GCTL, 0);
    if (wait32(GCTL, 1, 0) < 0)
        return -1;
    for (unsigned i = 0; i < 1000; i++)             /* the link needs 100 us in reset */
        (void)rd32(GCTL);
    wr32(GCTL, 1);
    if (wait32(GCTL, 1, 1) < 0)
        return -1;
    uint16_t have = 0;
    for (unsigned i = 0; i < SPINS && !have; i++) {
        have = rd16(STATESTS) & 0x7FFF;
        __asm__ volatile("pause");
    }
    for (unsigned i = 0; i < 5000; i++)             /* the slower ones: 521 us */
        have |= rd16(STATESTS) & 0x7FFF;
    wr32(INTCTL, 0);
    return have;
}

/* ---- DDR-1243 §9: over a suspend ---- */
static void hda_stop(void) {
    hda_run(0);
    wr8(CORBCTL, 0);
    wr8(RIRBCTL, 0);
    wr32(GCTL, 0);
    (void)wait32(GCTL, 1, 0);
}

static int hda_start(void) {
    int have = card_on();
    if (have < 0 || !(have & (1 << H.cad)) || rings_start(H.page) != 0 ||
        stream_setup((uint64_t)(uintptr_t)H.ring, (struct bdl *)(uintptr_t)H.list) != 0 ||
        hda_codec_setup(verb, 0, TAG, FMT) <= 0)
        return -EIO;
    return 0;
}

void hda_init(uint8_t bus, uint8_t dev, uint8_t func) {
    if (H.ring)
        return;                                     /* one card */
    uint32_t lo = pcie_read32(bus, dev, func, 0x10);
    uint64_t base = lo & 0xFFFFFFF0u;
    if (((lo >> 1) & 3) == 2)
        base |= (uint64_t)pcie_read32(bus, dev, func, 0x14) << 32;
    if ((lo & 1) || !base) {
        say("no registers", 0);
        return;
    }
    pcie_write32(bus, dev, func, 0x04, pcie_read32(bus, dev, func, 0x04) | 6u);
    H.bus = bus;
    H.dev = dev;
    H.func = func;
    for (uint32_t off = 0; off < HDA_BAR_MAP; off += PAGE_SIZE)
        vmm_map(HDA_BAR_VBASE + off, base + off, VMM_RW | VMM_PCD);
    H.bar = (volatile uint8_t *)HDA_BAR_VBASE;

    int have = card_on();
    if (have < 0) {
        say("reset stuck", 0);
        return;
    }
    uint16_t cap = rd16(GCAP);
    if (!have || !(cap >> 12)) {
        say(have ? "no output stream" : "no codec", 0);
        return;
    }
    H.sd = 0x80u + 0x20u * ((cap >> 8) & 0xF);      /* the first one after the inputs */

    uint64_t page = pmm_alloc_page(), list = pmm_alloc_page();
    uint64_t ring = pmm_alloc_pages(4);             /* 64 KiB */
    if (page && list && ring) {
        memset((void *)(uintptr_t)page, 0, PAGE_SIZE);
        memset((void *)(uintptr_t)ring, 0, 16u * PAGE_SIZE);
        if (rings_start(page) == 0 &&
            stream_setup(ring, (struct bdl *)(uintptr_t)list) == 0) {
            for (; H.cad < 15; H.cad++) {
                int pins = have & (1 << H.cad)
                         ? hda_codec_setup(verb, 0, TAG, FMT) : 0;
                if (pins > 0) {
                    H.ring = (int16_t *)(uintptr_t)ring;
                    H.page = page;
                    H.list = list;
                    say("ready", pins);
                    power_register(&(const struct power_driver){
                        "hda", audio_quiet, hda_stop, hda_start });
                    return;
                }
            }
        }
        wr8(CORBCTL, 0);
        wr8(RIRBCTL, 0);
        wr32(GCTL, 0);                              /* it must not write to the pages any more */
        if (wait32(GCTL, 1, 0) < 0) {
            say("reset stuck", 0);
            return;                                 /* keep them */
        }
    }
    if (page) pmm_free_page(page);
    if (list) pmm_free_page(list);
    if (ring) pmm_free_pages(ring, 4);
    say("no output", 0);
}

int16_t *hda_ring(void) { return H.ring; }

void hda_run(int on) {
    wr32(H.sd + SD_CTL, TAG << 20 | (on ? SD_RUN : 0));
}

unsigned hda_period(void) {
    return rd32(H.sd + SD_LPIB) / HDA_PERIOD_BYTES % HDA_PERIODS;
}
