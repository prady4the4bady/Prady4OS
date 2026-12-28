/* user/qsim.c -- DDR-1257 (C7.3, K4): quantum circuits, on a simulator.
 *
 *     run /QSIM.ELF <file> [shots [seed]]       the simulator
 *     run /QSIM.ELF -d hw <file>                a quantum processor: there is none
 *
 * Reads a part of OpenQASM 2.0 (below), computes the state of all qubits on this
 * processor and prints what a measurement would give. n qubits take 2^n complex
 * numbers and each gate goes over all of them, so this is slower than any classical
 * way to the same answer and is no substitute for one. It is there to write and
 * check circuits. The interface for real devices is struct qdev; none is behind it.
 */
#include <stdio.h>
#include <string.h>

#define MAX_Q     16                           /* 1 MiB of state */
#define MAX_OPS   4096
#define MAX_FILE  65536
#define PI        3.14159265358979323846
#define SHOW      16                           /* so many outcomes are printed */

#ifdef QSIM_HOST                               /* smoke-qsim's part on the host, with sanitizers */
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
static long nsi(long n, long a, long b, long c, long d, long e, long f) {
    (void)d; (void)e; (void)f;
    if (n == 12) return (long)mmap(0, (size_t)b, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return n == 7 ? open((const char *)a, O_RDONLY) : read((int)a, (void *)b, (size_t)c);
}
#else
static inline long nsi(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
#endif

enum { G_1, G_CX, G_CZ, G_SWAP, G_CCX };
struct cplx { double re, im; };
struct op { int kind, a, b, c; struct cplx m[4]; };       /* G_1: the 2x2 matrix, by rows */
struct circuit {
    int nq, nc, nops;
    int from[MAX_Q];                           /* classical bit <- qubit, or -1 */
    struct op op[MAX_OPS];
};
struct qdev {
    const char *name;
    /* The probability of each value of the classical bits, 2^nc of them; 0 or an error. */
    const char *(*run)(const struct circuit *, double *p);
};

static struct circuit g_c;
static char g_src[MAX_FILE + 1];

/* ---- sine and cosine: the C library here has none -------------------------------- */
static void sincos_(double x, double *s, double *c) {
    double k = x / (2 * PI);
    x -= 2 * PI * (double)(long)(k + (k < 0 ? -0.5 : 0.5));            /* now -pi to pi */
    double x2 = x * x, t = 1, sum = 1;
    for (int i = 2; i < 30; i += 2) { t *= -x2 / ((i - 1) * i); sum += t; }
    *c = sum;
    t = sum = x;
    for (int i = 3; i < 31; i += 2) { t *= -x2 / ((i - 1) * i); sum += t; }
    *s = sum;
}

/* ---- the simulator ----------------------------------------------------------------- */
static struct cplx *g_v;

static struct cplx mul(struct cplx a, struct cplx b) {
    return (struct cplx){ a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re };
}

static void apply(const struct op *o, long n) {
    long a = 1l << o->a, b = 1l << o->b, c = 1l << o->c;
    for (long i = 0; i < n; i++) {
        struct cplx x = g_v[i];
        switch (o->kind) {
        case G_1:
            if (i & a) break;
            struct cplx y = g_v[i | a], p = mul(o->m[0], x), q = mul(o->m[1], y), r = mul(o->m[2], x), s = mul(o->m[3], y);
            g_v[i] = (struct cplx){ p.re + q.re, p.im + q.im };
            g_v[i | a] = (struct cplx){ r.re + s.re, r.im + s.im };
            break;
        case G_CZ:
            if ((i & a) && (i & b)) g_v[i] = (struct cplx){ -x.re, -x.im };
            break;
        case G_CX:                             /* a controls b */
            if ((i & a) && !(i & b)) { g_v[i] = g_v[i | b]; g_v[i | b] = x; }
            break;
        case G_CCX:                            /* a and b control c */
            if ((i & a) && (i & b) && !(i & c)) { g_v[i] = g_v[i | c]; g_v[i | c] = x; }
            break;
        case G_SWAP:
            if ((i & a) && !(i & b)) { long j = (i ^ a) | b; g_v[i] = g_v[j]; g_v[j] = x; }
            break;
        }
    }
}

static const char *sim_run(const struct circuit *c, double *p) {
    long n = 1l << c->nq;
    double norm = 0;
    g_v = (struct cplx *)nsi(12 /* SYS_MMAP */, 0, n * (long)sizeof *g_v, 3, 0x22, -1, 0);
    if ((long)g_v < 0 && (long)g_v > -4096) return "there is not enough memory";
    for (long i = 0; i < n; i++) g_v[i] = (struct cplx){ i == 0, 0 };
    for (int i = 0; i < c->nops; i++) apply(&c->op[i], n);
    for (long i = 0; i < 1l << c->nc; i++) p[i] = 0;
    for (long i = 0; i < n; i++) {
        double w = g_v[i].re * g_v[i].re + g_v[i].im * g_v[i].im;
        long k = 0;
        for (int j = 0; j < c->nc; j++)
            if (c->from[j] >= 0 && (i >> c->from[j] & 1)) k |= 1l << j;
        p[k] += w;
        norm += w;
    }
    return norm > 0.999999 && norm < 1.000001 ? 0 : "the state is no longer of length 1";
}

static const char *hw_run(const struct circuit *c, double *p) {
    (void)c; (void)p;
    return "there is no quantum processor, and no driver for one";
}

static const struct qdev g_dev[] = { { "sim", sim_run }, { "hw", hw_run } };

/* ---- OpenQASM 2.0: one qreg, one creg, the gates below, measure, barrier ------------ */
static const char *g_p, *g_err;
static int g_line = 1;

static int no(const char *why) { if (!g_err) g_err = why; return 0; }

static void space(void) {
    for (;; g_p++) {
        if (g_p[0] == '/' && g_p[1] == '/') while (*g_p && *g_p != '\n') g_p++;
        if (*g_p == '\n') g_line++;
        else if (*g_p != ' ' && *g_p != '\t' && *g_p != '\r') return;
    }
}

static int eat(const char *s) {
    size_t n = strlen(s);
    space();
    if (strncmp(g_p, s, n)) return 0;
    g_p += n;
    return 1;
}
static int must(const char *s, const char *why) { return eat(s) || no(why); }

static int word(char w[16]) {
    int n = 0;
    space();
    while (((*g_p >= 'a' && *g_p <= 'z') || (*g_p >= 'A' && *g_p <= 'Z') || *g_p == '_' ||
            (n && *g_p >= '0' && *g_p <= '9')) && n < 15) w[n++] = *g_p++;
    w[n] = 0;
    return n;
}

static int number(int *v) {
    space();
    if (*g_p < '0' || *g_p > '9') return no("a number is missing");
    for (*v = 0; *g_p >= '0' && *g_p <= '9'; g_p++)
        if (*v < 100000) *v = *v * 10 + *g_p - '0';
    return 1;
}

static char g_qname[16], g_cname[16];

/* q[3]; or, where `all` is given, q alone (then -1). */
static int bit(const char *name, int n, int *v, int all) {
    char w[16];
    if (!word(w) || !name[0] || strcmp(w, name)) return no("this register does not exist");
    if (!eat("[")) { *v = -1; return all || no("an index is missing"); }
    if (!number(v) || !must("]", "] is missing")) return 0;
    return *v < n || no("the index is too large");
}

/* [-] factor { * or / factor }, a factor is a number or pi. */
static int angle(double *v) {
    int neg = 0;
    char w[16], div = 0;
    while (eat("-")) neg = !neg;
    for (*v = 1;; ) {
        double f = 0, d = 1;
        space();
        if (word(w)) {
            if (strcmp(w, "pi")) return no("an angle may have numbers, pi, * and /");
            f = PI;
        } else {
            if ((*g_p < '0' || *g_p > '9') && *g_p != '.') return no("an angle may have numbers, pi, * and /");
            for (; *g_p >= '0' && *g_p <= '9'; g_p++) f = f * 10 + (*g_p - '0');
            if (*g_p == '.')
                for (g_p++; *g_p >= '0' && *g_p <= '9'; g_p++) f += (*g_p - '0') * (d /= 10);
        }
        if (div == '/' && f == 0) return no("a division by 0");
        *v = div == '/' ? *v / f : *v * f;
        if (eat("*")) div = '*';
        else if (eat("/")) div = '/';
        else break;
    }
    if (neg) *v = -*v;
    return 1;
}

static const struct { const char *name; int kind, qubits, angle; } g_gate[] = {
    { "id", G_1, 1, 0 }, { "h", G_1, 1, 0 }, { "x", G_1, 1, 0 }, { "y", G_1, 1, 0 }, { "z", G_1, 1, 0 },
    { "s", G_1, 1, 0 }, { "sdg", G_1, 1, 0 }, { "t", G_1, 1, 0 }, { "tdg", G_1, 1, 0 },
    { "rx", G_1, 1, 1 }, { "ry", G_1, 1, 1 }, { "rz", G_1, 1, 1 }, { "u1", G_1, 1, 1 },
    { "cx", G_CX, 2, 0 }, { "cz", G_CZ, 2, 0 }, { "swap", G_SWAP, 2, 0 }, { "ccx", G_CCX, 3, 0 },
};

static void matrix(const char *g, double t, struct cplx m[4]) {
    const double r = 0.70710678118654752440;
    double s, c;
    memset(m, 0, 4 * sizeof *m);
    if (!strcmp(g, "h")) { m[0].re = m[1].re = m[2].re = r; m[3].re = -r; return; }
    if (!strcmp(g, "x")) { m[1].re = m[2].re = 1; return; }
    if (!strcmp(g, "y")) { m[1].im = -1; m[2].im = 1; return; }
    if (g[0] == 'r') {
        sincos_(t / 2, &s, &c);
        m[0].re = m[3].re = c;
        if (g[1] == 'x') m[1].im = m[2].im = -s;
        if (g[1] == 'y') { m[1].re = -s; m[2].re = s; }
        if (g[1] == 'z') { m[0].im = -s; m[3].im = s; }
        return;
    }
    /* A phase for the 1. */
    if (g[0] != 'u') t = !strcmp(g, "z") ? PI : g[0] == 's' ? PI / 2 : g[0] == 't' ? PI / 4 : 0;
    if (g[1] == 'd') t = -t;
    sincos_(g[0] == 'i' ? 0 : t, &s, &c);
    m[0].re = 1;
    m[3] = (struct cplx){ c, s };
}

static int gate(const char *w, unsigned done) {
    struct circuit *c = &g_c;
    int g = 0, q[3] = { 0, 0, 0 }, n = (int)(sizeof g_gate / sizeof g_gate[0]);
    double t = 0;
    while (g < n && strcmp(g_gate[g].name, w)) g++;
    if (g == n) return no("this gate is not known");
    if (g_gate[g].angle && (!must("(", "( is missing") || !angle(&t) || !must(")", ") is missing"))) return 0;
    for (int i = 0; i < g_gate[g].qubits; i++) {
        if (i && !must(",", ", is missing")) return 0;
        if (!bit(g_qname, c->nq, &q[i], g_gate[g].qubits == 1)) return 0;
        for (int k = 0; k < i; k++) if (q[k] == q[i]) return no("the same qubit twice");
        if (q[i] < 0 ? done != 0 : done >> q[i] & 1) return no("a gate after the measurement");
    }
    int last = q[0] < 0 ? c->nq : q[0] + 1;
    for (int a = q[0] < 0 ? 0 : q[0]; a < last; a++) {     /* h q; is h for each */
        if (c->nops == MAX_OPS) return no("there are too many gates");
        struct op *o = &c->op[c->nops++];
        *o = (struct op){ .kind = g_gate[g].kind, .a = a, .b = q[1], .c = q[2] };
        if (o->kind == G_1) matrix(w, t, o->m);
    }
    return 1;
}

static int parse(void) {
    struct circuit *c = &g_c;
    char w[16];
    unsigned done = 0;                                     /* measured qubits */
    if (!must("OPENQASM", "the first line has to be OPENQASM 2.0;") || !must("2.0", "only OpenQASM 2.0") ||
        !must(";", "; is missing")) return 0;
    for (int i = 0; i < MAX_Q; i++) c->from[i] = -1;
    while (space(), *g_p) {
        if (!word(w)) return no("a statement is missing");
        if (!strcmp(w, "include")) {                       /* its gates are known here */
            if (!must("\"qelib1.inc\"", "only qelib1.inc can be included")) return 0;
        } else if (!strcmp(w, "qreg") || !strcmp(w, "creg")) {
            int q = w[0] == 'q', *n = q ? &c->nq : &c->nc;
            char *name = q ? g_qname : g_cname;
            if (*n) return no("only one register of each kind");
            if (!word(name)) return no("a name is missing");
            if (!must("[", "[ is missing") || !number(n) || !must("]", "] is missing")) return 0;
            if (*n < 1 || *n > MAX_Q) return no("a register may have 1 to 16");
        } else if (!strcmp(w, "barrier")) {
            while (*g_p && *g_p != ';') { if (*g_p == '\n') g_line++; g_p++; }
        } else if (!strcmp(w, "measure")) {
            int q, b;
            if (!bit(g_qname, c->nq, &q, 1) || !must("->", "-> is missing") || !bit(g_cname, c->nc, &b, 1)) return 0;
            if ((q < 0) != (b < 0) || (q < 0 && c->nq != c->nc)) return no("the two sides are not equally large");
            for (int i = q < 0 ? 0 : q; i < (q < 0 ? c->nq : q + 1); i++) {
                c->from[b < 0 ? i : b] = i;
                done |= 1u << i;
            }
        } else if (!gate(w, done)) {
            return 0;
        }
        if (!must(";", "; is missing")) return 0;
    }
    if (!c->nq) return no("there are no qubits");
    if (!done) return no("nothing is measured");
    return 1;
}

/* ---- output ------------------------------------------------------------------------- */
static unsigned long g_seed = 1;
static double chance(void) {                               /* xorshift64*, 0 to 1 */
    g_seed ^= g_seed >> 12; g_seed ^= g_seed << 25; g_seed ^= g_seed >> 27;
    return (double)(g_seed * 0x2545f4914f6cdd1dul >> 11) / 9007199254740992.0;
}

static int decimal(const char *s, unsigned long *v) {
    for (*v = 0; *s >= '0' && *s <= '9' && *v < 100000000; s++) *v = *v * 10 + (unsigned long)(*s - '0');
    return !*s;
}

int main(int argc, char **argv) {
    static double p[1 << MAX_Q];
    static unsigned hit[1 << MAX_Q];
    const struct qdev *dev = g_dev;
    unsigned long shots = 0;
    int a = 1, n = 0;
    if (argc > 2 && !strcmp(argv[1], "-d")) {
        for (dev = 0, a = 0; a < 2; a++) if (!strcmp(argv[2], g_dev[a].name)) dev = &g_dev[a];
        a = 3;
    }
    if (!dev || argc <= a || (argc > a + 1 && (!decimal(argv[a + 1], &shots) || shots > 1000000)) ||
        (argc > a + 2 && (!decimal(argv[a + 2], &g_seed) || !g_seed))) {
        printf("usage: QSIM.ELF [-d sim|hw] <file> [shots [seed]]\n");
        return 2;
    }
    long fd = nsi(7 /* SYS_OPEN */, (long)argv[a], 0, 0, 0, 0, 0), got;
    while (fd >= 0 && n < MAX_FILE && (got = nsi(5 /* SYS_READ */, fd, (long)g_src + n, MAX_FILE - n, 0, 0, 0)) > 0) n += (int)got;
    if (fd < 0 || n == MAX_FILE) {
        printf("qsim: %s: %s\n", argv[a], fd < 0 ? "cannot be read" : "is too large");
        return 1;
    }
    g_p = g_src;
    if (!parse()) {
        printf("qsim: line %d: %s\n", g_line, g_err);
        return 1;
    }
    const char *why = dev->run(&g_c, p);
    if (why) {
        printf("qsim: %s: %s\n", dev->name, why);
        return 1;
    }
    printf("qsim: %s, qubits %d, gates %d, simulated on this processor\n", dev->name, g_c.nq, g_c.nops);
    long k = 1l << g_c.nc;
    for (unsigned long i = 0; i < shots; i++) {
        double x = chance();
        long j = 0;
        while (j < k - 1 && (x -= p[j]) >= 0) j++;
        hit[j]++;
    }
    for (int s = 0; s < SHOW; s++) {                       /* the likeliest first */
        long best = 0;
        for (long i = 1; i < k; i++) if (p[i] > p[best] + 1e-9) best = i;
        long v = (long)(p[best] * 1e5 + 0.5);
        if (v < 1) break;
        char bits[MAX_Q + 1];
        for (int b = 0; b < g_c.nc; b++) bits[g_c.nc - 1 - b] = best >> b & 1 ? '1' : '0';
        bits[g_c.nc] = 0;
        printf("qsim: %s %ld.%05ld", bits, v / 100000, v % 100000);
        if (shots) printf(" %u of %lu", hit[best], shots);
        printf("\n");
        p[best] = 0;
    }
    return 0;
}
