/* tools/fuzz/desc.c -- reads calls.txt and the numbers from syscall.h (DDR-1264 3.3). */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "engine.h"

struct desc g_desc[320];
int g_ndesc, g_nres;
char g_res[32][12];

static struct { char name[40]; u32 nr; int known; } g_num[256];
static int g_nnum, g_line;
static const char *g_file, *g_p;

static void fail(const char *why) {
    fprintf(stderr, "%s:%d: %s, at \"%.30s\"\n", g_file, g_line, why, g_p ? g_p : "");
    exit(2);
}
static void *zalloc(size_t n) {
    void *p = calloc(1, n);
    if (!p) {
        perror("calloc");
        exit(2);
    }
    return p;
}
static void blank(void) { while (*g_p == ' ') g_p++; }
static int eat(const char *s) {
    blank();
    size_t n = strlen(s);
    if (strncmp(g_p, s, n))
        return 0;
    g_p += n;
    return 1;
}
static void need(const char *s) { if (!eat(s)) fail(s); }

static int word(char *out, int size) {
    int n = 0;
    blank();
    while (isalnum((unsigned char)*g_p) || *g_p == '_' || *g_p == '$') {
        if (n == size - 1)
            fail("name too long");
        out[n++] = *g_p++;
    }
    out[n] = 0;
    return n;
}
static int resource(const char *name) {
    for (int i = 0; i < g_nres; i++)
        if (!strcmp(g_res[i], name))
            return i;
    if (g_nres == 32 || strlen(name) >= sizeof g_res[0])
        fail("resource");
    strcpy(g_res[g_nres], name);
    return g_nres++;
}
static u64 number(void) {
    char *end;
    blank();
    u64 v = strtoull(g_p, &end, 0);
    if (end == g_p)
        fail("a number");
    g_p = end;
    return v;
}

static struct item item(void) {
    struct item it;
    memset(&it, 0, sizeof it);
    blank();
    if (*g_p == '"') {
        it.kind = I_TEXT;
        size_t n = 0;
        for (g_p++; *g_p != '"'; g_p++) {
            if (!*g_p || n == sizeof it.text - 1)
                fail("text");
            if (*g_p == '\\' && g_p[1] == 'n') {
                g_p++;
                it.text[n++] = '\n';
            } else {
                it.text[n++] = *g_p;
            }
        }
        g_p++;
    } else if (isdigit((unsigned char)*g_p) || *g_p == '-') {
        it.lo = it.hi = number();
        if (eat(".."))
            it.hi = number();
        if (it.hi < it.lo)
            fail("range");
    } else {
        char w[12];
        if (!word(w, sizeof w))
            fail("a value");
        it.kind = !strcmp(w, "any") ? I_ANY : !strcmp(w, "len") ? I_LEN : !strcmp(w, "slot") ? I_SLOT : I_RES;
        if (it.kind == I_RES)
            it.res = resource(w);
    }
    return it;
}
static void items(struct node *n) {
    struct item buf[32];
    do {
        if (n->nitem == 32)
            fail("too many choices");
        buf[n->nitem++] = item();
    } while (eat("|"));
    n->item = zalloc(sizeof *buf * (size_t)n->nitem);
    memcpy(n->item, buf, sizeof *buf * (size_t)n->nitem);
}

static struct node *node(void) {
    struct node *n = zalloc(sizeof *n);
    if (eat("?"))
        n->maybe = 1;
    if (!eat("&")) {
        n->kind = eat("+") ? N_OR : N_SET;
        items(n);
        return n;
    }
    n->kind = N_PTR;
    if (eat("out ")) {
        n->out = (int)number();
    } else if (eat("rnd ")) {
        n->rnd = (int)number();
    } else if (*g_p == '"') {
        items(n);
    } else {
        struct field buf[32];
        n->times = 1;
        if (!eat("{")) {
            n->times = (int)number();
            need("*");
            need("{");
        }
        do {
            struct field *f = &buf[n->nfield];
            if (n->nfield++ == 32)
                fail("too many fields");
            f->size = (int)number();
            f->gives = -1;
            f->n = 0;
            need(":");
            char w[12];
            if (eat(">")) {
                word(w, sizeof w);
                f->gives = resource(w);
            } else {
                f->n = node();
            }
        } while (eat(","));
        need("}");
        n->field = zalloc(sizeof *buf * (size_t)n->nfield);
        memcpy(n->field, buf, sizeof *buf * (size_t)n->nfield);
    }
    return n;
}

static int num_of(const char *name) {
    char base[40];
    snprintf(base, sizeof base, "%s", name);
    base[strcspn(base, "$")] = 0;
    for (int i = 0; i < g_nnum; i++)
        if (!strcmp(g_num[i].name, base))
            return i;
    return -1;
}

static void line(void) {
    if (eat("-")) {
        char w[40];
        word(w, sizeof w);
        int i = num_of(w);
        need(":");
        blank();
        if (i < 0 || !*g_p)
            fail("a known call and a reason");
        g_num[i].known = 1;
        return;
    }
    if (g_ndesc == (int)(sizeof g_desc / sizeof *g_desc))
        fail("too many lines");
    struct desc *d = &g_desc[g_ndesc++];
    word(d->name, sizeof d->name);
    int i = num_of(d->name);
    if (i < 0)
        fail("a call with a number");
    g_num[i].known = 1;
    d->nr = g_num[i].nr;
    d->gives = -1;
    need("(");
    while (!eat(")")) {
        if (d->nargs)
            need(",");
        if (d->nargs == 6)
            fail("six arguments at most");
        d->arg[d->nargs++] = node();
    }
    if (eat("->")) {
        char w[12];
        word(w, sizeof w);
        d->gives = resource(w);
    }
    if (eat("!s"))
        d->sovereign = 1;
    if (eat("!n"))
        d->never = 1;
    blank();
    if (*g_p)
        fail("the end of the line");
}

static void add_number(const char *name, u32 nr) {
    if (g_nnum == 256)
        fail("too many numbers");
    int i = 0;
    for (; name[i] && i < 39; i++)
        g_num[g_nnum].name[i] = (char)tolower((unsigned char)name[i]);
    g_num[g_nnum].name[i] = 0;
    g_num[g_nnum].known = 0;
    g_num[g_nnum++].nr = nr;
}

void desc_load(const char *calls, const char *numbers) {
    char buf[1024];
    g_nnum = g_line = 0;
    g_file = numbers;
    FILE *f = fopen(numbers, "r");
    if (!f)
        fail("cannot be read");
    while (fgets(buf, sizeof buf, f)) {
        char name[40];
        unsigned nr;
        g_line++;
        if (sscanf(buf, "#define SYS_%39s %u", name, &nr) == 2)
            add_number(name, nr);
    }
    fclose(f);
    add_number("fuzz", SYS_FUZZ);
    add_number("store", FUZZ_STORE);
    add_number("load", FUZZ_LOAD);
    g_file = calls;
    g_line = 0;
    if (!(f = fopen(calls, "r")))
        fail("cannot be read");
    while (fgets(buf, sizeof buf, f)) {
        g_line++;
        buf[strcspn(buf, "\n")] = 0;
        g_p = buf;
        blank();
        if (*g_p && *g_p != '#')
            line();
    }
    fclose(f);
}

int desc_check(void) {
    int bad = 0;
    for (int i = 0; i < g_nnum; i++)
        if (!g_num[i].known) {
            printf("[fuzz] no description: %s (%u)\n", g_num[i].name, g_num[i].nr);
            bad++;
        }
    for (int r = 0; r < g_nres; r++) {
        int made = 0;
        for (int i = 0; i < g_ndesc; i++) {
            made |= g_desc[i].gives == r;
            for (int k = 0; k < g_desc[i].nargs; k++)
                for (int j = 0; j < g_desc[i].arg[k]->nfield; j++)
                    made |= g_desc[i].arg[k]->field[j].gives == r;
        }
        if (!made) {
            printf("[fuzz] no call gives a \"%s\"\n", g_res[r]);
            bad++;
        }
    }
    return bad;
}

int desc_find(const char *name) {
    for (int i = 0; i < g_ndesc; i++)
        if (!strcmp(g_desc[i].name, name))
            return i;
    return -1;
}
