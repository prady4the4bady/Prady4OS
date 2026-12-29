/* tools/fuzz/prog.c -- programs: make one, change one, write and read one (DDR-1264 3.3, 3.4).
 *
 * As text, one call a line, addresses counted from the call's own data:
 *
 *   who user
 *   open$new(&0, 0x42, 0x1a4) @4:2f463000        r0 is what it returns
 *   write(r0, &0, 0x3) @3:616263                 w1+4 would be the word at 4 in call 1's data
 *   poll(&8, 0x1, 0x0) @16:... ^8                ^8: the data has an address of its own at 8 */
#include <stdlib.h>
#include <string.h>
#include "engine.h"

static _Thread_local u64 t_seed;
void prog_seed(u64 s) { t_seed = s * 0x9E3779B97F4A7C15ull | 1; }
u64 rnd(void) {
    t_seed ^= t_seed << 13;
    t_seed ^= t_seed >> 7;
    t_seed ^= t_seed << 17;
    return t_seed * 0x2545F4914F6CDD1Dull;
}
u32 below(u32 n) { return n ? (u32)((rnd() >> 32) % n) : 0; }

static u64 any(void) {
    static const u64 edge[] = {
        0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 255, 256, 511, 512, 513, 1000, 1023, 1024,
        4095, 4096, 4097, 8192, 65535, 65536, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000, 0x7fffffffffffffff,
        0x8000000000000000, 0xffffffffffffffff, 0xfffffffffffffffe, 0xfffffffffffff000, FUZZ_VA, FUZZ_VA + FUZZ_DATA - 1,
        FUZZ_VA + FUZZ_DATA, 0x8E20000000, 0x8000000000, 0x7FFFFFF00000, 0x7ffffffff000, 0x800000000000,
        0xffff800000000000, 0xffffffff80000000, 0xFFFFC00000000000, 0x400000, 0x100000,
    };
    if (below(4))
        return edge[below(sizeof edge / sizeof *edge)];
    return rnd() >> below(64);
}

/* --- making a call -------------------------------------------------------- */
static int room(struct call *c, int n) {                   /* aligned to 8; -1: full */
    int at = (c->len + 7) & ~7;
    if (n < 0 || at + n > CHUNK)
        return -1;
    c->len = at + n;
    return at;
}
static void put(struct call *c, int at, u64 v, int size) {
    if (at >= 0 && size <= 8 && at + size <= CHUNK)
        memcpy(c->data + at, &v, (size_t)size);
}

/* Which earlier call gives a `res`? FA_RESULT or FA_WORD into *a; 0: none does. */
static int giver(const struct prog *p, int before, int res, struct fuzz_arg *a) {
    int n = 0;
    for (int i = 0; i < before; i++) {
        const struct desc *d = &g_desc[p->c[i].d];
        if (d->gives == res && !below((u32)++n))
            *a = (struct fuzz_arg){ FA_RESULT, (u32)i, below(4) };
        for (int k = 0; k < d->nargs; k++) {
            int at = (int)p->c[i].a[k].v;
            if (p->c[i].a[k].kind != FA_DATA)
                continue;
            for (int j = 0; j < d->arg[k]->nfield; at += d->arg[k]->field[j++].size)
                if (d->arg[k]->field[j].gives == res && !below((u32)++n))
                    *a = (struct fuzz_arg){ FA_WORD, (u32)i, (u64)at };
        }
    }
    return n;
}

static u64 small(int res) {
    if (!strcmp(g_res[res], "area") || !strcmp(g_res[res], "ring"))
        return below(3) ? 0x8E20000000 : FUZZ_VA;
    return below(6);
}

static int fill(struct call *c, const struct node *n, int *size);

/* A value; *last is the length of the data before it. */
static u64 value(struct call *c, const struct node *n, int last) {
    const struct item *it = &n->item[below((u32)n->nitem)];
    u64 v = 0;
    if (n->maybe && !below(4))
        return 0;
    if (n->kind == N_OR) {
        for (int i = 0; i < n->nitem; i++)
            if (!below(3))
                v |= n->item[i].kind == I_ANY ? any() : n->item[i].lo;
        return v;
    }
    switch (it->kind) {
    case I_RANGE:
        return below(8) ? it->lo + (it->hi - it->lo < 0xffffffff ? below((u32)(it->hi - it->lo) + 1) : rnd())
                        : it->hi;
    case I_ANY:
        return any();
    case I_LEN:
        return below(12) ? (u64)last : any();
    case I_RES:
        return small(it->res);
    default:
        (void)c;
        return 0;
    }
}

static int fill_struct(struct call *c, const struct node *n, int at) {
    int times = n->times == 1 ? 1 : 1 + (int)below((u32)n->times), one = 0, o = at;
    for (int j = 0; j < n->nfield; j++)
        one += n->field[j].size;
    if (at < 0)
        at = o = room(c, one * times);
    for (int t = 0; t < times && at >= 0; t++)
        for (int j = 0; j < n->nfield; o += n->field[j++].size) {
            const struct field *f = &n->field[j];
            int len;
            if (!f->n)
                continue;
            if (f->n->kind == N_PTR) {
                int to = f->n->maybe && !below(4) ? -1 : fill(c, f->n, &len);
                if (to >= 0 && c->nrel < 16) {
                    put(c, o, (u64)to, 8);
                    c->rel[c->nrel++] = (uint16_t)o;
                }
            } else if (f->n->item[0].kind == I_TEXT) {
                strncpy((char *)c->data + o, f->n->item[below((u32)f->n->nitem)].text, (size_t)f->size - 1);
            } else {
                put(c, o, value(c, f->n, one * times), f->size);
            }
        }
    return at;
}

/* What an N_PTR points at, in the call's data: its offset, or -1. */
static int fill(struct call *c, const struct node *n, int *size) {
    int at;
    *size = n->out;
    if (n->field) {
        int was = (c->len + 7) & ~7;
        at = fill_struct(c, n, -1);
        *size = 0;
        for (int j = 0; j < n->nfield; j++)
            *size += n->field[j].size;
        if (at >= 0 && n->times > 1 && c->nrel == 0)
            *size = c->len - was;
    } else if (n->nitem) {
        const char *s = n->item[below((u32)n->nitem)].text;
        *size = (int)strlen(s);
        at = room(c, *size + 1);
        if (at >= 0)
            memcpy(c->data + at, s, (size_t)*size + 1);
    } else if (n->rnd) {
        *size = below(4) ? n->rnd : 1 + (int)below((u32)n->rnd);
        at = room(c, *size);
        int same = !below(3);
        for (int i = 0; i < *size && at >= 0; i++)
            c->data[at + i] = same ? 'a' : (uint8_t)rnd();
    } else {
        at = room(c, *size);
    }
    return at;
}

static void insert(struct prog *p, int at, int d, int depth);

/* An argument for call `i` of p, which is not in place yet; calls before `i` may be looked at. */
static void make_arg(struct prog *p, int i, struct call *c, int k, int *last) {
    const struct node *n = g_desc[c->d].arg[k];
    struct fuzz_arg *a = &c->a[k];
    *a = (struct fuzz_arg){ FA_VALUE, 0, 0 };
    if (n->kind == N_PTR) {
        int at = n->maybe && !below(4) ? -1 : fill(c, n, last);
        if (at >= 0)
            *a = (struct fuzz_arg){ FA_DATA, 0, (u64)at };
        return;
    }
    if (n->kind == N_SET) {
        const struct item *it = &n->item[below((u32)n->nitem)];
        if (it->kind == I_SLOT) {
            a->kind = EA_SLOT;
            return;
        }
        if (it->kind == I_RES) {
            if (!below(12) || !giver(p, i, it->res, a))
                a->v = small(it->res);
            return;
        }
    }
    a->v = value(c, n, *last);
}

static int may(const struct prog *p, int d) {
    const struct desc *x = &g_desc[d];
    if (x->never || (x->sovereign && p->who != FW_SOVEREIGN))
        return 0;
    if (!strcmp(x->name, "fork")) {                        /* each one doubles the processes */
        int n = 0;
        for (int i = 0; i < p->n; i++)
            n += p->c[i].d == d;
        return n < 2;
    }
    return 1;
}

static int pick(const struct prog *p) {
    for (;;) {
        int d = (int)below((u32)g_ndesc);
        if (p->who == FW_SOVEREIGN && !g_desc[d].sovereign && below(3))
            continue;
        if (may(p, d))
            return d;
    }
}

/* A new call d at `at`, usually with the calls before it that give what it needs. */
static void insert(struct prog *p, int at, int d, int depth) {
    if (p->n >= (int)FUZZ_CALLS || !may(p, d))
        return;
    for (int k = 0; k < g_desc[d].nargs && depth < 3; k++) {
        const struct node *n = g_desc[d].arg[k];
        struct fuzz_arg a;
        if (n->kind != N_SET || n->item[0].kind != I_RES || !below(5) || giver(p, at, n->item[0].res, &a))
            continue;
        int g[16], ng = 0;
        for (int i = 0; i < g_ndesc; i++) {
            int gives = g_desc[i].gives == n->item[0].res;
            for (int m = 0; m < g_desc[i].nargs; m++)
                for (int j = 0; j < g_desc[i].arg[m]->nfield; j++)
                    gives |= g_desc[i].arg[m]->field[j].gives == n->item[0].res;
            if (gives && ng < 16 && may(p, i))
                g[ng++] = i;
        }
        if (ng) {
            int was = p->n;
            insert(p, at, g[below((u32)ng)], depth + 1);
            at += p->n - was;
        }
    }
    if (p->n >= (int)FUZZ_CALLS)
        return;
    struct call c;
    int last = 0;
    memset(&c, 0, sizeof c);
    c.d = d;
    for (int k = 0; k < g_desc[d].nargs; k++)
        make_arg(p, at, &c, k, &last);
    memmove(&p->c[at + 1], &p->c[at], sizeof *p->c * (size_t)(p->n - at));
    p->c[at] = c;
    p->n++;
    for (int i = at + 1; i < p->n; i++)
        for (int k = 0; k < 6; k++)
            if ((p->c[i].a[k].kind == FA_RESULT || p->c[i].a[k].kind == FA_WORD) && (int)p->c[i].a[k].from >= at)
                p->c[i].a[k].from++;
}

void prog_cut(struct prog *p, int at) {
    for (int i = at + 1; i < p->n; i++)
        for (int k = 0; k < 6; k++) {
            struct fuzz_arg *a = &p->c[i].a[k];
            if (a->kind != FA_RESULT && a->kind != FA_WORD)
                continue;
            if ((int)a->from == at)
                *a = (struct fuzz_arg){ FA_VALUE, 0, a->kind == FA_WORD ? 3 : a->v };
            else if ((int)a->from > at)
                a->from--;
        }
    memmove(&p->c[at], &p->c[at + 1], sizeof *p->c * (size_t)(p->n - at - 1));
    p->n--;
}

void prog_make(struct prog *p) {
    static const int who[] = { FW_ROOT, FW_ROOT, FW_ROOT, FW_USER, FW_USER, FW_AGENT, FW_SOVEREIGN };
    memset(p, 0, sizeof *p);
    p->who = who[below(sizeof who / sizeof *who)];
    for (int n = 2 + (int)below(8); p->n < n;)
        insert(p, p->n, pick(p), 0);
}

static void change_value(struct fuzz_arg *a) {
    switch (below(7)) {
    case 0: a->v = any(); break;
    case 1: a->v += below(2) ? 1 : (u64)-1; break;
    case 2: a->v ^= 1ull << below(64); break;
    case 3: a->v = (a->v & ~0xffffffffull) | (u32)(a->v ^ 1u << below(32)); break;
    case 4: {
        u32 at = 8 * below(4);
        a->v = (a->v & ~(0xffull << at)) | (u64)below(256) << at;
        break;
    }
    default: {
        u32 at = 4 * below(below(3) ? 8 : 16);
        a->v = (a->v & ~(0xfull << at)) | (u64)below(16) << at;
    }
    }
}

/* The operation number that makes a line of calls.txt this variant stays, and so does the slot. */
static int fixed(const struct desc *d, int k) {
    const struct node *n = d->arg[k];
    if (n->kind != N_SET || n->nitem != 1)
        return 0;
    return n->item[0].kind == I_SLOT ||
           (k == 0 && strchr(d->name, '$') && n->item[0].kind == I_RANGE && n->item[0].lo == n->item[0].hi);
}

static void change_call(struct prog *p, int i) {
    struct call *c = &p->c[i];
    const struct desc *d = &g_desc[c->d];
    if (c->len && !below(3)) {
        for (u32 n = 1 + below(4); n; n--) {
            int at = (int)below((u32)c->len);
            if (below(2))
                c->data[at] = (uint8_t)rnd();
            else
                put(c, at & ~3, any(), 4);
        }
        /* An address in the data stays one. */
        for (int r = 0; r < c->nrel; r++)
            put(c, c->rel[r], below((u32)c->len), 8);
        return;
    }
    int k = (int)below((u32)d->nargs), last = c->len;
    for (int t = 0; t < d->nargs && fixed(d, k); t++)
        k = (k + 1) % d->nargs;
    if (!d->nargs || fixed(d, k))
        return;
    struct fuzz_arg *a = &c->a[k];
    if (a->kind == FA_DATA || (d->arg[k]->kind == N_SET && d->arg[k]->item[0].kind == I_RES && below(3))) {
        make_arg(p, i, c, k, &last);
    } else {
        if (a->kind != FA_VALUE)
            *a = (struct fuzz_arg){ FA_VALUE, 0, below(8) };
        change_value(a);
    }
}

void prog_change(struct prog *p, const struct prog *other) {
    for (u32 n = 1 + below(5); n; n--) {
        u32 what = below(24);
        if (!p->n || what < 5) {
            insert(p, (int)below((u32)p->n + 1), pick(p), 1);
        } else if (what < 9 && p->n < (int)FUZZ_CALLS) {     /* the same call again, a little different */
            int i = (int)below((u32)p->n);
            if (!may(p, p->c[i].d))
                continue;
            p->c[p->n] = p->c[i];
            change_call(p, p->n++);
        } else if (what >= 20) {                           /* one call many times: up to fifteen tries in one run */
            int i = (int)below((u32)p->n);
            while (p->n < (int)FUZZ_CALLS && may(p, p->c[i].d)) {
                p->c[p->n] = p->c[i];
                change_call(p, p->n++);
            }
            return;
        } else if (what < 11 && p->n > 1) {
            prog_cut(p, (int)below((u32)p->n));
        } else if (what < 13 && other && (other->who == p->who || other->who != FW_SOVEREIGN)) {
            int base = p->n;
            for (int i = 0; i < other->n && p->n < (int)FUZZ_CALLS; i++) {
                if (!may(p, other->c[i].d))
                    break;
                p->c[p->n] = other->c[i];
                for (int k = 0; k < 6; k++)
                    if (p->c[p->n].a[k].kind == FA_RESULT || p->c[p->n].a[k].kind == FA_WORD)
                        p->c[p->n].a[k].from += (u32)base;
                p->n++;
            }
        } else {
            change_call(p, (int)below((u32)p->n));
        }
    }
}

/* --- for the machine ------------------------------------------------------ */
int prog_pack(const struct prog *p, int slot, struct fuzz_prog *out) {
    u32 at[FUZZ_CALLS], len = 0;
    memset(out, 0, sizeof *out);
    out->who = (u32)p->who;
    out->ncalls = (u32)p->n;
    for (int i = 0; i < p->n; i++) {
        const struct call *c = &p->c[i];
        at[i] = len;
        if (len + (u32)c->len > FUZZ_DATA)
            return -1;
        memcpy(out->data + len, c->data, (size_t)c->len);
        for (int r = 0; r < c->nrel; r++) {
            u64 v;
            memcpy(&v, c->data + c->rel[r], 8);
            v += FUZZ_VA + len;
            memcpy(out->data + len + c->rel[r], &v, 8);
        }
        out->c[i].nr = g_desc[c->d].nr;
        out->c[i].nargs = (u32)g_desc[c->d].nargs;
        for (int k = 0; k < 6; k++) {
            struct fuzz_arg a = c->a[k];
            if (a.kind == FA_DATA)
                a.v += len;
            else if (a.kind == FA_WORD)
                a.v += at[a.from];
            else if (a.kind == EA_SLOT)
                a = (struct fuzz_arg){ FA_VALUE, 0, (u64)slot };
            out->c[i].a[k] = a;
        }
        /* A sleep without an alarm ends the test like a power-off (calls.txt). */
        if (!strncmp(g_desc[c->d].name, "power", 5) && (c->a[0].kind != FA_VALUE || c->a[0].v == 1))
            return -1;
        len = (len + (u32)c->len + 7) & ~7u;
    }
    return 0;
}

/* --- as text -------------------------------------------------------------- */
static const char *const g_who[] = { "root", "user", "agent", "sovereign" };

void prog_print(FILE *f, const struct prog *p) {
    fprintf(f, "who %s\n", g_who[p->who]);
    for (int i = 0; i < p->n; i++) {
        const struct call *c = &p->c[i];
        fprintf(f, "%s(", g_desc[c->d].name);
        for (int k = 0; k < g_desc[c->d].nargs; k++) {
            const struct fuzz_arg *a = &c->a[k];
            if (k)
                fputs(", ", f);
            switch (a->kind) {
            case FA_RESULT: fprintf(f, "r%u?%#lx", a->from, (unsigned long)a->v); break;
            case FA_WORD:   fprintf(f, "w%u+%lu", a->from, (unsigned long)a->v); break;
            case FA_DATA:   fprintf(f, "&%lu", (unsigned long)a->v); break;
            case EA_SLOT:   fputs("slot", f); break;
            default:        fprintf(f, "%#lx", (unsigned long)a->v);
            }
        }
        fputc(')', f);
        if (c->len) {
            int end = c->len;
            while (end && !c->data[end - 1])
                end--;
            fprintf(f, " @%d:", c->len);
            for (int b = 0; b < end; b++)
                fprintf(f, "%02x", c->data[b]);
            for (int r = 0; r < c->nrel; r++)
                fprintf(f, " ^%u", c->rel[r]);
        }
        fputc('\n', f);
    }
    fputc('\n', f);
}

static void bad_text(const char *l) {
    fprintf(stderr, "not a program: %s\n", l);
    exit(2);
}

static void read_call(struct prog *p, char *l) {
    struct call *c = &p->c[p->n];
    char *s = strchr(l, '(');
    if (!s || p->n == (int)FUZZ_CALLS)
        bad_text(l);
    *s++ = 0;
    memset(c, 0, sizeof *c);
    if ((c->d = desc_find(l)) < 0)
        bad_text(l);
    for (int k = 0; k < g_desc[c->d].nargs; k++) {
        struct fuzz_arg *a = &c->a[k];
        s += strspn(s, " ,");
        if (!strncmp(s, "slot", 4)) {
            a->kind = EA_SLOT;
            s += 4;
        } else if (*s == '&') {
            a->kind = FA_DATA;
            a->v = strtoull(s + 1, &s, 0);
            if (a->v > CHUNK)
                bad_text(s);
        } else if (*s == 'r' || *s == 'w') {
            a->kind = *s == 'r' ? FA_RESULT : FA_WORD;
            a->from = (u32)strtoul(s + 1, &s, 10);
            if ((int)a->from >= p->n)
                bad_text(s);
            a->v = *s == '?' || *s == '+' ? strtoull(s + 1, &s, 0) : 0;
        } else {
            a->v = strtoull(s, &s, 0);
        }
    }
    if (*s++ != ')')
        bad_text(s - 1);
    if ((s = strchr(s, '@'))) {
        c->len = (int)strtol(s + 1, &s, 10);
        if (*s++ != ':' || c->len < 0 || c->len > CHUNK)
            bad_text(s - 1);
        for (int b = 0; b < c->len; b++) {
            unsigned v;
            if (sscanf(s, "%2x", &v) != 1 || *s == ' ')
                break;
            c->data[b] = (uint8_t)v;
            s += 2;
        }
        while ((s = strchr(s, '^')) && c->nrel < 16) {
            c->rel[c->nrel] = (uint16_t)strtoul(s + 1, &s, 10);
            if (c->rel[c->nrel++] > c->len - 8)
                bad_text("^");
        }
    }
    p->n++;
}

int prog_read(FILE *f, struct prog *p) {
    static _Thread_local char l[4096];
    int got = 0;
    memset(p, 0, sizeof *p);
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\n")] = 0;
        if (*l == '#')
            continue;
        if (!*l) {
            if (got)
                return 1;
            continue;
        }
        if (!strncmp(l, "who ", 4)) {
            p->who = -1;
            for (int w = 0; w < 4; w++)
                if (!strcmp(l + 4, g_who[w]))
                    p->who = w;
            if (p->who < 0)
                bad_text(l);
            got = 1;
        } else {
            read_call(p, l);
        }
    }
    return got;
}
