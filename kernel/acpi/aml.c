/* kernel/acpi/aml.c -- DDR-1244 section 3. The byte code comes from the firmware:
 * no length or index in it is believed. A step returns 0, -errno, or one of
 * BREAK, CONTINUE, RETURN. */
#include "aml.h"
#include "errno.h"
#include "string.h"

#define OPS_MAX   200000u
#define NS_MAX    5000000000ull
#define BYTES_MAX (256u << 10)
#define LOAD_MAX  (16u << 20)
#define CALLS_MAX 16
#define STACK_MIN 4096u

enum { BREAK = 1, CONTINUE, RETURN };
enum { R_BOX, R_ARG, R_NODE, R_INDEX, R_DEBUG };

struct frame {
    struct aml_obj  *box[15];                   /* Local0 to 7, Arg0 to 6 */
    struct aml_obj  *ret;
    struct aml_node *temp;                      /* names that the method made */
};

struct cx {
    const uint8_t   *p, *end;
    struct aml_node *scope;
    struct frame    *f;                         /* 0: a table, not a method */
};

static struct aml_node *g_root;
static struct aml_obj  *g_dead;
static int      g_dropping, g_wide, g_calls;
static uint32_t g_ops, g_ops_max, g_live, g_live_max;
static uint64_t g_until;
uint32_t aml_nodes, aml_errors;

#define TRY(x) do { int r_ = (x); if (r_) return r_; } while (0)
#define NOINLINE __attribute__((noinline))

static int term(struct cx *c, struct aml_obj **out);
static int load(struct aml_obj *r, struct aml_obj **out);
static int store(struct aml_obj *r, struct aml_obj *v);
static int call(struct aml_node *n, struct aml_obj **arg, int args, struct aml_obj **out);
static int field_rw(struct aml_obj *f, uint8_t *b, int wr);

/* ---- memory --------------------------------------------------------------- */

struct chunk { uint32_t n, pad[3]; };

static void *get(uint64_t n) {
    if (n > BYTES_MAX || g_live + n > g_live_max)
        return 0;
    struct chunk *k = aml_os_alloc((uint32_t)n + (uint32_t)sizeof *k);
    if (!k)
        return 0;
    k->n = (uint32_t)n + (uint32_t)sizeof *k;
    g_live += k->n;
    return k + 1;
}

static void put(void *p) {
    if (p) {
        struct chunk *k = (struct chunk *)p - 1;
        g_live -= k->n;
        aml_os_free(k);
    }
}

static struct aml_obj *keep(struct aml_obj *o) {
    if (o)
        o->refs++;
    return o;
}

static struct aml_node *hold(struct aml_node *n) {
    if (n)
        n->refs++;
    return n;
}

static void let_go(struct aml_node *n) {
    if (n && !--n->refs)
        put(n);
}

/* Not recursive: a chain of objects may be long. */
void aml_drop(struct aml_obj *o) {
    if (!o || --o->refs)
        return;
    o->next = g_dead;
    g_dead = o;
    if (g_dropping)
        return;
    g_dropping = 1;
    while ((o = g_dead)) {
        g_dead = o->next;
        switch (o->type) {
        case AML_STR: case AML_BUF: put(o->s.p); break;
        case AML_PKG:
            for (uint32_t i = 0; i < o->pkg.n; i++)
                aml_drop(o->pkg.v[i]);
            put(o->pkg.v);
            break;
        case AML_FIELD: let_go(o->f.at); let_go(o->f.bank); break;
        case AML_REF: case AML_BOX: case AML_PATH: case AML_BFIELD:
            aml_drop(o->ref.o);
            let_go(o->ref.n);
            break;
        default: break;
        }
        put(o);
    }
    g_dropping = 0;
}

static void drop_p(struct aml_obj **o) { aml_drop(*o); }
typedef struct aml_obj *objp;
#define OBJ __attribute__((cleanup(drop_p))) objp       /* dropped at the end of its block */

static struct aml_obj *mk(int type) {
    struct aml_obj *o = get(sizeof *o);
    if (o) {
        o->type = (uint8_t)type;
        o->refs = 1;
    }
    return o;
}

/* *out gets o, which may be 0 because there was no memory. */
static int give(struct aml_obj **out, struct aml_obj *o) {
    if (!o)
        return -ENOMEM;
    if (out)
        *out = o;
    else
        aml_drop(o);
    return 0;
}

static uint64_t cut(uint64_t v) { return g_wide ? v : (uint32_t)v; }

static int give_int(struct aml_obj **out, uint64_t v) {
    struct aml_obj *o = mk(AML_INT);
    if (o)
        o->i = cut(v);
    return give(out, o);
}

/* A string or buffer of n bytes; from may be 0. There is always a 0 behind. */
static struct aml_obj *mk_bytes(int type, const void *from, uint64_t n) {
    struct aml_obj *o = mk(type);
    if (o && (n >= BYTES_MAX || !(o->s.p = get(n + 1)))) {    /* a table's own number: n + 1 may wrap */
        aml_drop(o);
        return 0;
    }
    if (o) {
        o->s.len = (uint32_t)n;
        if (from)
            memcpy(o->s.p, from, n);
    }
    return o;
}

static struct aml_obj *mk_ref(int kind, struct aml_obj *o, struct aml_node *n, uint32_t idx) {
    struct aml_obj *r = mk(AML_REF);
    if (r) {
        r->a = (uint8_t)kind;
        r->ref.o = keep(o);
        r->ref.n = hold(n);
        r->ref.idx = idx;
    }
    return r;
}

/* ---- names ---------------------------------------------------------------- */

static int lead(uint8_t b) {
    return b == '\\' || b == '^' || b == 0x2E || b == 0x2F || b == '_' || (b >= 'A' && b <= 'Z');
}

static int byte(struct cx *c, uint8_t *b) {
    if (c->p >= c->end)
        return -EILSEQ;
    *b = *c->p++;
    return 0;
}

static int number(struct cx *c, unsigned n, uint64_t *v) {
    if ((uint64_t)(c->end - c->p) < n)
        return -EILSEQ;
    *v = 0;
    for (unsigned i = 0; i < n; i++)
        *v |= (uint64_t)c->p[i] << (8 * i);
    c->p += n;
    return 0;
}

/* Step over a name; *at is its beginning. After this it is known to be whole. */
static int name(struct cx *c, const uint8_t **at) {
    uint8_t b;
    *at = c->p;
    do
        TRY(byte(c, &b));
    while (b == '\\' || b == '^');
    uint32_t segs = 1;
    if (b == 0)
        return 0;
    if (b == 0x2E) {
        segs = 2;
    } else if (b == 0x2F) {
        TRY(byte(c, &b));
        segs = b;
    } else {
        c->p--;
    }
    if (!segs || (uint64_t)(c->end - c->p) < 4u * segs)
        return -EILSEQ;
    for (uint32_t i = 0; i < 4 * segs; i++, c->p++)
        if (*c->p != '_' && !(*c->p >= 'A' && *c->p <= 'Z') && !(i % 4 && *c->p >= '0' && *c->p <= '9'))
            return -EILSEQ;
    return 0;
}

struct aml_node *aml_child(struct aml_node *n, const char *s) {
    for (n = n ? n->child : 0; n; n = n->next)
        if (!memcmp(n->name, s, 4))
            return n->alias ? n->alias : n;
    return 0;
}

/* The node before the last part of a checked name; *last is that part, 0 if none. */
static struct aml_node *walk(struct aml_node *n, const uint8_t *p, const char **last, int *plain) {
    *plain = 1;
    for (; *p == '\\' || *p == '^'; p++) {
        *plain = 0;
        n = *p == '\\' ? g_root : n->up ? n->up : n;
    }
    uint32_t segs = 1;
    *last = 0;
    if (!*p)
        return n;
    if (*p == 0x2E) {
        segs = 2;
        p++;
    } else if (*p == 0x2F) {
        segs = p[1];
        p += 2;
    }
    if (segs > 1)
        *plain = 0;
    for (; segs > 1 && n; segs--, p += 4)
        n = aml_child(n, (const char *)p);
    *last = (const char *)p;
    return n;
}

static struct aml_node *find(struct aml_node *scope, const uint8_t *p) {
    const char *last;
    int plain;
    struct aml_node *n = walk(scope, p, &last, &plain), *r;
    if (!n || !last)
        return n;
    while (!(r = aml_child(n, last)) && plain && n->up)
        n = n->up;
    return r;
}

/* Takes o. In a method the name lives until the method ends. */
static int make(struct cx *c, const uint8_t *p, struct aml_obj *o, struct aml_node **out) {
    OBJ mine = o;
    const char *last;
    int plain;
    struct aml_node *up = walk(c->scope, p, &last, &plain), **at;
    if (!o)
        return -ENOMEM;
    if (!up || !last)
        return -ENOENT;
    for (at = &up->child; *at; at = &(*at)->next)
        if (!memcmp((*at)->name, last, 4))
            return -EEXIST;
    struct aml_node *n = get(sizeof *n);
    if (!n)
        return -ENOMEM;
    memcpy(n->name, last, 4);
    n->refs = 1;
    n->up = up;
    n->obj = keep(o);
    if (c->f) {
        n->temp = c->f->temp;
        c->f->temp = n;
    }
    *at = n;
    aml_nodes++;
    if (out)
        *out = n;
    return 0;
}

static void unmake(struct aml_node *n) {
    struct aml_node **at = &n->up->child;
    while (*at && *at != n)
        at = &(*at)->next;
    if (*at)
        *at = n->next;
    n->up = g_root;                             /* somebody may still hold it */
    n->next = n->child = 0;
    aml_drop(n->obj);
    n->obj = 0;
    aml_nodes--;
    let_go(n);
}

struct aml_node *aml_next(struct aml_node *n) {
    if (!n)
        return g_root;
    if (n->child)
        return n->child;
    while (n && !n->next)
        n = n->up;
    return n ? n->next : 0;
}

/* ---- conversions ---------------------------------------------------------- */

static int hexval(uint8_t b) {
    return b >= '0' && b <= '9' ? b - '0' : (b | 32) >= 'a' && (b | 32) <= 'f' ? (b | 32) - 'a' + 10 : -1;
}

static uint32_t digits(char *to, uint64_t v, unsigned base, unsigned min) {
    char t[20];
    uint32_t n = 0, k = 0;
    do {
        t[n++] = "0123456789ABCDEF"[v % base];
        v /= base;
    } while (v || n < min);
    while (n)
        to[k++] = t[--n];
    return k;
}

/* Each byte as text. */
static struct aml_obj *bytes_text(const struct aml_obj *b, unsigned base, const char *before, char between) {
    struct aml_obj *s = mk_bytes(AML_STR, 0, (uint64_t)b->s.len * 5);
    if (!s)
        return 0;
    uint32_t k = 0;
    for (uint32_t i = 0; i < b->s.len; i++) {
        if (i)
            s->s.p[k++] = (uint8_t)between;
        for (const char *q = before; *q; q++)
            s->s.p[k++] = (uint8_t)*q;
        k += digits((char *)s->s.p + k, b->s.p[i], base, base == 16 ? 2 : 1);
    }
    s->s.p[k] = 0;
    s->s.len = k;
    return s;
}

static int text_int(const struct aml_obj *s, unsigned base, uint64_t *v) {
    uint32_t i = 0;
    while (i < s->s.len && (s->s.p[i] == ' ' || s->s.p[i] == '\t'))
        i++;
    if (i + 1 < s->s.len && s->s.p[i] == '0' && (s->s.p[i + 1] | 32) == 'x') {
        i += 2;
        base = 16;
    }
    *v = 0;
    for (; i < s->s.len; i++) {
        int d = hexval(s->s.p[i]);
        if (d < 0 || d >= (int)base)
            break;
        *v = *v * base + (unsigned)d;
    }
    return 0;
}

/* The conversions that happen without being asked for. */
static int conv(struct aml_obj *o, int type, struct aml_obj **out) {
    OBJ held = 0;
    for (int i = 0; o->type == AML_REF; i++) {
        OBJ v = 0;
        if (i == 8)
            return -EINVAL;
        TRY(load(o, &v));
        aml_drop(held);
        o = held = keep(v);
    }
    if (o->type == type)
        return give(out, keep(o));
    unsigned w = g_wide ? 8 : 4;
    if (type == AML_INT && o->type == AML_BUF && o->s.len) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < w && i < o->s.len; i++)
            v |= (uint64_t)o->s.p[i] << (8 * i);
        return give_int(out, v);
    }
    if (type == AML_INT && o->type == AML_STR) {
        uint64_t v;
        TRY(text_int(o, 16, &v));
        return give_int(out, v);
    }
    if (type == AML_BUF && o->type == AML_INT)
        return give(out, mk_bytes(AML_BUF, &o->i, w));
    if (type == AML_BUF && o->type == AML_STR)
        return give(out, mk_bytes(AML_BUF, o->s.p, o->s.len ? o->s.len + 1 : 0));
    if (type == AML_STR && o->type == AML_INT) {
        char t[20];
        return give(out, mk_bytes(AML_STR, t, digits(t, o->i, 16, 2 * w)));
    }
    if (type == AML_STR && o->type == AML_BUF)
        return give(out, bytes_text(o, 16, "0x", ' '));
    return -EINVAL;
}

int aml_int(struct aml_obj *o, uint64_t *v) {
    OBJ i = 0;
    if (!o)
        return -EINVAL;
    TRY(conv(o, AML_INT, &i));
    *v = i->i;
    return 0;
}

/* A copy that shares nothing that can be changed. */
static int copy(struct aml_obj *o, struct aml_obj **out) {
    if (o->type == AML_STR || o->type == AML_BUF)
        return give(out, mk_bytes(o->type, o->s.p, o->s.len));
    if (o->type != AML_PKG)
        return give(out, keep(o));
    if (aml_os_stack() < STACK_MIN)
        return -E2BIG;
    OBJ n = mk(AML_PKG);
    if (!n || !(n->pkg.v = get(8ull * o->pkg.n + 8)))
        return -ENOMEM;
    n->pkg.n = o->pkg.n;
    for (uint32_t i = 0; i < o->pkg.n; i++)
        if (o->pkg.v[i])
            TRY(copy(o->pkg.v[i], &n->pkg.v[i]));
    return give(out, keep(n));
}

/* ---- fields --------------------------------------------------------------- */

static void bits_get(const uint8_t *from, uint64_t at, uint8_t *to, uint32_t n) {
    for (uint32_t i = 0; i < n; i++, at++)
        to[i / 8] = (uint8_t)(to[i / 8] | ((from[at / 8] >> (at % 8)) & 1) << (i % 8));
}

static void bits_put(uint8_t *to, uint64_t at, const uint8_t *from, uint32_t have, uint32_t n) {
    for (uint32_t i = 0; i < n; i++, at++) {
        unsigned b = i < have ? (from[i / 8] >> (i % 8)) & 1u : 0;
        to[at / 8] = (uint8_t)((to[at / 8] & ~(1u << (at % 8))) | b << (at % 8));
    }
}

/* The bus number behind a chain of bridges, and the function's own address. */
static int pci_place(struct aml_node *n, unsigned *bus, unsigned *dev, unsigned *fn) {
    struct aml_node *way[8];
    unsigned k = 0;
    uint64_t v;
    for (; n && !aml_is(n, "PNP0A03") && !aml_is(n, "PNP0A08"); n = n->up)
        if (n->obj && n->obj->type == AML_DEVICE && aml_child(n, "_ADR")) {
            if (k == 8)
                return -E2BIG;
            way[k++] = n;
        }
    if (!n || !k)
        return -ENODEV;
    *bus = 0;
    if (aml_child(n, "_BBN")) {
        OBJ o = 0;
        TRY(call(aml_child(n, "_BBN"), 0, 0, &o));
        TRY(aml_int(o, &v));
        *bus = (uint8_t)v;
    }
    for (;;) {
        OBJ o = 0;
        TRY(call(aml_child(way[--k], "_ADR"), 0, 0, &o));
        TRY(aml_int(o, &v));
        *dev = (v >> 16) & 31;
        *fn = v & 7;
        if (!k)
            return 0;
        TRY(aml_os_pci(*bus, *dev, *fn, 0x18, 4, &v, 0));
        *bus = (v >> 8) & 0xFF;
    }
}

static int region_known(struct aml_node *n) {
    struct aml_obj *r = n->obj;
    if (r->b)
        return 0;
    struct cx c = { r->r.p, r->r.end, n->up, 0 };
    uint64_t v[2];
    for (int i = 0; i < 2; i++) {
        OBJ o = 0;
        TRY(term(&c, &o));
        TRY(aml_int(o, &v[i]));
    }
    r->r.base = v[0];
    r->r.len = v[1];
    r->b = 1;
    return 0;
}

static NOINLINE int region_rw(struct aml_node *n, uint64_t at, unsigned w, uint64_t *v, int wr) {
    if (!n->obj || n->obj->type != AML_REGION)
        return -EINVAL;
    OBJ r = keep(n->obj);
    TRY(region_known(n));
    if (at > r->r.len || w > r->r.len - at || r->r.base > ~0ull - at - w)
        return -ERANGE;
    unsigned bus, dev, fn;
    if (!wr)
        *v = 0;
    switch (r->a) {
    case 0: return aml_os_mem(r->r.base + at, w, v, wr);
    case 1: return aml_os_io(r->r.base + at, w, v, wr);
    case 2:
        TRY(pci_place(n->up, &bus, &dev, &fn));
        return aml_os_pci(bus, dev, fn, r->r.base + at, w, v, wr);
    case 3: return w == 1 ? aml_os_ec(r->r.base + at, v, wr) : -EINVAL;
    default: return -ENOSYS;
    }
}

static int field_int(struct aml_node *n, uint64_t v) {
    if (!n->obj || n->obj->type != AML_FIELD || aml_os_stack() < STACK_MIN)
        return -EINVAL;
    OBJ f = keep(n->obj);
    uint8_t b[8];
    memcpy(b, &v, 8);
    if (f->f.bits > 64)
        return -EINVAL;
    return field_rw(f, b, 1);
}

/* One more operation. */
static int step(void) {
    return ++g_ops > g_ops_max || (!(g_ops % 256) && aml_os_ns() > g_until) ? -ETIMEDOUT : 0;
}

/* One access of w bytes at the byte offset at. An index field may have another one
 * as its data, so each access is an operation, and a slow device counts too. */
static int unit(struct aml_obj *f, uint64_t at, unsigned w, uint64_t *v, int wr) {
    TRY(step());
    if (aml_os_ns() > g_until)
        return -ETIMEDOUT;
    if (!f->c) {
        if (f->f.bank)
            TRY(field_int(f->f.bank, f->f.bankval));
        return region_rw(f->f.at, at, w, v, wr);
    }
    TRY(field_int(f->f.at, at));
    struct aml_node *n = f->f.bank;
    if (!n->obj || n->obj->type != AML_FIELD || n->obj->f.bits > 64 || aml_os_stack() < STACK_MIN)
        return -EINVAL;
    OBJ d = keep(n->obj);
    uint8_t b[8] = { 0 };
    if (wr)
        memcpy(b, v, 8);
    TRY(field_rw(d, b, wr));
    if (!wr)
        memcpy(v, b, 8);
    return 0;
}

/* All bits of a field from or to b, which has room for them. */
static int field_do(struct aml_obj *f, uint8_t *b, int wr) {
    uint64_t first = f->f.bit / 8, last = ((uint64_t)f->f.bit + f->f.bits - 1) / 8;
    unsigned w = f->a >= 1 && f->a <= 4 ? 1u << (f->a - 1) : 1;
    if (!f->a) {
        while (w < 4 && first / w != last / w)
            w *= 2;
        if (first / w != last / w)
            w = 1;
    }
    if (f->f.at->obj && f->f.at->obj->type == AML_REGION && f->f.at->obj->b && w > 1 &&
        (last / w + 1) * w > f->f.at->obj->r.len)
        w = 1;
    for (uint32_t pos = 0; pos < f->f.bits; ) {
        uint64_t abs = (uint64_t)f->f.bit + pos, at = abs / 8 / w * w, v = 0;
        unsigned sh = (unsigned)(abs - at * 8), n = w * 8 - sh;
        if (n > f->f.bits - pos)
            n = f->f.bits - pos;
        uint64_t mask = (n == 64 ? ~0ull : (1ull << n) - 1) << sh, x = 0;
        if (!wr) {
            TRY(unit(f, at, w, &v, 0));
            x = (v & mask) >> sh;
            bits_put(b, pos, (const uint8_t *)&x, 64, n);
        } else {
            bits_get(b, pos, (uint8_t *)&x, n);
            unsigned rule = (f->b >> 5) & 3;
            if (n < w * 8 && rule == 0)
                TRY(unit(f, at, w, &v, 0));
            else if (rule == 1)
                v = ~0ull;
            v = (v & ~mask) | ((x << sh) & mask);
            TRY(unit(f, at, w, &v, 1));
        }
        pos += n;
    }
    return 0;
}

static int field_rw(struct aml_obj *f, uint8_t *b, int wr) {
    int lock = f->b & 16;
    if (lock)
        TRY(aml_os_lock(1));
    int r = field_do(f, b, wr);
    if (lock)
        (void)aml_os_lock(0);
    return r;
}

/* A field's or buffer field's value: an integer when it fits. */
static NOINLINE int field_get(struct aml_obj *o, struct aml_obj **out) {
    uint32_t bits = o->type == AML_FIELD ? o->f.bits : o->ref.bits;
    OBJ b = mk_bytes(AML_BUF, 0, (bits + 7ull) / 8 + 8);
    if (!b)
        return -ENOMEM;
    b->s.len = (bits + 7) / 8;
    if (o->type == AML_FIELD)
        TRY(field_rw(o, b->s.p, 0));
    else
        bits_get(o->ref.o->s.p, o->ref.idx, b->s.p, bits);
    if ((o->type == AML_BFIELD && o->a) || bits > (g_wide ? 64u : 32u))
        return give(out, keep(b));
    uint64_t v;
    memcpy(&v, b->s.p, 8);
    return give_int(out, v);
}

static NOINLINE int field_set(struct aml_obj *o, struct aml_obj *v) {
    uint32_t bits = o->type == AML_FIELD ? o->f.bits : o->ref.bits;
    OBJ from = 0;
    TRY(conv(v, v->type == AML_REF ? AML_INT : v->type == AML_STR ? AML_BUF : v->type, &from));
    if (from->type != AML_BUF) {
        OBJ i = keep(from);
        aml_drop(from);
        from = 0;
        TRY(conv(i, AML_BUF, &from));
    }
    OBJ b = mk_bytes(AML_BUF, 0, (bits + 7ull) / 8 + 8);
    if (!b)
        return -ENOMEM;
    uint32_t n = (bits + 7) / 8;
    memcpy(b->s.p, from->s.p, from->s.len < n ? from->s.len : n);
    if (o->type == AML_FIELD)
        return field_rw(o, b->s.p, 1);
    bits_put(o->ref.o->s.p, o->ref.idx, b->s.p, bits, bits);
    return 0;
}

/* ---- load and store ------------------------------------------------------- */

static int load_obj(struct aml_obj *o, struct aml_node *n, struct aml_obj **out) {
    if (!o)
        return n->up && !n->up->up ? give(out, mk_ref(R_NODE, 0, n, 0)) : -ENOENT;
    switch (o->type) {
    case AML_INT: case AML_STR: case AML_BUF: case AML_PKG: case AML_REF:
        return give(out, keep(o));
    case AML_FIELD: case AML_BFIELD: {
        OBJ f = keep(o);
        return field_get(f, out);
    }
    case AML_NONE: return -ENOENT;
    default: return give(out, mk_ref(R_NODE, 0, n, 0));
    }
}

struct aml_obj *aml_at(struct aml_obj *k, uint32_t i) {
    struct aml_obj *o = 0;
    if (!k || k->type != AML_PKG || i >= k->pkg.n || !k->pkg.v[i])
        return 0;
    o = k->pkg.v[i];
    if (o->type != AML_PATH)
        return keep(o);
    struct aml_node *n = find(o->ref.n, o->path);
    o = 0;
    if (n)
        (void)load_obj(n->obj, n, &o);
    return o;
}

static int load(struct aml_obj *r, struct aml_obj **out) {
    if (r->type != AML_REF)
        return -EINVAL;
    struct aml_obj *o = r->ref.o;
    switch (r->a) {
    case R_BOX: case R_ARG:
        return o->ref.o ? give(out, keep(o->ref.o)) : -ENOENT;
    case R_NODE:
        return load_obj(r->ref.n->obj, r->ref.n, out);
    case R_INDEX:
        if (o->type != AML_PKG)
            return r->ref.idx < o->s.len ? give_int(out, o->s.p[r->ref.idx]) : -ERANGE;
        o = aml_at(o, r->ref.idx);
        return o ? give(out, o) : -ENOENT;
    default:
        return -EINVAL;
    }
}

static NOINLINE int store_node(struct aml_node *n, struct aml_obj *v) {
    OBJ old = keep(n->obj), x = 0;
    int type = old ? old->type : AML_NONE;
    if (type == AML_FIELD || type == AML_BFIELD) {
        OBJ f = keep(old);
        return field_set(f, v);
    }
    if (type == AML_INT || type == AML_STR || type == AML_BUF) {
        TRY(conv(v, type, &x));
        if (n->obj != old)                          /* a method that conv called stored here */
            return -EINVAL;
        if (type == AML_BUF && old->s.len) {        /* it keeps its size */
            uint32_t k = x->s.len < old->s.len ? x->s.len : old->s.len;
            memcpy(old->s.p, x->s.p, k);
            memset(old->s.p + k, 0, old->s.len - k);
            return 0;
        }
        OBJ y = keep(x);
        aml_drop(x);
        x = 0;
        TRY(copy(y, &x));
    } else if (type == AML_NONE || type == AML_PKG || type == AML_REF) {
        TRY(copy(v, &x));
    } else {
        return -EINVAL;
    }
    n->obj = keep(x);
    aml_drop(old);                                  /* the name's own count; OBJ drops the other */
    return 0;
}

static int store_to(struct aml_obj *r, struct aml_obj *v, int through) {
    struct aml_obj *o = r->ref.o;
    OBJ x = 0;
    switch (r->a) {
    case R_DEBUG: return 0;
    case R_NODE: return store_node(r->ref.n, v);
    case R_ARG:
        if (through && o->ref.o && o->ref.o->type == AML_REF) {
            OBJ to = keep(o->ref.o);
            return store_to(to, v, 0);
        }
        __attribute__((fallthrough));
    case R_BOX:
        TRY(copy(v, &x));
        aml_drop(o->ref.o);
        o->ref.o = keep(x);
        return 0;
    case R_INDEX:
        if (o->type != AML_PKG) {
            uint64_t i;
            TRY(aml_int(v, &i));
            if (r->ref.idx >= o->s.len)
                return -ERANGE;
            o->s.p[r->ref.idx] = (uint8_t)i;
            return 0;
        }
        if (r->ref.idx >= o->pkg.n)
            return -ERANGE;
        TRY(copy(v, &x));
        aml_drop(o->pkg.v[r->ref.idx]);
        o->pkg.v[r->ref.idx] = keep(x);
        return 0;
    default: return -EINVAL;
    }
}

/* r = 0: no target. */
static int store(struct aml_obj *r, struct aml_obj *v) {
    if (!r)
        return 0;
    if (r->type != AML_REF)
        return -EINVAL;
    return store_to(r, v, 1);
}

/* ---- pieces of the byte code ---------------------------------------------- */

static int eval(struct cx *c, struct aml_obj **out) {
    TRY(term(c, out));
    return *out ? 0 : -EINVAL;
}

static int eval_int(struct cx *c, uint64_t *v) {
    OBJ o = 0;
    TRY(eval(c, &o));
    return aml_int(o, v);
}

static int eval_as(struct cx *c, int type, struct aml_obj **out) {
    OBJ o = 0;
    TRY(eval(c, &o));
    return conv(o, type, out);
}

static int length(struct cx *c, uint32_t *v) {
    uint8_t b, x;
    TRY(byte(c, &b));
    *v = b & 0x3F;
    if (b >> 6)
        *v &= 0xF;
    for (int i = 0; i < b >> 6; i++) {
        TRY(byte(c, &x));
        *v |= (uint32_t)x << (4 + 8 * i);
    }
    return 0;
}

/* Where the block ends whose length is next. */
static int block_end(struct cx *c, const uint8_t **end) {
    const uint8_t *from = c->p;
    uint32_t n;
    TRY(length(c, &n));
    if (n > (uint64_t)(c->end - from) || from + n < c->p)
        return -EILSEQ;
    *end = from + n;
    return 0;
}

static struct aml_obj *box(struct cx *c, uint8_t op) {
    struct aml_obj **b = c->f ? &c->f->box[op - 0x60] : 0;
    if (b && !*b)
        *b = mk(AML_BOX);
    return b ? *b : 0;
}

/* A place to store to. 0: nowhere. */
static NOINLINE int target(struct cx *c, struct aml_obj **out) {
    if (c->p >= c->end)
        return -EILSEQ;
    uint8_t b = *c->p;
    if (!b) {
        c->p++;
        *out = 0;
        return 0;
    }
    if (b >= 0x60 && b <= 0x6E) {
        c->p++;
        struct aml_obj *x = box(c, b);
        return x ? give(out, mk_ref(b < 0x68 ? R_BOX : R_ARG, x, 0, 0)) : -EINVAL;
    }
    if (b == 0x5B && c->end - c->p > 1 && c->p[1] == 0x31) {
        c->p += 2;
        return give(out, mk_ref(R_DEBUG, 0, 0, 0));
    }
    if (lead(b)) {
        const uint8_t *at;
        TRY(name(c, &at));
        struct aml_node *n = find(c->scope, at);
        return n ? give(out, mk_ref(R_NODE, 0, n, 0)) : -ENOENT;
    }
    if (b == 0x83)                              /* DerefOf: what is meant is the place */
        c->p++;
    TRY(eval(c, out));
    return (*out)->type == AML_REF ? 0 : -EINVAL;
}

static int block(struct cx *c, const uint8_t *end) {
    const uint8_t *old = c->end;
    int r = 0;
    c->end = end;
    while (!r && c->p < end)
        r = term(c, 0);
    c->end = old;
    c->p = end;
    return r;
}

/* In a table an error ends its block, not the table. */
static int forgive(struct cx *c, struct aml_node *at, int r) {
    if (r >= 0 || c->f)
        return r;
    if (!aml_errors++)
        aml_os_say("table", at, r);
    return 0;
}

/* ---- declarations --------------------------------------------------------- */

static int bfield(struct cx *c, struct aml_obj *src, uint64_t bit, uint64_t bits, int buf) {
    const uint8_t *at;
    TRY(name(c, &at));
    if (src->type != AML_BUF || !bits || bit + bits > (uint64_t)src->s.len * 8 || bit > ~0u || bits > ~0u)
        return -ERANGE;
    struct aml_obj *o = mk(AML_BFIELD);
    if (o) {
        o->a = (uint8_t)buf;                    /* CreateField's are always buffers */
        o->ref.o = keep(src);
        o->ref.idx = (uint32_t)bit;
        o->ref.bits = (uint32_t)bits;
    }
    return make(c, at, o, 0);
}

static NOINLINE int create_field(struct cx *c, uint8_t op) {
    static const uint8_t bits[] = { 32, 16, 8, 1, 0, 64 };     /* 0x8A to 0x8F */
    OBJ src = 0;
    uint64_t at, n = op == 0x13 ? 0 : bits[op - 0x8A];
    TRY(eval_as(c, AML_BUF, &src));
    TRY(eval_int(c, &at));
    if (op == 0x13)
        TRY(eval_int(c, &n));
    if (at > 1u << 28 || n > 1u << 28)
        return -ERANGE;
    return bfield(c, src, op == 0x13 || op == 0x8D ? at : at * 8, n, op == 0x13);
}

static NOINLINE int fields(struct cx *c, uint8_t op) {
    const uint8_t *end, *at, *old = c->end;
    struct aml_node *n[2] = { 0, 0 };
    uint64_t bank = 0;
    TRY(block_end(c, &end));
    c->end = end;
    int r = 0;
    for (int i = 0; !r && i < (op == 0x81 ? 1 : 2); i++) {
        r = name(c, &at);
        if (!r && !(n[i] = find(c->scope, at)))
            r = -ENOENT;
    }
    if (!r && op == 0x87)
        r = eval_int(c, &bank);
    uint8_t flags = 0, access;
    if (!r)
        r = byte(c, &flags);
    access = flags & 15;
    uint32_t bit = 0, len;
    while (!r && c->p < end) {
        uint8_t b = *c->p;
        if (b == 0) {
            c->p++;
            r = length(c, &len);
            if (!r && len > (1u << 28) - bit)
                r = -ERANGE;
            if (!r)
                bit += len;
        } else if (b == 1 || b == 3) {
            c->p++;
            r = byte(c, &access);
            access &= 15;
            for (int i = 0; !r && i < b / 3 + 1; i++)
                r = byte(c, &b);
        } else if (b == 2) {
            c->p++;
            OBJ skip = 0;
            r = c->p < end && lead(*c->p) ? name(c, &at) : term(c, &skip);
        } else {
            at = c->p;
            if (end - at < 4 || lead(b) != 1 || b == '\\' || b == '^' || b == 0x2E || b == 0x2F) {
                r = -EILSEQ;
                break;
            }
            const uint8_t *e = c->end;
            c->end = at + 4;
            r = name(c, &at);
            c->end = e;
            if (!r)
                r = length(c, &len);
            if (!r && (!len || len > (1u << 28) - bit))
                r = -ERANGE;
            if (r)
                break;
            struct aml_obj *o = mk(AML_FIELD);
            if (o) {
                o->a = access;
                o->b = flags;
                o->c = op == 0x86;
                o->f.at = hold(n[0]);
                o->f.bank = hold(n[1]);
                o->f.bit = bit;
                o->f.bits = len;
                o->f.bankval = bank;
            }
            r = make(c, at, o, 0);
            bit += len;
        }
    }
    c->end = old;
    c->p = end;
    return r;
}

static NOINLINE int region(struct cx *c) {
    const uint8_t *at;
    uint8_t space;
    struct aml_node *n;
    TRY(name(c, &at));
    TRY(byte(c, &space));
    struct aml_obj *o = mk(AML_REGION);
    if (o) {
        o->a = space;
        o->r.p = c->p;
        o->r.end = c->end;
    }
    TRY(make(c, at, o, &n));
    uint64_t v[2] = { 0, 0 };
    int r = eval_int(c, &v[0]);
    if (!r)
        r = eval_int(c, &v[1]);
    if (r)                                      /* in a table: again when it is needed */
        return r;
    n->obj->r.base = v[0];
    n->obj->r.len = v[1];
    n->obj->b = 1;
    return 0;
}

/* Scope, Device, Processor, PowerResource, ThermalZone, Method. */
static NOINLINE int container(struct cx *c, uint8_t op) {
    const uint8_t *end, *at;
    struct aml_node *n = 0, *old = c->scope;
    static const uint8_t type[] = { AML_DEVICE, AML_CPU, AML_POWER, AML_THERMAL };
    static const uint8_t more[] = { 0, 6, 3, 0 };
    TRY(block_end(c, &end));
    const uint8_t *outer = c->end;
    c->end = end;
    int r = name(c, &at);
    if (!r && op == 0x10) {
        n = find(old, at);
        r = n ? 0 : -ENOENT;
    } else if (!r && op == 0x14) {
        uint8_t flags;
        r = byte(c, &flags);
        if (!r) {
            struct aml_obj *o = mk(AML_METHOD);
            if (o) {
                o->a = flags & 7;
                o->m.p = c->p;
                o->m.end = end;
            }
            r = make(c, at, o, &n);
        }
    } else if (!r) {
        uint64_t skip;
        r = number(c, more[op - 0x82], &skip);
        if (!r)
            r = make(c, at, mk(type[op - 0x82]), &n);
    }
    c->end = outer;
    if (!r && op != 0x14) {
        c->scope = n;
        r = block(c, end);
        c->scope = old;
    }
    c->p = end;
    return forgive(c, n ? n : old, r);
}

static NOINLINE int declare(struct cx *c, unsigned op) {
    const uint8_t *at;
    uint64_t skip;
    switch (op) {
    case 0x08: {                                /* Name */
        TRY(name(c, &at));
        OBJ v = 0, x = 0;
        TRY(eval(c, &v));
        TRY(copy(v, &x));
        return make(c, at, keep(x), 0);
    }
    case 0x06: {                                /* Alias */
        TRY(name(c, &at));
        struct aml_node *n = find(c->scope, at), *a;
        TRY(name(c, &at));
        if (!n)
            return -ENOENT;
        TRY(make(c, at, mk(AML_NONE), &a));
        if (!c->f)                              /* a name in a method may be gone before it */
            a->alias = n;
        return 0;
    }
    case 0x15:                                  /* External */
        TRY(name(c, &at));
        return number(c, 2, &skip);
    case 0x5B01:                                /* Mutex */
        TRY(name(c, &at));
        TRY(number(c, 1, &skip));
        return make(c, at, mk(AML_MUTEX), 0);
    default:                                    /* 0x5B02 Event */
        TRY(name(c, &at));
        return make(c, at, mk(AML_EVENT), 0);
    }
}

/* ---- statements ----------------------------------------------------------- */

static NOINLINE int if_while(struct cx *c, uint8_t op) {
    const uint8_t *end, *old = c->end, *start;
    uint64_t v;
    int r;
    TRY(block_end(c, &end));
    start = c->p;
    if (op == 0xA2) {
        do {
            c->p = start;
            c->end = end;
            r = eval_int(c, &v);
            c->end = old;
            if (r || !v)
                break;
            r = block(c, end);
        } while (!r || r == CONTINUE);
        c->p = end;
        return forgive(c, c->scope, r == BREAK ? 0 : r);
    }
    c->end = end;
    r = eval_int(c, &v);
    c->end = old;
    if (!r && v)
        r = block(c, end);
    int took = r || v;
    c->p = end;
    if (c->p < c->end && *c->p == 0xA1) {
        c->p++;
        TRY(block_end(c, &end));
        if (!took)
            r = block(c, end);
        c->p = end;
    }
    return forgive(c, c->scope, r);
}

static NOINLINE int act(struct cx *c, unsigned op, struct aml_obj **out) {
    OBJ r = 0, v = 0;
    uint64_t n = 0, t = 0;
    switch (op) {
    case 0xA4:                                  /* Return */
        TRY(term(c, &v));
        if (c->f && v) {
            aml_drop(c->f->ret);
            c->f->ret = keep(v);
        }
        return RETURN;
    case 0x86:                                  /* Notify */
        TRY(target(c, &r));
        return eval_int(c, &n);
    case 0x5B21:                                /* Stall */
        TRY(eval_int(c, &n));
        aml_os_stall(n > 1000 ? 1000 : n);
        return 0;
    case 0x5B22:                                /* Sleep */
        TRY(eval_int(c, &n));
        aml_os_sleep(n > 5000 ? 5000 : n);
        return aml_os_ns() > g_until ? -ETIMEDOUT : 0;
    case 0x5B23: case 0x5B25:                   /* Acquire, Wait */
        TRY(target(c, &r));
        TRY(op == 0x5B23 ? number(c, 2, &t) : eval_int(c, &t));
        if (!r || r->a != R_NODE || !r->ref.n->obj)
            return -EINVAL;
        if (op == 0x5B25) {
            uint64_t *left = &r->ref.n->obj->i;
            if (r->ref.n->obj->type != AML_EVENT)
                return -EINVAL;
            n = *left ? 0 : ~0ull;
            *left -= !!*left;
            return give_int(out, n);
        }
        if (r->ref.n->obj->type != AML_MUTEX)
            return -EINVAL;
        if (r->ref.n->up == g_root && !memcmp(r->ref.n->name, "_GL_", 4) && !r->ref.n->obj->i)
            TRY(aml_os_lock(1));
        r->ref.n->obj->i++;
        return give_int(out, 0);
    case 0x5B24: case 0x5B26: case 0x5B27:      /* Signal, Reset, Release */
        TRY(target(c, &r));
        if (!r || r->a != R_NODE || !r->ref.n->obj ||
            r->ref.n->obj->type != (op == 0x5B27 ? AML_MUTEX : AML_EVENT))
            return -EINVAL;
        if (op == 0x5B24)
            r->ref.n->obj->i++;
        else if (op == 0x5B26)
            r->ref.n->obj->i = 0;
        else if (!r->ref.n->obj->i)
            return -EINVAL;
        else if (!--r->ref.n->obj->i && r->ref.n->up == g_root && !memcmp(r->ref.n->name, "_GL_", 4))
            return aml_os_lock(0);
        return 0;
    default:                                    /* 0x5B32 Fatal */
        TRY(number(c, 5, &t));
        TRY(eval_int(c, &n));
        aml_os_say("fatal", c->scope, (int)n);
        return -EIO;
    }
}

/* ---- expressions ---------------------------------------------------------- */

static uint64_t bcd(uint64_t v, unsigned from, unsigned to) {
    uint64_t r = 0, m = 1;
    for (int i = 0; i < 16 && v; i++, v /= from, m *= to)
        r += v % from * m;
    return r;
}

static NOINLINE int math(struct cx *c, unsigned op, struct aml_obj **out) {
    uint64_t a, b = 0, r = 0;
    unsigned w = g_wide ? 64 : 32;
    OBJ to = 0, rest = 0, v = 0;
    if (op == 0x75 || op == 0x76) {             /* Increment, Decrement */
        TRY(target(c, &to));
        if (!to)
            return -EINVAL;
        TRY(load(to, &v));
        TRY(aml_int(v, &a));
        aml_drop(v);
        v = 0;
        TRY(give_int(&v, op == 0x75 ? a + 1 : a - 1));
        TRY(store(to, v));
        return give(out, keep(v));
    }
    TRY(eval_int(c, &a));
    if (op != 0x80 && op != 0x81 && op != 0x82 && op < 0x100)
        TRY(eval_int(c, &b));
    if (op == 0x78)
        TRY(target(c, &rest));
    TRY(target(c, &to));
    if ((op == 0x78 || op == 0x85) && !b)
        return -EINVAL;
    switch (op) {
    case 0x72: r = a + b; break;
    case 0x74: r = a - b; break;
    case 0x77: r = a * b; break;
    case 0x78: {
        OBJ m = 0;
        r = a / b;
        TRY(give_int(&m, a % b));
        TRY(store(rest, m));
        break;
    }
    case 0x79: r = b < w ? a << b : 0; break;
    case 0x7A: r = b < w ? a >> b : 0; break;
    case 0x7B: r = a & b; break;
    case 0x7C: r = ~(a & b); break;
    case 0x7D: r = a | b; break;
    case 0x7E: r = ~(a | b); break;
    case 0x7F: r = a ^ b; break;
    case 0x80: r = ~a; break;
    case 0x81: for (r = 0; a; a >>= 1) r++; break;
    case 0x82: for (r = a ? 1 : 0; a && !(a & 1); a >>= 1) r++; break;
    case 0x85: r = a % b; break;
    case 0x5B28: r = bcd(a, 16, 10); break;
    default: r = bcd(a, 10, 16); break;         /* 0x5B29 */
    }
    TRY(give_int(&v, r));
    TRY(store(to, v));
    return give(out, keep(v));
}

/* -1, 0 or 1; b is made like a. */
static int compare(struct aml_obj *a, struct aml_obj *b, int *r) {
    OBJ x = 0, y = 0;
    TRY(conv(a, a->type == AML_REF ? AML_INT : a->type, &x));
    TRY(conv(b, x->type, &y));
    if (x->type == AML_INT) {
        *r = x->i < y->i ? -1 : x->i > y->i;
        return 0;
    }
    if (x->type != AML_STR && x->type != AML_BUF)
        return -EINVAL;
    uint32_t n = x->s.len < y->s.len ? x->s.len : y->s.len, i = 0;
    while (i < n && x->s.p[i] == y->s.p[i])
        i++;
    *r = i < n ? (x->s.p[i] < y->s.p[i] ? -1 : 1) : x->s.len < y->s.len ? -1 : x->s.len > y->s.len;
    return 0;
}

static NOINLINE int logic(struct cx *c, uint8_t op, struct aml_obj **out) {
    uint64_t a, b;
    if (op >= 0x93) {
        OBJ x = 0, y = 0;
        int r;
        TRY(eval(c, &x));
        TRY(eval(c, &y));
        TRY(compare(x, y, &r));
        a = op == 0x93 ? !r : op == 0x94 ? r > 0 : r < 0;
    } else {
        TRY(eval_int(c, &a));
        if (op == 0x92) {
            a = !a;
        } else {
            TRY(eval_int(c, &b));
            a = op == 0x90 ? a && b : a || b;
        }
    }
    return give_int(out, a ? ~0ull : 0);
}

static NOINLINE int data(struct cx *c, uint8_t op, struct aml_obj **out) {
    const uint8_t *end, *old = c->end;
    uint64_t n = 0;
    uint8_t b = 0;
    if (op == 0x0D) {
        const uint8_t *at = c->p;
        do
            TRY(byte(c, &b));
        while (b);
        return give(out, mk_bytes(AML_STR, at, (uint64_t)(c->p - 1 - at)));
    }
    TRY(block_end(c, &end));
    c->end = end;
    int r = op == 0x12 ? byte(c, &b) : eval_int(c, &n);
    if (op == 0x12)
        n = b;
    OBJ o = 0;
    if (!r && op == 0x11) {
        uint64_t have = (uint64_t)(end - c->p);
        o = mk_bytes(AML_BUF, 0, n > have ? n : have);
        if (o)
            memcpy(o->s.p, c->p, have);
        else
            r = -ENOMEM;
    } else if (!r) {
        o = mk(AML_PKG);
        if (!o || n > BYTES_MAX || !(o->pkg.v = get(8 * n + 8)))
            r = -ENOMEM;
        else
            o->pkg.n = (uint32_t)n;
        for (uint32_t i = 0; !r && c->p < end && i < n; i++) {
            if (!lead(*c->p)) {
                OBJ v = 0;
                r = eval(c, &v);
                if (!r)
                    r = copy(v, &o->pkg.v[i]);
                continue;
            }
            const uint8_t *at;
            r = name(c, &at);
            struct aml_obj *path = r ? 0 : mk(AML_PATH);
            if (!r && !path)
                r = -ENOMEM;
            if (path) {
                path->ref.n = hold(c->scope);
                path->path = at;
                o->pkg.v[i] = path;
            }
        }
    }
    c->end = old;
    c->p = end;
    return r ? r : give(out, keep(o));
}

static NOINLINE int concat(struct cx *c, uint8_t op, struct aml_obj **out) {
    OBJ a = 0, b = 0, x = 0, y = 0, to = 0, o = 0;
    TRY(eval(c, &a));
    TRY(eval(c, &b));
    TRY(target(c, &to));
    if (op == 0x84) {                           /* resource templates: one end tag */
        TRY(conv(a, AML_BUF, &x));
        TRY(conv(b, AML_BUF, &y));
        uint32_t n = x->s.len >= 2 ? x->s.len - 2 : 0, m = y->s.len >= 2 ? y->s.len - 2 : 0;
        o = mk_bytes(AML_BUF, 0, (uint64_t)n + m + 2);
        if (!o)
            return -ENOMEM;
        memcpy(o->s.p, x->s.p, n);
        memcpy(o->s.p + n, y->s.p, m);
        o->s.p[n + m] = 0x79;
    } else {
        int type = a->type;
        if (type == AML_REF) {
            TRY(conv(a, AML_INT, &x));
            type = AML_INT;
        }
        int as = type == AML_INT ? AML_BUF : type;
        TRY(conv(b, type == AML_INT ? AML_INT : type, &y));
        OBJ p = 0, q = 0;
        TRY(conv(x ? x : a, as, &p));
        TRY(conv(y, as, &q));
        if (as != AML_STR && as != AML_BUF)
            return -EINVAL;
        o = mk_bytes(as, 0, (uint64_t)p->s.len + q->s.len);
        if (!o)
            return -ENOMEM;
        memcpy(o->s.p, p->s.p, p->s.len);
        memcpy(o->s.p + p->s.len, q->s.p, q->s.len);
    }
    TRY(store(to, o));
    return give(out, keep(o));
}

/* ToBuffer, ToDecimalString, ToHexString, ToInteger, ToString, Mid. */
static NOINLINE int reshape(struct cx *c, uint8_t op, struct aml_obj **out) {
    OBJ a = 0, to = 0, o = 0;
    uint64_t n = 0, m = 0;
    TRY(eval(c, &a));
    if (a->type == AML_REF) {
        OBJ v = 0;
        TRY(load(a, &v));
        aml_drop(a);
        a = keep(v);
    }
    if (op == 0x9C || op == 0x9E)
        TRY(eval_int(c, &n));
    if (op == 0x9E)
        TRY(eval_int(c, &m));
    TRY(target(c, &to));
    char t[24];
    if (op == 0x96) {
        TRY(conv(a, AML_BUF, &o));
    } else if (op == 0x99) {
        if (a->type == AML_STR) {
            TRY(text_int(a, 10, &n));
            TRY(give_int(&o, n));
        } else {
            TRY(conv(a, AML_INT, &o));
        }
    } else if (op == 0x97 || op == 0x98) {
        unsigned base = op == 0x97 ? 10 : 16;
        if (a->type == AML_STR)
            o = keep(a);
        else if (a->type == AML_BUF)
            o = bytes_text(a, base, base == 16 ? "0x" : "", ',');
        else if (a->type == AML_INT && base == 10)
            o = mk_bytes(AML_STR, t, digits(t, a->i, 10, 1));
        else if (a->type == AML_INT)
            o = mk_bytes(AML_STR, t, digits(t, a->i, 16, g_wide ? 16 : 8));
        else
            return -EINVAL;
    } else if (op == 0x9C) {
        OBJ b = 0;
        uint32_t k = 0;
        TRY(conv(a, AML_BUF, &b));
        while (k < b->s.len && k < n && b->s.p[k])
            k++;
        o = mk_bytes(AML_STR, b->s.p, k);
    } else {
        OBJ b = 0;
        TRY(conv(a, a->type == AML_INT ? AML_STR : a->type, &b));
        if (b->type != AML_STR && b->type != AML_BUF)
            return -EINVAL;
        n = n > b->s.len ? b->s.len : n;
        m = m > b->s.len - n ? b->s.len - n : m;
        o = mk_bytes(b->type, b->s.p + n, m);
    }
    if (!o)
        return -ENOMEM;
    TRY(store(to, o));
    return give(out, keep(o));
}

static NOINLINE int match(struct cx *c, struct aml_obj **out) {
    OBJ k = 0, x = 0, y = 0;
    uint8_t how[2];
    uint64_t i;
    TRY(eval(c, &k));
    TRY(byte(c, &how[0]));
    TRY(eval(c, &x));
    TRY(byte(c, &how[1]));
    TRY(eval(c, &y));
    TRY(eval_int(c, &i));
    if (k->type != AML_PKG || how[0] > 5 || how[1] > 5)
        return -EINVAL;
    for (; i < k->pkg.n; i++) {
        OBJ e = aml_at(k, (uint32_t)i);
        int ok = !!e, r;
        for (int j = 0; ok && j < 2; j++) {     /* always, ==, <=, <, >=, > */
            if (!how[j])
                continue;
            ok = !compare(j ? y : x, e, &r);
            r = -r;                             /* the element against the value */
            ok = ok && (how[j] == 1 ? !r : how[j] == 2 ? r <= 0 : how[j] == 3 ? r < 0 : how[j] == 4 ? r >= 0 : r > 0);
        }
        if (ok)
            return give_int(out, i);
    }
    return give_int(out, ~0ull);
}

/* Store, CopyObject, RefOf, CondRefOf, DerefOf, Index, SizeOf, ObjectType. */
static NOINLINE int object(struct cx *c, unsigned op, struct aml_obj **out) {
    OBJ v = 0, r = 0, o = 0;
    uint64_t n;
    switch (op) {
    case 0x70: case 0x9D:
        TRY(eval(c, &v));
        TRY(target(c, &r));
        if (op == 0x9D && r && r->a == R_NODE) {    /* no conversion */
            struct aml_obj *old = r->ref.n->obj;
            if (old && old->type > AML_PKG && old->type != AML_REF)
                return -EINVAL;
            TRY(copy(v, &o));
            r->ref.n->obj = keep(o);
            aml_drop(old);
        } else {
            TRY(store(r, v));
        }
        return give(out, keep(v));
    case 0x71:
        TRY(target(c, &r));
        return r ? give(out, keep(r)) : -EINVAL;
    case 0x5B12: {
        int e = target(c, &r);
        if (e && e != -ENOENT)
            return e;
        TRY(target(c, &o));
        if (r)
            TRY(store(o, r));
        return give_int(out, r ? ~0ull : 0);
    }
    case 0x83:
        TRY(eval(c, &v));
        if (v->type == AML_REF)
            return load(v, out);
        return -EINVAL;
    case 0x88:
        TRY(eval(c, &v));
        TRY(eval_int(c, &n));
        TRY(target(c, &r));
        if (v->type == AML_REF) {
            TRY(load(v, &o));
            aml_drop(v);
            v = keep(o);
        }
        if (v->type != AML_PKG && v->type != AML_STR && v->type != AML_BUF)
            return -EINVAL;
        if (n >= (v->type == AML_PKG ? v->pkg.n : v->s.len))
            return -ERANGE;
        aml_drop(o);
        o = mk_ref(R_INDEX, v, 0, (uint32_t)n);
        if (!o)
            return -ENOMEM;
        TRY(store(r, o));
        return give(out, keep(o));
    default: {                                  /* 0x87 SizeOf, 0x8E ObjectType */
        TRY(target(c, &r));
        if (!r)
            return -EINVAL;
        struct aml_obj *at = r->a == R_NODE ? r->ref.n->obj : 0;
        if (op == 0x8E && r->a == R_DEBUG)
            return give_int(out, 16);
        if (op == 0x8E && at && at->type != AML_REF)
            return give_int(out, at->type <= AML_BFIELD ? at->type : 0);
        int e = load(r, &v);
        for (int i = 0; !e && v->type == AML_REF && i < 8; i++) {
            if (op == 0x8E && v->a == R_NODE && v->ref.n->obj && v->ref.n->obj->type != AML_REF)
                return give_int(out, v->ref.n->obj->type <= AML_BFIELD ? v->ref.n->obj->type : 0);
            OBJ x = 0;
            e = load(v, &x);
            if (!e) {
                aml_drop(v);
                v = keep(x);
            }
        }
        if (op == 0x8E)
            return e && e != -ENOENT ? e : give_int(out, e ? 0 : v->type);
        if (e)
            return e;
        if (v->type == AML_PKG)
            return give_int(out, v->pkg.n);
        return v->type == AML_STR || v->type == AML_BUF ? give_int(out, v->s.len) : -EINVAL;
    }
    }
}

/* ---- calls ---------------------------------------------------------------- */

static int osi(struct aml_obj *a, struct aml_obj **out) {
    static const char os[][16] = { "Windows 2000", "Windows 2001", "Windows 2001 SP1", "Windows 2001 SP2",
        "Windows 2006", "Windows 2006 SP1", "Windows 2009", "Windows 2012", "Windows 2013", "Windows 2015" };
    int yes = 0;
    if (a && a->type == AML_STR)
        for (unsigned i = 0; i < sizeof os / sizeof *os; i++) {
            uint32_t n = 0;
            while (n < 16 && os[i][n])
                n++;
            yes |= a->s.len == n && !memcmp(a->s.p, os[i], n);
        }
    return give_int(out, yes ? ~0ull : 0);
}

/* The value of a name; of a method its result, which may be none. */
static int call(struct aml_node *n, struct aml_obj **arg, int args, struct aml_obj **out) {
    if (!n)
        return -ENOENT;
    if (!n->obj || n->obj->type != AML_METHOD)
        return load_obj(n->obj, n, out);
    OBJ m = keep(n->obj);
    if (args != m->a)
        return -EINVAL;
    if (!m->m.p)
        return osi(arg[0], out);
    if (g_calls >= CALLS_MAX)
        return -ELOOP;
    struct frame *f = get(sizeof *f);
    if (!f)
        return -ENOMEM;
    struct cx c = { m->m.p, m->m.end, n, f };
    int r = 0;
    for (int i = 0; !r && i < args; i++) {
        f->box[8 + i] = mk(AML_BOX);
        if (!f->box[8 + i])
            r = -ENOMEM;
        else
            f->box[8 + i]->ref.o = keep(arg[i]);
    }
    g_calls++;
    if (!r)
        r = block(&c, c.end);
    g_calls--;
    while (f->temp) {
        struct aml_node *t = f->temp;
        f->temp = t->temp;
        unmake(t);
    }
    if (r == RETURN)
        r = 0;
    if (!r && f->ret && out)
        *out = keep(f->ret);
    aml_drop(f->ret);
    for (int i = 0; i < 15; i++)
        aml_drop(f->box[i]);
    put(f);
    return r > 0 ? -EILSEQ : r;
}

static NOINLINE int named(struct cx *c, struct aml_obj **out) {
    const uint8_t *at;
    TRY(name(c, &at));
    struct aml_node *n = find(c->scope, at);
    if (!n)
        return -ENOENT;
    struct aml_obj *arg[7] = { 0 };
    int args = n->obj && n->obj->type == AML_METHOD ? n->obj->a : 0, r = 0;
    hold(n);
    for (int i = 0; !r && i < args; i++)
        r = eval(c, &arg[i]);
    if (!r)
        r = call(n, arg, args, out);
    for (int i = 0; i < args; i++)
        aml_drop(arg[i]);
    let_go(n);
    return r;
}

/* ---- one step ------------------------------------------------------------- */

static int term(struct cx *c, struct aml_obj **out) {
    uint8_t b;
    unsigned op;
    uint64_t v;
    TRY(step());
    if (aml_os_stack() < STACK_MIN)
        return -E2BIG;
    if (c->p >= c->end)
        return -EILSEQ;
    if (lead(*c->p))
        return named(c, out);
    TRY(byte(c, &b));
    op = b;
    if (b == 0x5B) {
        TRY(byte(c, &b));
        op = 0x5B00u | b;
    }
    if (b >= 0x60 && b <= 0x6E && op == b) {
        struct aml_obj *x = box(c, b);
        return !x ? -EINVAL : !x->ref.o ? -ENOENT : give(out, keep(x->ref.o));
    }
    switch (op) {
    case 0x00: case 0x01: return give_int(out, op);
    case 0xFF: return give_int(out, ~0ull);
    case 0x0A: case 0x0B: case 0x0C: case 0x0E:
        TRY(number(c, op == 0x0A ? 1 : op == 0x0B ? 2 : op == 0x0C ? 4 : 8, &v));
        return give_int(out, v);
    case 0x5B30: return give_int(out, 2);
    case 0x5B33: return give_int(out, aml_os_ns() / 100);
    case 0x5B31: return give(out, mk_ref(R_DEBUG, 0, 0, 0));
    case 0x0D: case 0x11: case 0x12: case 0x13: return data(c, b, out);
    case 0x06: case 0x08: case 0x15: case 0x5B01: case 0x5B02: return declare(c, op);
    case 0x10: case 0x14: case 0x5B82: case 0x5B83: case 0x5B84: case 0x5B85: return container(c, b);
    case 0x5B80: return region(c);
    case 0x5B81: case 0x5B86: case 0x5B87: return fields(c, b);
    case 0x5B13: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8F: return create_field(c, b);
    case 0xA0: case 0xA2: return if_while(c, b);
    case 0xA3: case 0xCC: return 0;
    case 0xA5: return BREAK;
    case 0x9F: return CONTINUE;
    case 0xA4: case 0x86: case 0x5B21: case 0x5B22: case 0x5B23: case 0x5B24: case 0x5B25: case 0x5B26:
    case 0x5B27: case 0x5B32: return act(c, op, out);
    case 0x72: case 0x74: case 0x75: case 0x76: case 0x77: case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F: case 0x80: case 0x81: case 0x82: case 0x85: case 0x5B28:
    case 0x5B29: return math(c, op, out);
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: return logic(c, b, out);
    case 0x73: case 0x84: return concat(c, b, out);
    case 0x96: case 0x97: case 0x98: case 0x99: case 0x9C: case 0x9E: return reshape(c, b, out);
    case 0x89: return match(c, out);
    case 0x70: case 0x9D: case 0x71: case 0x5B12: case 0x83: case 0x88: case 0x87: case 0x8E:
        return object(c, op, out);
    default: return -ENOSYS;
    }
}

/* ---- from outside --------------------------------------------------------- */

static void begin(uint32_t ops, uint64_t ns, uint32_t bytes) {
    g_ops = 0;
    g_ops_max = ops;
    g_until = aml_os_ns() + ns;
    g_live_max = g_live + bytes;
    g_calls = 0;
}

int aml_init(void) {
    static const struct { char name[5]; uint8_t type; } first[] = {
        { "_GPE", AML_SCOPE }, { "_PR_", AML_SCOPE }, { "_SB_", AML_DEVICE }, { "_SI_", AML_SCOPE },
        { "_TZ_", AML_SCOPE }, { "_GL_", AML_MUTEX }, { "_OSI", AML_METHOD }, { "_REV", AML_INT } };
    begin(OPS_MAX, NS_MAX, BYTES_MAX);
    g_wide = 1;
    g_root = get(sizeof *g_root);
    if (!g_root)
        return -ENOMEM;
    g_root->refs = 1;
    memcpy(g_root->name, "\\___", 4);
    struct cx c = { 0, 0, g_root, 0 };
    for (unsigned i = 0; i < sizeof first / sizeof *first; i++) {
        struct aml_obj *o = mk(first[i].type);
        if (o && first[i].type == AML_METHOD)
            o->a = 1;
        if (o && first[i].type == AML_INT)
            o->i = 2;
        TRY(make(&c, (const uint8_t *)first[i].name, o, 0));
    }
    return give(0, mk(AML_NONE));
}

int aml_load(const uint8_t *code, uint32_t len, int bits64) {
    struct cx c = { code, code + len, g_root, 0 };
    begin(20 * OPS_MAX, 4 * NS_MAX, LOAD_MAX);
    g_wide = bits64;
    return block(&c, c.end);
}

int aml_call(struct aml_node *n, const uint64_t *arg, int args, struct aml_obj **out) {
    struct aml_obj *a[7] = { 0 };
    int r = args > 7 ? -EINVAL : 0;
    begin(OPS_MAX, NS_MAX, BYTES_MAX);
    for (int i = 0; !r && i < args; i++)
        r = give_int(&a[i], arg[i]);
    if (!r)
        r = call(n, a, args, out);
    for (int i = 0; i < args && i < 7; i++)
        aml_drop(a[i]);
    return r;
}

static int id_is(struct aml_obj *o, const char *id) {
    char t[8];
    if (o && o->type == AML_STR)
        return o->s.len == strlen(id) && !memcmp(o->s.p, id, o->s.len);
    if (!o || o->type != AML_INT)
        return 0;
    uint32_t v = __builtin_bswap32((uint32_t)o->i);
    t[0] = (char)('@' + ((v >> 26) & 31));
    t[1] = (char)('@' + ((v >> 21) & 31));
    t[2] = (char)('@' + ((v >> 16) & 31));
    (void)digits(t + 3, v & 0xFFFF, 16, 4);
    return strlen(id) == 7 && !memcmp(t, id, 7);
}

int aml_is(struct aml_node *dev, const char *id) {
    static const char key[2][5] = { "_HID", "_CID" };
    for (int i = 0; i < 2; i++) {
        struct aml_node *n = aml_child(dev, key[i]);
        OBJ o = 0;
        if (!n || call(n, 0, 0, &o) || !o)
            continue;
        if (id_is(o, id))
            return 1;
        for (uint32_t k = 0; o->type == AML_PKG && k < o->pkg.n; k++) {
            OBJ e = aml_at(o, k);
            if (id_is(e, id))
                return 1;
        }
    }
    return 0;
}
