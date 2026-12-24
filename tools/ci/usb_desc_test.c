/* DDR-1235 P1, arms H1 to H3 of smoke-usbdesc: the kernel's USB descriptor
 * parser on the build host.
 *   cc -Ikernel/drivers/usb tools/ci/usb_desc_test.c kernel/drivers/usb/usb_desc.c
 * Input and result both end where an unreadable page begins, so one byte too
 * far is a fault. Each arm runs in its own process: a fault ends that arm only,
 * and its line says where it happened. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "usb_desc.h"

#define CFG(total, nif, val)            9, 2, (total) & 255, (total) >> 8, nif, val, 0, 0x80, 50
#define IFD(num, alt, nep, c, s, p)     9, 4, num, alt, nep, c, s, p, 0
#define EPD(addr, attr, mps, ival)      7, 5, addr, attr, (mps) & 255, (mps) >> 8, ival
#define HID                             9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0
#define COMP                            6, 0x30, 0, 0, 0, 0
#define DEV(mps0, ncfg)                 18, 1, 0, 2, 0, 0, 0, mps0, 9, 18, 1, 0, 0, 1, 0, 0, 0, ncfg

static const uint8_t KBD[]  = { CFG(34, 1, 1), IFD(0, 0, 1, 3, 1, 1), HID, EPD(0x81, 3, 8, 7) };
static const uint8_t MOU[]  = { CFG(34, 1, 1), IFD(0, 0, 1, 3, 1, 2), HID, EPD(0x81, 3, 4, 10) };
static const uint8_t HUB[]  = { CFG(25, 1, 1), IFD(0, 0, 1, 9, 0, 0), EPD(0x81, 3, 2, 255) };
static const uint8_t STO[]  = { CFG(44, 1, 1), IFD(0, 0, 2, 8, 6, 0x50), EPD(0x81, 2, 1024, 0), COMP,
                                EPD(0x02, 2, 1024, 0), COMP };
/* A keyboard, a mouse with a second setting, and an interface whose setting 0
 * has no endpoint. */
static const uint8_t MIX[]  = { CFG(119, 3, 2), 8, 11, 0, 2, 3, 1, 1, 0,
                                IFD(0, 0, 1, 3, 1, 1), HID, EPD(0x81, 3, 8, 4),
                                IFD(1, 0, 1, 3, 1, 2), HID, EPD(0x82, 3, 8, 4),
                                IFD(1, 1, 1, 3, 0, 0), HID, EPD(0x83, 3, 64, 1),
                                IFD(2, 0, 0, 255, 0, 0), IFD(2, 1, 1, 255, 0, 0),
                                EPD(0x84, 1, 0x1400, 1), 2, 0x25 };
/* Ten interfaces, the first with five endpoints: more than is kept. */
#define IF1(n) IFD(n, 0, 1, 255, 0, 0), EPD(0x85 + (n), 2, 64, 0)
static const uint8_t MANY[] = { CFG(197, 10, 1), IFD(0, 0, 5, 255, 0, 0),
                                EPD(1, 2, 64, 0), EPD(2, 2, 64, 0), EPD(3, 2, 64, 0),
                                EPD(4, 2, 64, 0), EPD(5, 2, 64, 0),
                                IF1(1), IF1(2), IF1(3), IF1(4), IF1(5), IF1(6), IF1(7), IF1(8), IF1(9) };

struct set { const char *name; const uint8_t *b; uint32_t n, speed; };
#define SET(x, sp) { #x, x, sizeof x, sp }
static const struct set SETS[] = { SET(KBD, USB_HIGH), SET(MOU, USB_FULL), SET(HUB, USB_FULL),
                                   SET(STO, USB_SUPER), SET(MIX, USB_HIGH), SET(MANY, USB_FULL) };
#define NSETS (sizeof SETS / sizeof SETS[0])

/* ---- memory with unreadable neighbours ---- */
#define PG 4096u
static uint8_t *in_end;                     /* two readable pages end here */
static struct usb_config *cfg;              /* these end at a page end     */
static struct usb_devinfo *dev;
static const char *where = "";              /* for the fault line */
static uint32_t w_cut, w_byte, w_val;

static uint8_t *guarded(uint32_t pages) {
    uint8_t *m = mmap(0, (pages + 2) * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED || mprotect(m + PG, pages * PG, PROT_READ | PROT_WRITE) != 0) {
        perror("[usbdesc] mmap");
        _exit(2);
    }
    return m + (pages + 1) * PG;
}

static uint8_t *put(const uint8_t *b, uint32_t n) {
    return memcpy(in_end - n, b, n);
}

static void on_fault(int sig) {
    char l[160];
    int n = snprintf(l, sizeof l, "[usbdesc] FAULT (signal %d) in %s cut=%u byte=%u value=%u\n",
                     sig, where, w_cut, w_byte, w_val);
    if (write(1, l, (size_t)n) < 0)
        _exit(3);
    _exit(1);
}

/* ---- H1: good sets give the expected values ---- */
#define CHECK(c) do { if (!(c)) { printf("[usbdesc] H%d: %s:%d: %s\n", arm, where, __LINE__, #c); bad = 1; } } while (0)

static int h1(void) {
    const int arm = 1;
    int bad = 0;
    static const uint8_t D[] = { DEV(64, 1) };
    where = "device";
    CHECK(usb_parse_device(put(D, 18), 18, USB_HIGH, dev) == 0);
    CHECK(dev->mps0 == 64 && dev->vid == 0x1209 && dev->pid == 1 && dev->n_cfg == 1);
    static const uint8_t DS[] = { DEV(9, 1) };
    CHECK(usb_parse_device(put(DS, 18), 18, USB_SUPER, dev) == 0 && dev->mps0 == 512);
    CHECK(usb_parse_device(put(DS, 18), 18, 5, dev) == 0 && dev->mps0 == 512);
    for (uint8_t m = 8; m <= 64; m = (uint8_t)(m * 2)) {
        uint8_t f[] = { DEV(m, 1) };
        CHECK(usb_parse_device(put(f, 18), 18, USB_FULL, dev) == 0 && dev->mps0 == m);
        CHECK(usb_parse_mps0(put(f, 8), 8, USB_FULL) == m);
    }
    CHECK(usb_parse_mps0(put(DS, 8), 8, USB_SUPER) == 512);
    where = "interval";
    for (uint32_t sp = USB_FULL; sp <= 5; sp++) {
        for (uint32_t v = 0; v < 256; v++) {
            uint8_t *b = put(KBD, sizeof KBD);
            b[33] = (uint8_t)v;
            CHECK(usb_parse_config(b, sizeof KBD, sp, cfg) == 0 && cfg->iface[0].n_ep == 1);
            uint32_t x = cfg->iface[0].ep[0].exp, in = v ? v : 1;
            if (sp >= USB_HIGH)
                CHECK(x + 1 == (in > 16 ? 16 : in));
            else                             /* the largest power of two that is not longer */
                CHECK(x < 16 && (1u << x) <= 8 * in && 8 * in < (2u << x));
            if (bad)
                return bad;
        }
    }
    for (uint32_t s = 0; s < NSETS; s++) {
        where = SETS[s].name;
        memset(cfg, 0xEE, sizeof *cfg);
        CHECK(usb_parse_config(put(SETS[s].b, SETS[s].n), SETS[s].n, SETS[s].speed, cfg) == 0);
        const struct usb_iface *i = cfg->iface;
        for (uint32_t k = 0; k < cfg->n_iface; k++)
            CHECK(i[k].num == k && i[k].bad == 0);
        if (SETS[s].b == KBD) {
            CHECK(cfg->n_iface == 1 && cfg->value == 1 && i[0].cls == 3 && i[0].sub == 1 && i[0].proto == 1);
            CHECK(i[0].n_ep == 1 && i[0].ep[0].addr == 0x81 && i[0].ep[0].type == USB_EP_INTR);
            CHECK(i[0].ep[0].mps == 8 && i[0].ep[0].interval == 7 && i[0].ep[0].exp == 6 && i[0].ep[0].mult == 0);
        } else if (SETS[s].b == MOU) {
            CHECK(cfg->n_iface == 1 && i[0].proto == 2 && i[0].n_ep == 1 && i[0].ep[0].mps == 4);
        } else if (SETS[s].b == HUB) {
            CHECK(cfg->n_iface == 1 && i[0].cls == 9 && i[0].n_ep == 1 && i[0].ep[0].interval == 255);
        } else if (SETS[s].b == STO) {
            CHECK(cfg->n_iface == 1 && i[0].cls == 8 && i[0].n_ep == 2);
            CHECK(i[0].ep[0].addr == 0x81 && i[0].ep[1].addr == 0x02 && i[0].ep[1].mps == 1024);
            CHECK(i[0].ep[0].type == USB_EP_BULK && i[0].ep[1].type == USB_EP_BULK && i[0].ep[0].exp == 0);
        } else if (SETS[s].b == MIX) {
            CHECK(cfg->n_iface == 3 && cfg->value == 2);
            CHECK(i[0].proto == 1 && i[0].n_ep == 1 && i[0].ep[0].addr == 0x81);
            CHECK(i[1].proto == 2 && i[1].n_ep == 1 && i[1].ep[0].addr == 0x82);
            CHECK(i[2].cls == 255 && i[2].n_ep == 0);
        } else {
            CHECK(cfg->n_iface == USB_MAX_IFACE && i[0].n_ep == USB_MAX_EP && i[7].ep[0].addr == 0x8C);
        }
    }
    where = "one page";                      /* the longest configuration allowed */
    uint8_t p[PG];
    memset(p, 0, sizeof p);
    memcpy(p, KBD, sizeof KBD);
    p[2] = PG & 255; p[3] = PG >> 8;
    for (uint32_t o = sizeof KBD; o < PG; o += p[o]) {
        p[o] = (uint8_t)(PG - o > 256 ? 254 : PG - o > 254 ? 128 : PG - o);
        p[o + 1] = 0xFF;
    }
    CHECK(usb_parse_config(put(p, PG), PG, USB_HIGH, cfg) == 0 && cfg->n_iface == 1);
    if (!bad)
        printf("[usbdesc] H1 ok sets=%u\n", (unsigned)NSETS);
    return bad;
}

/* ---- H2: one bad set for each rule ---- */
struct patch { uint32_t at; uint8_t v; };
struct badset {
    const char *rule;
    const struct set *s;                     /* 0: the device descriptor */
    uint32_t speed, len;                     /* len 0: all of it         */
    struct patch p[4];                       /* v at offset at; end: at 0, v 0 */
    int want;                                /* the reason, or 0         */
    uint32_t badmask;                        /* with 0: interfaces marked bad */
};
#define S(i) (&SETS[i])
/* Offsets. KBD: interface at 9, HID at 18, endpoint at 27. MIX: association at
 * 9, interface 0 at 17, HID 26, endpoint 35, interface 1 at 42, HID 51,
 * endpoint 60. STO: endpoints at 18 and 31. */
static const struct badset BAD[] = {
    { "device: 17 bytes",          0, USB_HIGH, 17, {{0, 0}}, USB_BAD_LEN, 0 },
    { "device: bLength 17",        0, USB_HIGH, 0, {{0, 17}}, USB_BAD_LEN, 0 },
    { "device: bLength 19",        0, USB_HIGH, 0, {{0, 19}}, USB_BAD_LEN, 0 },
    { "device: type",              0, USB_HIGH, 0, {{1, 2}}, USB_BAD_TYPE, 0 },
    { "device: size 0, high",      0, USB_HIGH, 0, {{7, 8}}, USB_BAD_MPS0, 0 },
    { "device: size 0, full",      0, USB_FULL, 0, {{7, 9}}, USB_BAD_MPS0, 0 },
    { "device: size 0, low",       0, USB_LOW, 0, {{7, 64}}, USB_BAD_MPS0, 0 },
    { "device: size 0, super",     0, USB_SUPER, 0, {{7, 64}}, USB_BAD_MPS0, 0 },
    { "device: no speed",          0, 0, 0, {{7, 64}}, USB_BAD_MPS0, 0 },
    { "device: no configuration",  0, USB_HIGH, 0, {{17, 0}}, USB_BAD_NCFG, 0 },
    { "header: 8 bytes",           S(0), USB_HIGH, 8, {{0, 9}}, USB_BAD_LEN, 0 },
    { "header: bLength 8",         S(0), USB_HIGH, 0, {{0, 8}}, USB_BAD_LEN, 0 },
    { "header: type",              S(0), USB_HIGH, 0, {{1, 4}}, USB_BAD_TYPE, 0 },
    { "total: 8",                  S(0), USB_HIGH, 0, {{2, 8}}, USB_BAD_TOTAL, 0 },
    { "total: more than received", S(0), USB_HIGH, 0, {{2, 35}}, USB_BAD_TOTAL, 0 },
    { "walk: bLength 0",           S(0), USB_HIGH, 0, {{18, 0}}, USB_BAD_WALK, 0 },
    { "walk: bLength 1",           S(0), USB_HIGH, 0, {{18, 1}}, USB_BAD_WALK, 0 },
    { "walk: past the end",        S(0), USB_HIGH, 0, {{27, 8}}, USB_BAD_WALK, 0 },
    { "walk: one byte left",       S(0), USB_HIGH, 0, {{2, 28}}, USB_BAD_WALK, 0 },
    { "walk: header past the end", S(0), USB_HIGH, 0, {{0, 35}}, USB_BAD_WALK, 0 },
    { "interface: 5 bytes",        S(0), USB_HIGH, 0, {{9, 5}, {14, 4}}, USB_BAD_IFLEN, 0 },
    { "interface: 8 bytes",        S(0), USB_HIGH, 0, {{9, 8}, {17, 10}}, USB_BAD_IFLEN, 0 },
    { "interface: setting 0 twice", S(4), USB_HIGH, 0, {{44, 0}}, USB_BAD_IFDUP, 0 },
    { "endpoint: 6 bytes",         S(0), USB_HIGH, 0, {{27, 6}, {2, 33}}, USB_BAD_EPLEN, 0 },
    { "endpoint: no interface",    S(0), USB_HIGH, 0, {{10, 0x24}}, USB_BAD_EPPOS, 0 },
    { "endpoint: number 0",        S(4), USB_HIGH, 0, {{37, 0x80}}, 0, 1 },
    { "endpoint: reserved bits",   S(4), USB_HIGH, 0, {{37, 0x91}}, 0, 1 },
    { "endpoint: size 0",          S(4), USB_HIGH, 0, {{39, 0}}, 0, 1 },
    { "endpoint: interrupt, high", S(4), USB_HIGH, 0, {{39, 1}, {40, 4}}, 0, 1 },
    { "endpoint: 4 transactions",  S(4), USB_HIGH, 0, {{40, 0x18}}, 0, 1 },
    { "endpoint: reserved size bit", S(4), USB_HIGH, 0, {{40, 0x20}}, 0, 1 },
    { "endpoint: repeated",        S(4), USB_HIGH, 0, {{62, 0x81}}, 0, 2 },
    { "endpoint: bulk, high",      S(3), USB_HIGH, 0, {{0, 0}}, 0, 1 },
    { "endpoint: bulk, full",      S(3), USB_FULL, 0, {{0, 0}}, 0, 1 },
    { "endpoint: bulk, low",       S(5), USB_LOW, 0, {{0, 0}}, 0, 0xFF },
    { "endpoint: interrupt, full", S(4), USB_FULL, 0, {{39, 65}}, 0, 1 },
    { "endpoint: interrupt, low",  S(4), USB_LOW, 0, {{39, 9}}, 0, 1 },
};
#define NBAD (sizeof BAD / sizeof BAD[0])

static int h2(void) {
    const int arm = 2;
    int bad = 0;
    static const uint8_t D[] = { DEV(64, 1) };
    for (uint32_t k = 0; k < NBAD; k++) {
        const struct badset *t = &BAD[k];
        const uint8_t *src = t->s ? t->s->b : D;
        uint32_t n = t->s ? t->s->n : sizeof D, len = t->len ? t->len : n;
        uint8_t c[256];
        where = t->rule;
        memcpy(c, src, n);
        for (int i = 0; i < 4 && (i == 0 || t->p[i].at); i++)
            if (t->p[i].at || t->p[i].v)
                c[t->p[i].at] = t->p[i].v;
        uint8_t *b = put(c, len);
        int r = t->s ? usb_parse_config(b, len, t->speed, cfg)
                     : usb_parse_device(b, len, t->speed, dev);
        if (r != -t->want) {
            printf("[usbdesc] H2: %s: %d, not %d\n", t->rule, r, -t->want);
            bad = 1;
            continue;
        }
        if (r != 0) {
            CHECK(!t->s || cfg->n_iface == 0);
            continue;
        }
        uint32_t m = 0;
        for (uint32_t i = 0; i < cfg->n_iface; i++)
            m |= (uint32_t)(cfg->iface[i].bad != 0) << i;
        if (m != t->badmask) {
            printf("[usbdesc] H2: %s: bad interfaces %#x, not %#x\n", t->rule, m, t->badmask);
            bad = 1;
        }
    }
    static const struct { const char *rule; uint32_t len, at; uint8_t v; int want; } M[] = {
        { "size 0: 7 bytes",    7, 0, 18, USB_BAD_LEN },
        { "size 0: bLength 17", 8, 0, 17, USB_BAD_LEN },
        { "size 0: type",       8, 1, 2,  USB_BAD_TYPE },
        { "size 0: 9",          8, 7, 9,  USB_BAD_MPS0 },
    };
    for (uint32_t k = 0; k < sizeof M / sizeof M[0]; k++) {
        uint8_t c[8];
        where = M[k].rule;
        memcpy(c, D, 8);
        c[M[k].at] = M[k].v;
        CHECK(usb_parse_mps0(put(c, M[k].len), M[k].len, USB_FULL) == -M[k].want);
    }
    where = "total: 4097";
    static uint8_t p[PG + 1];
    memcpy(p, KBD, sizeof KBD);
    p[2] = 1; p[3] = (PG >> 8);
    CHECK(usb_parse_config(put(p, sizeof p), sizeof p, USB_HIGH, cfg) == -USB_BAD_TOTAL);
    if (!bad)
        printf("[usbdesc] H2 ok rules=%u\n", (unsigned)(NBAD + sizeof M / sizeof M[0]) + 1);
    return bad;
}

/* ---- H3: every byte, every value, every length ---- */
static const char *sane(int r) {
    if (r > 0 || r < -USB_BAD_EPPOS)
        return "unknown result";
    if (r < 0)
        return cfg->n_iface ? "interfaces after a refusal" : 0;
    if (cfg->n_iface > USB_MAX_IFACE)
        return "too many interfaces";
    uint32_t used = 0;
    for (uint32_t i = 0; i < cfg->n_iface; i++) {
        const struct usb_iface *f = &cfg->iface[i];
        if (f->n_ep > USB_MAX_EP || f->bad > 1)
            return "interface out of range";
        for (uint32_t e = 0; e < f->n_ep; e++) {
            const struct usb_ep *p = &f->ep[e];
            uint32_t bit = 1u << ((p->addr & 15u) | (p->addr >> 3 & 16u));
            if (!(p->addr & 15u) || (p->addr & 0x70u) || p->type > 3 || p->mult > 2 ||
                p->exp > 15 || p->mps == 0 || p->mps > 1024 || (used & bit))
                return "endpoint out of range";
            used |= bit;
        }
    }
    return 0;
}

static unsigned long calls;

static int one(const uint8_t *b, uint32_t n, uint32_t speed) {
    const char *why = sane(usb_parse_config(b, n, speed, cfg));
    calls++;
    if (why)
        printf("[usbdesc] H3: %s in %s cut=%u byte=%u value=%u\n", why, where, w_cut, w_byte, w_val);
    return why != 0;
}

static int h3(void) {
    int bad = 0;
    for (uint32_t s = 0; s < NSETS && !bad; s++) {
        where = SETS[s].name;
        for (uint32_t cut = 0; cut <= SETS[s].n && !bad; cut++) {
            for (int adj = 0; adj < 2 && !bad; adj++) {
                uint8_t *b = put(SETS[s].b, cut);
                w_cut = cut; w_byte = w_val = 0;
                if (adj && cut >= 4) {               /* the total says what is there */
                    b[2] = (uint8_t)cut;
                    b[3] = (uint8_t)(cut >> 8);
                } else if (adj) {
                    continue;
                }
                bad |= one(b, cut, SETS[s].speed);
                for (uint32_t i = 0; i < cut && !bad; i++) {
                    uint8_t old = b[i];
                    w_byte = i;
                    for (uint32_t v = 0; v < 256 && !bad; v++) {
                        w_val = v;
                        b[i] = (uint8_t)v;
                        bad |= one(b, cut, SETS[s].speed);
                    }
                    b[i] = old;
                }
            }
        }
        for (uint32_t sp = 0; sp < 16 && !bad; sp++)
            bad |= one(put(SETS[s].b, SETS[s].n), SETS[s].n, sp);
    }
    static const uint8_t D[] = { DEV(64, 1) };
    where = "device";
    for (uint32_t cut = 0; cut <= sizeof D; cut++) {
        uint8_t *b = put(D, cut);
        w_cut = cut;
        for (uint32_t i = 0; i < cut; i++) {
            uint8_t old = b[i];
            for (uint32_t v = 0; v < 256; v++) {
                b[i] = (uint8_t)v;
                w_byte = i; w_val = v;
                for (uint32_t sp = 0; sp < 8; sp++, calls += 2) {
                    int m = usb_parse_mps0(b, cut, sp);
                    int r = usb_parse_device(b, cut, sp, dev);
                    if (r == 0 && (dev->mps0 < 8 || dev->mps0 > 512))
                        bad = 1;
                    if (m >= 0 ? m < 8 || m > 512 : r == 0)     /* the short answer decides first */
                        bad = 1;
                }
            }
            b[i] = old;
        }
    }
    if (!bad)
        printf("[usbdesc] H3 ok calls=%lu\n", calls);
    return bad;
}

int main(void) {
    static int (*const arm[])(void) = { h1, h2, h3 };
    in_end = guarded(2);
    cfg = (struct usb_config *)(void *)(guarded(1) - sizeof *cfg);
    dev = (struct usb_devinfo *)(void *)(guarded(1) - sizeof *dev);
    signal(SIGSEGV, on_fault);
    signal(SIGBUS, on_fault);
    int bad = 0;
    for (int i = 0; i < 3; i++) {
        fflush(stdout);
        pid_t p = fork();
        if (p < 0) {
            perror("[usbdesc] fork");
            return 2;
        }
        if (p == 0) {
            alarm(60);
            int r = arm[i]();
            fflush(stdout);
            _exit(r);
        }
        int st = 0;
        if (waitpid(p, &st, 0) != p || st != 0) {
            printf("[usbdesc] H%d FAIL\n", i + 1);
            bad = 1;
        }
    }
    printf(bad ? "[usbdesc] FAIL\n" : "[usbdesc] host PASS\n");
    return bad;
}
