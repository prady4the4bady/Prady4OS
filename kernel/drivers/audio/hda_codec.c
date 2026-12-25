/* kernel/drivers/audio/hda_codec.c -- DDR-1241 §5.2 (C4.4 P2).
 * A codec is a graph of widgets. Its answers come from a device and are not
 * trusted: every count below is bounded, and a node outside the function group
 * is left out. One caller at a time (the PCI scan). */
#include "hda_codec.h"

#define MAX_NODES 96            /* widgets looked at in one function group */
#define MAX_CONN  16            /* inputs looked at per widget */
#define MAX_DEPTH 5             /* steps from a pin to a converter */

/* Parameters (verb F00) */
#define P_NODES   0x04
#define P_FGTYPE  0x05
#define P_WCAP    0x09
#define P_PINCAP  0x0C
#define P_INAMP   0x0D
#define P_CONNLEN 0x0E
#define P_OUTAMP  0x12

#define W_TYPE(c)  (((c) >> 20) & 0xF)
#define W_DAC      0u
#define W_MIXER    2u
#define W_SELECTOR 3u
#define W_PIN      4u
#define W_INAMP    (1u << 1)
#define W_OUTAMP   (1u << 2)
#define W_AMPOWN   (1u << 3)    /* has its own amplifier parameters */
#define W_CONN     (1u << 8)
#define W_DIGITAL  (1u << 9)
#define W_POWER    (1u << 10)

struct widget {
    uint32_t cap;
    uint8_t  nconn;
    uint8_t  conn[MAX_CONN];    /* node numbers */
};

struct codec {
    hda_verb_fn verb;
    void       *ctx;
    uint8_t     afg, first;
    unsigned    n;
    uint32_t    in_amp, out_amp;    /* the function group's amplifier parameters */
};

static struct widget g_w[MAX_NODES];

static int ask(struct codec *c, uint8_t nid, uint32_t verb, uint32_t *r) {
    return c->verb(c->ctx, nid, verb, r);
}
static int param(struct codec *c, uint8_t nid, uint32_t id, uint32_t *r) {
    return ask(c, nid, 0xF0000u | id, r);
}
static int tell(struct codec *c, uint8_t nid, uint32_t verb) {
    uint32_t r;
    return ask(c, nid, verb, &r);
}

static int inside(const struct codec *c, uint32_t nid) {
    return nid >= c->first && nid < c->first + c->n;
}

/* The inputs of a widget. A list entry with its top bit set means "from the one
 * before up to this one". */
static int read_conn(struct codec *c, uint8_t nid, struct widget *w) {
    uint32_t len, r = 0;
    if (param(c, nid, P_CONNLEN, &len) < 0)
        return -1;
    int wide = (len & 0x80) != 0;
    unsigned bits = wide ? 16 : 8, per = 32 / bits, prev = 0;
    len &= 0x7F;
    for (unsigned i = 0; i < len && w->nconn < MAX_CONN; i++) {
        if (i % per == 0 && ask(c, nid, 0xF0200u | i, &r) < 0)
            return -1;
        uint32_t e = (r >> (i % per * bits)) & (wide ? 0xFFFFu : 0xFFu);
        uint32_t top = wide ? 0x8000u : 0x80u;
        uint32_t to = e & (top - 1), from = (e & top) && prev ? prev + 1 : to;
        for (uint32_t k = from; k <= to && w->nconn < MAX_CONN; k++)
            w->conn[w->nconn++] = inside(c, k) ? (uint8_t)k : 0;
        prev = to;
    }
    return 0;
}

static int amp(struct codec *c, uint8_t nid, uint32_t cap, int out, unsigned index) {
    uint32_t a = out ? c->out_amp : c->in_amp;
    if ((cap & W_AMPOWN) && param(c, nid, out ? P_OUTAMP : P_INAMP, &a) < 0)
        return -1;
    /* not muted, both channels, 0 dB: the step the parameter calls its offset */
    return tell(c, nid, 0x30000u | (out ? 0xB000u : 0x7000u) | index << 8 | (a & 0x7F));
}

/* The shortest way from pin `p` to a converter, as steps[0..]: which input to
 * take at each widget. Its length, or 0. */
static unsigned find_dac(const struct codec *c, unsigned p, uint8_t steps[MAX_DEPTH]) {
    static uint8_t queue[MAX_NODES], from[MAX_NODES], via[MAX_NODES], depth[MAX_NODES];
    static uint8_t seen[MAX_NODES];
    for (unsigned i = 0; i < MAX_NODES; i++)
        seen[i] = 0;
    unsigned head = 0, tail = 0;
    queue[tail++] = (uint8_t)p;
    seen[p] = 1;
    depth[p] = 0;
    while (head < tail) {
        unsigned x = queue[head++];
        const struct widget *w = &g_w[x];
        if (W_TYPE(w->cap) == W_DAC && x != p) {
            unsigned d = depth[x];
            for (unsigned k = d; k > 0; k--) {
                steps[k - 1] = via[x];
                x = from[x];
            }
            return d;
        }
        if (depth[x] == MAX_DEPTH)
            continue;
        for (unsigned i = 0; i < w->nconn; i++) {
            if (!w->conn[i])
                continue;
            unsigned y = w->conn[i] - (unsigned)c->first, t = W_TYPE(g_w[y].cap);
            if (seen[y] || (g_w[y].cap & W_DIGITAL) ||
                (t != W_DAC && t != W_MIXER && t != W_SELECTOR))
                continue;
            seen[y] = 1;
            from[y] = (uint8_t)x;
            via[y] = (uint8_t)i;
            depth[y] = (uint8_t)(depth[x] + 1);
            queue[tail++] = (uint8_t)y;
        }
    }
    return 0;
}

/* Open the way from pin p. */
static int open_way(struct codec *c, unsigned p, const uint8_t *steps, unsigned n,
                    uint8_t tag, uint16_t fmt, int phones, uint32_t pincap) {
    unsigned x = p;
    for (unsigned k = 0; k <= n; k++) {
        const struct widget *w = &g_w[x];
        uint8_t nid = (uint8_t)(c->first + x);
        if ((w->cap & W_POWER) && tell(c, nid, 0x70500u) < 0)
            return -1;
        if ((w->cap & W_OUTAMP) && amp(c, nid, w->cap, 1, 0) < 0)
            return -1;
        if (k == n)                                     /* the converter */
            return tell(c, nid, 0x20000u | fmt) < 0 ||
                   tell(c, nid, 0x70600u | (uint32_t)tag << 4) < 0 ? -1 : 0;
        if (x != p && (w->cap & W_INAMP) && amp(c, nid, w->cap, 0, steps[k]) < 0)
            return -1;
        if (W_TYPE(w->cap) != W_MIXER && w->nconn > 1 &&
            tell(c, nid, 0x70100u | steps[k]) < 0)
            return -1;
        if (x == p) {
            if (tell(c, nid, 0x70700u | 0x40u | (phones ? 0x80u : 0u)) < 0)
                return -1;
            if ((pincap & (1u << 16)) && tell(c, nid, 0x70C02u) < 0)    /* external amplifier */
                return -1;
        }
        x = w->conn[steps[k]] - (unsigned)c->first;
    }
    return -1;
}

int hda_codec_setup(hda_verb_fn verb, void *ctx, uint8_t tag, uint16_t fmt) {
    struct codec c = { verb, ctx, 0, 0, 0, 0, 0 };
    uint32_t r;
    if (param(&c, 0, P_NODES, &r) < 0)
        return 0;
    unsigned g = (r >> 16) & 0xFF, ng = r & 0xFF;
    for (; ng && g < 256 && !c.afg; g++, ng--)
        if (g && param(&c, (uint8_t)g, P_FGTYPE, &r) == 0 && (r & 0xFF) == 1)
            c.afg = (uint8_t)g;
    if (!c.afg || tell(&c, c.afg, 0x70500u) < 0 ||          /* power on */
        param(&c, c.afg, P_NODES, &r) < 0 ||
        param(&c, c.afg, P_INAMP, &c.in_amp) < 0 ||
        param(&c, c.afg, P_OUTAMP, &c.out_amp) < 0)
        return 0;
    c.first = (uint8_t)(r >> 16);
    c.n = r & 0xFF;
    if (!c.first)
        return 0;
    if (c.n > MAX_NODES)
        c.n = MAX_NODES;
    if (c.first + c.n > 256)
        c.n = 256u - c.first;
    for (unsigned i = 0; i < c.n; i++) {
        struct widget *w = &g_w[i];
        w->nconn = 0;
        if (param(&c, (uint8_t)(c.first + i), P_WCAP, &w->cap) < 0 ||
            ((w->cap & W_CONN) && read_conn(&c, (uint8_t)(c.first + i), w) < 0))
            return 0;
    }
    int pins = 0;
    for (unsigned i = 0; i < c.n; i++) {
        uint8_t nid = (uint8_t)(c.first + i), steps[MAX_DEPTH];
        uint32_t cap, cfg;
        if (W_TYPE(g_w[i].cap) != W_PIN || (g_w[i].cap & W_DIGITAL))
            continue;
        if (param(&c, nid, P_PINCAP, &cap) < 0 || ask(&c, nid, 0xF1C00u, &cfg) < 0)
            return pins;
        unsigned dev = (cfg >> 20) & 0xF;               /* 0 line out, 1 speaker, 2 headphones */
        if (!(cap & (1u << 4)) || cfg >> 30 == 1 || dev > 2)
            continue;
        unsigned n = find_dac(&c, i, steps);
        if (n && open_way(&c, i, steps, n, tag, fmt, dev == 2, cap) == 0)
            pins++;
    }
    return pins;
}
