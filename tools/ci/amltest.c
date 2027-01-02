/* tools/ci/amltest.c -- DDR-1244 section 6: kernel/acpi/aml.c on the build machine.
 *   amltest run  <table.aml>... [-- <method path>]   load; call; print the result
 *   amltest fuzz <count> <seed> <table.aml>...       the last table with random changes */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "aml.h"

/* Their own status: 1 is a table with an error in it. */
const char *__asan_default_options(void) { return "exitcode=99:detect_leaks=0:allocator_may_return_null=1"; }
const char *__ubsan_default_options(void) { return "exitcode=99:print_stacktrace=1"; }

static uint8_t  g_ram[65536], g_ports[65536];
static uint64_t g_calls_os, g_skew;
static char    *g_top;
static int      g_quiet;
static long     g_blocks, g_deep;

void *aml_os_alloc(uint32_t n) { g_blocks++; return calloc(1, n); }
void  aml_os_free(void *p) { g_blocks--; free(p); }
static int bytes(uint8_t *at, unsigned n, uint64_t *v, int wr) {
    memcpy(wr ? (void *)at : (void *)v, wr ? (void *)v : (void *)at, n);
    return 0;
}
int aml_os_mem(uint64_t at, unsigned n, uint64_t *v, int wr) { return bytes(g_ram + at % 65528, n, v, wr); }
int aml_os_io(uint64_t at, unsigned n, uint64_t *v, int wr) { return bytes(g_ports + at % 65528, n, v, wr); }
int aml_os_pci(unsigned b, unsigned d, unsigned f, uint64_t at, unsigned n, uint64_t *v, int wr) {
    (void)b; (void)d; (void)f; (void)n;
    if (at > ~0ull - 8) printf("wrapped\n");
    if (!wr) *v = 0;
    return 0;
}
int aml_os_ec(uint64_t at, uint64_t *v, int wr) { return bytes(g_ram + at % 256, 1, v, wr); }
int aml_os_lock(int take) { (void)take; return 0; }
void aml_os_sleep(uint64_t ms) { g_skew += ms * 1000000; }
void aml_os_stall(uint64_t us) { (void)us; }
uint64_t aml_os_ns(void) { return ++g_calls_os * 1000 + g_skew; }
uint32_t aml_os_stack(void) {
    long used = g_top - (char *)__builtin_frame_address(0);
    if (used > g_deep) g_deep = used;
    return used > 60000 ? 0 : (uint32_t)(64000 - used);     /* the sanitizers' frames are larger */
}
void aml_os_say(const char *what, const struct aml_node *at, int err) {
    if (!g_quiet) printf("say: %s %.4s %d\n", what, at ? at->name : "-", err);
}

static uint8_t *slurp(const char *name, uint32_t *n) {
    FILE *f = fopen(name, "rb");
    if (!f) { perror(name); exit(2); }
    static uint8_t t[1 << 20];
    *n = (uint32_t)fread(t, 1, sizeof t, f);
    fclose(f);
    uint8_t *p = malloc(*n);
    memcpy(p, t, *n);
    return p;
}

static void show(struct aml_obj *o) {
    if (!o) { printf("none"); return; }
    switch (o->type) {
    case AML_INT: printf("%llX", (unsigned long long)o->i); break;
    case AML_STR: printf("\"%s\"", (char *)o->s.p); break;
    case AML_BUF: printf("<"); for (uint32_t i = 0; i < o->s.len; i++) printf("%s%02X", i ? " " : "", o->s.p[i]); printf(">"); break;
    case AML_PKG:
        printf("{");
        for (uint32_t i = 0; i < o->pkg.n; i++) {
            struct aml_obj *e = aml_at(o, i);
            printf(i ? ", " : "");
            show(e);
            aml_drop(e);
        }
        printf("}");
        break;
    default: printf("type %d", o->type);
    }
}

static struct aml_node *look(const char *path) {
    struct aml_node *n = aml_next(0);
    for (path++; *path && n; path += path[4] == '.' ? 5 : 4)
        n = aml_child(n, path);
    return n;
}

/* Every method without arguments, and every plain name. */
static void touch_all(void) {
    for (struct aml_node *n = aml_next(0); n; n = aml_next(n))
        if (n->obj && !(n->obj->type == AML_METHOD && n->obj->a)) {
            struct aml_obj *o = 0;
            if (!aml_call(n, 0, 0, &o)) {
                uint64_t v;
                (void)aml_int(o, &v);
            }
            aml_drop(o);
        }
}

int main(int argc, char **argv) {
    g_top = __builtin_frame_address(0);
    if (argc > 2 && (!strcmp(argv[1], "run") || !strcmp(argv[1], "one"))) {
        int i = 2, wide = 1;
        if (aml_init()) return 2;
        for (; i < argc && strcmp(argv[i], "--"); i++) {
            uint32_t n;
            uint8_t *t = slurp(argv[i], &n);
            if (n < 36) return 2;
            if (i == 2) wide = t[8] >= 2;           /* the first table decides */
            int r = aml_load(t + 36, n - 36, wide);
            printf("%s: load=%d nodes=%u errors=%u\n", argv[i], r, aml_nodes, aml_errors);
        }
        for (i++; i < argc; i++) {
            struct aml_obj *o = 0;
            int r = aml_call(look(argv[i]), 0, 0, &o);
            printf("%s = ", argv[i]);
            if (r) printf("error %d", r); else show(o);
            printf("\n");
            aml_drop(o);
        }
        if (argv[1][0] == 'o') return 0;            /* only what was asked for */
        touch_all();
        long before = g_blocks;
        touch_all();
        printf("blocks: %ld more, stack: %ld\n", g_blocks - before, g_deep);
        return 0;
    }
    if (argc < 5 || strcmp(argv[1], "fuzz")) return 2;
    unsigned long count = strtoul(argv[2], 0, 0), seed = strtoul(argv[3], 0, 0), bad = 0, whole = 0;
    uint32_t n[8];
    uint8_t *t[8];
    int tables = argc - 4;
    if (tables > 8) return 2;
    for (int i = 0; i < tables; i++) t[i] = slurp(argv[4 + i], &n[i]);
    g_quiet = 1;
    for (unsigned long k = 0; k < count; k++) {         /* a process each: names stay for ever */
        int st;
        pid_t p = fork();
        if (!p) {
            unsigned long long x = (seed + k) * 0x9E3779B97F4A7C15ull + 1;
            uint8_t *m = t[tables - 1];
            uint32_t len = n[tables - 1] - 36;
            alarm(20);
            for (unsigned c = 0; c <= k % 6; c++) {
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                uint8_t *b = m + 36 + (x >> 8) % len;
                *b = k % 3 ? (uint8_t)(x >> 48) : (uint8_t)(*b ^ 1u << (x >> 48) % 8);
            }
            if (k % 5 == 4) {                           /* cut off, in memory of just that size */
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                n[tables - 1] = 36 + (uint32_t)((x >> 8) % len);
                uint8_t *cut = malloc(n[tables - 1]);
                memcpy(cut, m, n[tables - 1]);
                t[tables - 1] = cut;
            }
            if (aml_init()) _exit(2);
            int r = 0;
            for (int i = 0; i < tables; i++) r |= aml_load(t[i] + 36, n[i] - 36, (int)(k & 1));
            r |= aml_errors != 0;
            touch_all();
            long after = g_blocks;
            touch_all();
            touch_all();
            if (g_blocks > after + 200) _exit(3);       /* it grows */
            exit(r ? 1 : 0);
        }
        waitpid(p, &st, 0);
        whole += WIFEXITED(st) && !WEXITSTATUS(st);
        if (!WIFEXITED(st) || WEXITSTATUS(st) > 1) {
            printf("change %lu: %s %d\n", seed + k, WIFEXITED(st) ? "exit" : "signal",
                   WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
            bad++;
        }
    }
    printf("fuzz: %lu changes, %lu loaded without an error, %lu bad\n", count, whole, bad);
    return bad != 0;
}
