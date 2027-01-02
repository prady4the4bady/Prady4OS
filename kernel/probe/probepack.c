/* kernel/probe/probepack.c — DDR-1215 P1: fetch a gate-only probe ELF from the
 * fw_cfg probe pack and check it against the kernel's pins.
 *
 * Order of checks (DDR-1215 A1.4), each refusal naming exactly one cause:
 *   pack    the header's magic, version or count is wrong
 *   missing no table entry for the name, or more than one
 *   len     the table's length is not the pinned length (before any read)
 *   range   offset + length runs past the fw_cfg file
 *   hash    the SHA-256 of the bytes read is not the pinned digest
 * The length is compared before anything is read or hashed, so a table that
 * claims a longer length is refused as `len`, never as `hash` (arm PX2).
 */
#include "probepack.h"
#include "fwcfg.h"
#include "sha256.h"
#include "pmm.h"
#include "console.h"
#include "string.h"
#include "errno.h"
#include "vdso_page.h"         /* ktime_mono_ns: A1.2 read cost, measured */

struct probe_pin {
    char     name[16];
    uint32_t len;
    uint8_t  sha[SHA256_DIGEST_LEN];
};
#include "probe_pins.h"            /* generated: build/probe_pins.h */

#define PACK_VERSION  1u
#define PACK_HDR      16u
#define PACK_ENT      24u
#define PACK_MAX_ENT  168u          /* DDR-1215 A8.3: header + table fill one page */
_Static_assert(PACK_HDR + PACK_MAX_ENT * PACK_ENT <= 4096u, "pack table exceeds its page");
#define PROBE_MAX_LEN (256u * 1024u) /* USER_ELF_MAX: no probe exceeds it */

enum { PK_UNINIT = 0, PK_OK, PK_ABSENT, PK_BAD };
static int       g_state;
static uint16_t  g_sel;
static uint32_t  g_size;
static uint32_t  g_count;
static uint64_t  g_table_pg;         /* one page: header + table */

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void line2(const char *a, const char *name, const char *b) {
    kline k; kline_init(&k);
    kline_s(&k, a); kline_s(&k, name); kline_s(&k, b);
    kline_emit(&k);
}

static void pack_init(void) {
    if (g_state != PK_UNINIT)
        return;
    if (!fwcfg_pack_file(&g_sel, &g_size)) {
        g_state = PK_ABSENT;
        kputs("[probe] pack absent\r\n");
        return;
    }
    if (g_size < PACK_HDR) {
        g_state = PK_BAD;
        return;
    }
    /* DDR-1215 A2.1: allocate before changing state, so a failed allocation
     * leaves PK_UNINIT and the next fetch retries; probe_get says -ENOMEM. */
    uint64_t pg = pmm_alloc_pages(0);
    if (!pg)
        return;
    g_state = PK_BAD;
    uint8_t *t = (uint8_t *)(uintptr_t)pg;
    fwcfg_file_read(g_sel, 0, t, PACK_HDR);
    uint32_t n = le32(t + 12);
    if (memcmp(t, "PRDYPRB1", 8) != 0 || le32(t + 8) != PACK_VERSION ||
        n == 0 || n > PACK_MAX_ENT || PACK_HDR + n * PACK_ENT > g_size) {
        pmm_free_pages(pg, 0);          /* A2.1: a bad header keeps no page */
        return;
    }
    g_table_pg = pg;
    fwcfg_file_read(g_sel, 0, t, PACK_HDR + n * PACK_ENT);
    g_count = n;
    g_state = PK_OK;
    kline k; kline_init(&k);
    kline_s(&k, "[probe] pack ok n="); kline_d(&k, n);
    kline_s(&k, " bytes="); kline_d(&k, g_size);
    kline_s(&k, "\r\n"); kline_emit(&k);
}

static const struct probe_pin *pin_for(const char *name) {
    for (unsigned i = 0; i < PROBE_PIN_COUNT; i++)
        if (strcmp(g_probe_pins[i].name, name) == 0)
            return &g_probe_pins[i];
    return 0;
}

/* The table entry's name is 16 bytes, NUL-padded; a full 16 bytes with no NUL
 * matches nothing, since every pin name is shorter. */
static int ent_matches(const uint8_t *e, const char *name) {
    unsigned i = 0;
    for (; i < 16 && name[i]; i++)
        if (e[i] != (uint8_t)name[i])
            return 0;
    return i < 16 && !name[i] && e[i] == 0;
}

static int refuse(const char *name, const char *why) {
    kline k; kline_init(&k);
    kline_s(&k, "[probe] REFUSED "); kline_s(&k, name);
    kline_s(&k, " why="); kline_s(&k, why);
    kline_s(&k, "\r\n"); kline_emit(&k);
    return -EACCES;
}

static unsigned order_for(uint32_t len) {
    unsigned o = 0;
    while (((uint64_t)PAGE_SIZE << o) < len)
        o++;
    return o;
}

int probe_get(const char *name, const void **img, uint64_t *len,
              uint64_t *pg, unsigned *order) {
    *img = 0; *len = 0; *pg = 0; *order = 0;
    pack_init();
    if (g_state == PK_ABSENT) {
        line2("[probe] skip ", name, "\r\n");
        return -ENOENT;
    }
    if (g_state == PK_UNINIT)
        return -ENOMEM;                  /* A2.1: no table page yet; retried */
    if (g_state != PK_OK)
        return refuse(name, "pack");

    const struct probe_pin *pin = pin_for(name);
    const uint8_t *t = (const uint8_t *)(uintptr_t)g_table_pg + PACK_HDR;
    const uint8_t *hit = 0;
    unsigned hits = 0;
    for (uint32_t i = 0; i < g_count; i++)
        if (ent_matches(t + i * PACK_ENT, name)) {
            hit = t + i * PACK_ENT;
            hits++;
        }
    if (!pin || hits != 1)
        return refuse(name, "missing");

    uint32_t off = le32(hit + 16), elen = le32(hit + 20);
    if (elen != pin->len || elen > PROBE_MAX_LEN)
        return refuse(name, "len");
    if ((uint64_t)off + elen > g_size)
        return refuse(name, "range");

    unsigned o = order_for(elen);
    uint64_t t0 = ktime_mono_ns();
    uint64_t buf = pmm_alloc_pages(o);
    if (!buf)
        return -ENOMEM;
    fwcfg_file_read(g_sel, off, (void *)(uintptr_t)buf, elen);
    uint8_t d[SHA256_DIGEST_LEN];
    sha256((const void *)(uintptr_t)buf, elen, d);
    if (memcmp(d, pin->sha, sizeof d) != 0) {
        pmm_free_pages(buf, o);
        return refuse(name, "hash");
    }
    /* A1.2: the legacy port reads byte by byte from offset 0, so the cost
     * grows with the probe's offset in the pack. Printed, not assumed. */
    kline k; kline_init(&k);
    kline_s(&k, "[probe] ok "); kline_s(&k, name);
    kline_s(&k, " off="); kline_d(&k, off);
    kline_s(&k, " bytes="); kline_d(&k, elen);
    kline_s(&k, " ms="); kline_d(&k, (ktime_mono_ns() - t0) / 1000000u);
    kline_s(&k, "\r\n"); kline_emit(&k);
    *img = (const void *)(uintptr_t)buf;
    *len = elen;
    *pg = buf;
    *order = o;
    return 0;
}

void probe_put(uint64_t pg, unsigned order) {
    if (pg)
        pmm_free_pages(pg, order);
}
