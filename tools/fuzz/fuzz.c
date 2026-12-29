/* tools/fuzz/fuzz.c -- the search for programs that reach new code, and for those that break something
 * (DDR-1264 3.4 to 3.6).
 *
 *   fuzz check <syscall.h> <calls.txt>            is every call described?
 *   fuzz gate  <options>                          the arms of smoke-fuzz
 *   fuzz run   <options> <seconds> [programs.txt]  search; keeps go to <work>/kept-<pid>.txt
 *   fuzz play  <options> <programs.txt>           run what is in the file, print what happened
 *   fuzz thin  <options> <n> <programs.txt>       at most n of them that reach the most, to standard output */
#define _GNU_SOURCE
#include <dirent.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "engine.h"

#define MS     300                                         /* a program may take so long */
#define HIST   8
#define ROUNDS 32                                          /* for the pages: so often */
#define PAIRS  (1u << 22)

enum { F_NONE, F_LOG, F_DEAD, F_STUCK, F_PAGES };
static const char *const g_type[] = { "nothing", "a line in the log", "no answer", "a child cannot be killed",
                                      "pages are not given back" };
struct finding { int type, known; char what[200]; struct prog p; };

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;   /* all of this block */
static struct prog **g_kept, **g_todo;
static int g_nkept, g_ntodo;
static u64 *g_pair;
static u32 *g_block, g_npairs, g_nblocks;
static struct finding g_found;
static FILE *g_keepfile;
static long g_ran, g_limit;                                /* programs; stop after so many, 0: never */

static pthread_rwlock_t g_alone;                           /* written while one program has the machine */
static struct prog g_hist[FUZZ_SLOTS][HIST];
static int g_nhist[FUZZ_SLOTS], g_door, g_count_pages = 1;
static u64 g_seed;

static void *xalloc(void *old, size_t n) {
    void *p = realloc(old, n);
    if (!p) {
        perror("realloc");
        exit(2);
    }
    return p;
}
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void push(struct prog ***list, int *n, const struct prog *p) {
    if (*n % 256 == 0)
        *list = xalloc(*list, sizeof **list * (size_t)(*n + 256));
    (*list)[*n] = xalloc(0, sizeof *p);
    *(*list)[(*n)++] = *p;
}

/* --- coverage ------------------------------------------------------------- */
static int add_block(u32 b) {
    u32 h = b * 0x9E3779B1u >> 14;
    for (; g_block[h]; h = (h + 1) & 0x3ffff)
        if (g_block[h] == b)
            return 0;
    g_block[h] = b;
    g_nblocks++;
    return 1;
}
static int has_block(u32 b) {
    u32 h = b * 0x9E3779B1u >> 14;
    while (g_block[h] && g_block[h] != b)
        h = (h + 1) & 0x3ffff;
    return g_block[h] == b;
}
static int add_pair(u64 e) {
    u32 h = (u32)(e * 0x9E3779B97F4A7C15ull >> 42);
    for (; g_pair[h]; h = (h + 1) & (PAIRS - 1))
        if (g_pair[h] == e)
            return 0;
    if (g_npairs > PAIRS / 2) {
        fprintf(stderr, "too many pairs\n");
        exit(2);
    }
    g_pair[h] = e;
    g_npairs++;
    add_block((u32)(e >> 32));
    return 1;
}
/* The pairs that are new, sorted, into *out. */
static int news(const struct result *r, u64 *out) {
    int n = 0;
    pthread_mutex_lock(&g_lk);
    for (u32 i = 0; i < r->n; i++)
        if (add_pair(r->edge[i]))
            out[n++] = r->edge[i];
    pthread_mutex_unlock(&g_lk);
    return n;
}
static int by_value(const void *a, const void *b) {
    u64 x = *(const u64 *)a, y = *(const u64 *)b;
    return (x > y) - (x < y);
}
/* How many of want[] did this run reach? With `keep` the others leave the list. */
static int reached(struct result *r, u64 *want, int n, int keep) {
    int got = 0;
    qsort(r->edge, r->n, sizeof *r->edge, by_value);
    for (int i = 0; i < n; i++)
        if (bsearch(&want[i], r->edge, r->n, sizeof *r->edge, by_value)) {
            if (keep)
                want[got] = want[i];
            got++;
        }
    return got;
}

/* --- running -------------------------------------------------------------- */
static void found(int type, const char *what, const struct prog *p) {
    pthread_mutex_lock(&g_lk);
    if (!g_found.type) {
        g_found.type = type;
        g_found.known = p != 0;
        snprintf(g_found.what, sizeof g_found.what, "%s", what);
        if (p)
            g_found.p = *p;
    }
    g_halt = 1;
    pthread_mutex_unlock(&g_lk);
}
static void at_call(char *to, size_t size, const struct prog *p, const struct result *r) {
    snprintf(to, size, "in %s", r->r.at < (u32)p->n ? g_desc[p->c[r->r.at].d].name : "no call");
}

/* 1: *r is what it did; 0: stop. */
static int run(int slot, const struct prog *p, struct result *r) {
    char what[100];
    pthread_rwlock_rdlock(&g_alone);
    g_hist[slot][g_nhist[slot]++ % HIST] = *p;
    int bad = g_halt ? 2 : machine_run(slot, p, 1, MS, r);
    pthread_rwlock_unlock(&g_alone);
    __atomic_add_fetch(&g_ran, 1, __ATOMIC_RELAXED);
    if (bad == 1)
        found(F_DEAD, g_type[F_DEAD], 0);
    if (bad)
        return 0;
    if (r->r.stuck) {
        at_call(what, sizeof what, p, r);
        found(F_STUCK, what, p);
        return 0;
    }
    for (int i = 0; i < p->n && i < (int)r->r.at; i++)
        if (!strcmp(g_desc[p->c[i].d].name, "fuzz$door") && r->r.ret[i] == 0)
            g_door = 1;
    return 1;
}

/* Does it leave the machine with fewer free pages every time? Alone on it. The first runs do not count, they fill
 * caches. One ended process whose memory is not back yet is about 30 pages, so the last answer needs many runs. */
static int keeps_pages(int slot, const struct prog *p, struct result *r) {
    static const struct { int times; long lost; } step[] = { { ROUNDS, -1000000 }, { ROUNDS, 1 }, { 4 * ROUNDS, 2 * ROUNDS } };
    int yes = 1;
    pthread_rwlock_wrlock(&g_alone);
    for (int i = 0; i < 3 && yes; i++)
        yes = !g_halt && machine_run(slot, p, step[i].times, MS, r) == 0 && !r->r.slow &&
              (long)(r->r.pages[0] - r->r.pages[1]) >= step[i].lost;
    pthread_rwlock_unlock(&g_alone);
    return yes;
}

/* p reached want[]: is that so every time, and which calls does it need for it? 1: kept, 2: kept, but it
 * runs until its time is over. */
static int keep(int slot, struct prog *p, u64 *want, int n, struct result *r) {
    int slow = 0;
    for (int i = 0; i < 3 && n; i++) {
        if (!run(slot, p, r))
            return 0;
        slow |= r->r.slow != 0;
        n = reached(r, want, n, 1);
    }
    if (!n)
        return 0;
    for (int i = p->n - 1; i >= 0 && p->n > 1; i--) {
        struct prog q = *p;
        prog_cut(&q, i);
        if (!run(slot, &q, r))
            return 0;
        if (reached(r, want, n, 0) == n)
            *p = q;
    }
    if (g_count_pages && !slow && keeps_pages(slot, p, r)) {
        found(F_PAGES, g_type[F_PAGES], p);
        return 0;
    }
    pthread_mutex_lock(&g_lk);
    push(&g_kept, &g_nkept, p);
    if (g_keepfile) {
        prog_print(g_keepfile, p);
        fflush(g_keepfile);
    }
    pthread_mutex_unlock(&g_lk);
    return 1 + slow;
}

static void next(struct prog *p) {
    struct prog *q = 0;
    pthread_mutex_lock(&g_lk);
    if (g_ntodo) {
        q = g_todo[--g_ntodo];
        *p = *q;
        free(q);
        pthread_mutex_unlock(&g_lk);
        return;
    }
    if (!g_nkept || !below(20)) {
        prog_make(p);
    } else {
        int late = below(2) ? g_nkept : below(2) ? 64 : 8; /* new ones more often */
        if (late > g_nkept)
            late = g_nkept;
        *p = *g_kept[g_nkept - 1 - (int)below((u32)late)];
        q = g_kept[below((u32)g_nkept)];
    }
    pthread_mutex_unlock(&g_lk);                           /* what is kept never changes */
    if (q)
        prog_change(p, q);
}

static void *worker(void *arg) {
    int slot = (int)(intptr_t)arg, n, warm = 0, how;
    struct prog p, fresh;
    struct result *r = xalloc(0, sizeof *r);
    u64 *want = xalloc(0, sizeof r->edge);
    prog_seed(g_seed + (u64)slot * 1000003 + (u64)g_ran * 17);
    while (!g_halt && (!g_limit || g_ran < g_limit)) {
        if (warm) {
            warm--;
            p = fresh;
            prog_change(&p, 0);
        } else {
            next(&p);
        }
        if (run(slot, &p, r) && (n = news(r, want)) && (how = keep(slot, &p, want, n, r))) {
            fresh = p;
            warm = how == 1 ? 50 : 5;                      /* what is right behind it? */
        }
    }
    free(want);
    free(r);
    return 0;
}

static void say(double t0) {
    printf("[fuzz] %6.0f s, %ld programs, %d kept, %u pairs, %u blocks\n", now() - t0, g_ran, g_nkept, g_npairs, g_nblocks);
    fflush(stdout);
}

/* All executors on a fresh machine until something is found, the time is over, or `g_limit`. */
static void session(double seconds, double t0) {
    pthread_t t[FUZZ_SLOTS];
    char what[200];
    memset(&g_found, 0, sizeof g_found);
    memset(g_nhist, 0, sizeof g_nhist);
    if (machine_start()) {
        printf("[fuzz] the machine does not start\n");
        machine_log(stdout, 30);
        exit(1);
    }
    g_halt = 0;
    for (long i = 0; i < (long)FUZZ_SLOTS; i++)
        pthread_create(&t[i], 0, worker, (void *)(intptr_t)i);
    double end = now() + seconds, tell = now() + 60;
    while (!g_halt && now() < end && (!g_limit || g_ran < g_limit)) {
        usleep(50000);
        if (machine_bad(what, sizeof what))
            found(F_LOG, what, 0);
        if (now() > tell) {
            say(t0);
            tell += 60;
        }
    }
    g_halt = 1;
    for (int i = 0; i < (int)FUZZ_SLOTS; i++)
        pthread_join(t[i], 0);
    if (!g_found.type && machine_bad(what, sizeof what))
        found(F_LOG, what, 0);
    else if (g_found.type == F_DEAD && machine_bad(what, sizeof what)) {   /* the log knows why */
        g_found.type = F_LOG;
        snprintf(g_found.what, sizeof g_found.what, "%s", what);
    }
    g_halt = 0;
}

/* --- a finding again, alone, and as short as it can be ------------------- */
static int g_dirty = 1;                                    /* the machine has seen a finding, or is not there */

static int judge(const struct prog *p, char *what, size_t size, struct result *r) {
    if (g_dirty && machine_start()) {
        printf("[fuzz] the machine does not start\n");
        exit(1);
    }
    g_dirty = 0;
    int bad = machine_run(0, p, 1, MS, r), type = F_NONE;
    if (machine_bad(what, (int)size)) {
        type = F_LOG;
    } else if (bad) {
        type = F_DEAD;
        snprintf(what, size, "%s", g_type[type]);
    } else if (r->r.stuck) {
        type = F_STUCK;
        at_call(what, size, p, r);
    }
    g_dirty = type != F_NONE;
    return type;
}
static int same(const struct prog *p, const struct finding *f, struct result *r) {
    char what[200];
    if (f->type == F_PAGES) {
        if (g_dirty && machine_start())
            exit(1);
        g_dirty = 0;
        return keeps_pages(0, p, r);
    }
    return judge(p, what, sizeof what, r) == f->type && !strcmp(what, f->what);
}

static void *again(void *arg) {
    int slot = (int)(intptr_t)arg;
    struct result *r = xalloc(0, sizeof *r);
    for (int i = 0; i < 20 * HIST && !g_halt; i++)
        if (i % HIST < g_nhist[slot] && machine_run(slot, &g_hist[slot][i % HIST], 1, MS, r))
            g_halt = 1;
    free(r);
    return 0;
}

/* 2: f->p does it alone; 1: only all together; 0: not again. */
static int repeat(struct finding *f, struct result *r) {
    char what[200];
    g_dirty = 1;
    if (f->known)
        return same(&f->p, f, r) ? 2 : 0;
    g_patience = 8000;                                     /* 32 programs, and shorten() has more */
    for (int back = 1; back <= HIST; back++)
        for (int s = 0; s < (int)FUZZ_SLOTS; s++) {
            if (g_nhist[s] < back)
                continue;
            f->p = g_hist[s][(g_nhist[s] - back) % HIST];
            if (same(&f->p, f, r))
                return 2;
        }
    pthread_t t[FUZZ_SLOTS];
    if (machine_start())
        exit(1);
    for (long i = 0; i < (long)FUZZ_SLOTS; i++)
        pthread_create(&t[i], 0, again, (void *)(intptr_t)i);
    for (int i = 0; i < (int)FUZZ_SLOTS; i++)
        pthread_join(t[i], 0);
    g_halt = 0;
    g_dirty = 1;
    return machine_bad(what, sizeof what) && !strcmp(what, f->what);
}
static void shorten(struct finding *f, struct result *r) {
    struct prog whole = f->p;
    for (int i = f->p.n - 1; i >= 0 && f->p.n > 1; i--) {
        struct prog q = f->p;
        prog_cut(&q, i);
        if (same(&q, f, r))
            f->p = q;
    }
    g_patience = 30000;
    if (f->type == F_DEAD && !same(&f->p, f, r))           /* only slow, not dead */
        f->p = whole;
}

static void name_of(char *to, size_t size, const char *what) {
    u32 h = 2166136261u;
    for (const char *s = what; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    snprintf(to, size, "%s/finding-%08x.txt", g_cfg.work, h);
}

static void chase(struct finding *f) {
    char name[600];
    struct stat st;
    name_of(name, sizeof name, f->what);
    if (!stat(name, &st)) {
        printf("[fuzz] seen before: %s\n", f->what);
        return;
    }
    FILE *out = fopen(name, "w");
    if (!out) {
        perror(name);
        exit(2);
    }
    fprintf(out, "# %s: %s\n#\n# the log then:\n", g_type[f->type], f->what);
    machine_log(out, 60);
    fflush(out);
    struct result *r = xalloc(0, sizeof *r);
    int how = repeat(f, r);
    if (how == 2)
        shorten(f, r);
    g_patience = 30000;
    fprintf(out, "\n# %s\n", how == 2 ? "this program does it, on a fresh machine:"
                             : how ? "only when all of these run together:" : "it did not come again; the last programs were:");
    if (how == 2) {
        prog_print(out, &f->p);
    } else {
        for (int s = 0; s < (int)FUZZ_SLOTS; s++)
            for (int i = 0; i < HIST && i < g_nhist[s]; i++)
                prog_print(out, &g_hist[s][i]);
    }
    fclose(out);
    free(r);
    printf("[fuzz] FOUND %s: %s, %s, %s\n", g_type[f->type], f->what, how == 2 ? "repeated" : how ? "together" : "once", name);
}

/* --- the commands --------------------------------------------------------- */
static int load(const char *file, struct prog ***list, int *n) {
    struct prog p;
    int was = *n;
    FILE *f = fopen(file, "r");
    if (!f) {
        perror(file);
        exit(2);
    }
    while (prog_read(f, &p))
        push(list, n, &p);
    fclose(f);
    return *n - was;
}

/* What the other engines in this directory have kept since the last time. */
static void share(void) {
    static struct { char name[64]; long at; } seen[32];
    static int nseen;
    char own[64], path[900];
    DIR *d = opendir(g_cfg.work);
    if (!d)
        return;
    snprintf(own, sizeof own, "kept-%d.txt", (int)getpid());
    for (struct dirent *e; (e = readdir(d));) {
        if (strncmp(e->d_name, "kept-", 5) || !strcmp(e->d_name, own) || strlen(e->d_name) >= sizeof own)
            continue;
        int i = 0;
        while (i < nseen && strcmp(seen[i].name, e->d_name))
            i++;
        if (i == 32)
            continue;
        if (i == nseen)
            strcpy(seen[nseen++].name, e->d_name);
        snprintf(path, sizeof path, "%s/%s", g_cfg.work, e->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        struct prog p;
        fseek(f, seen[i].at, SEEK_SET);
        while (prog_read(f, &p)) {
            push(&g_todo, &g_ntodo, &p);
            seen[i].at = ftell(f);
        }
        fclose(f);
    }
    closedir(d);
}

static int cmd_run(double seconds, const char *file) {
    char name[600];
    double t0 = now();
    if (file)
        printf("[fuzz] %d programs to start with\n", load(file, &g_todo, &g_ntodo));
    snprintf(name, sizeof name, "%s/kept-%d.txt", g_cfg.work, (int)getpid());
    g_keepfile = fopen(name, "w");
    while (now() < t0 + seconds) {
        share();
        double left = t0 + seconds - now();
        session(left < 900 ? left : 900, t0);              /* now and then a fresh machine */
        say(t0);
        if (g_found.type)
            chase(&g_found);
    }
    return 0;
}

static int cmd_play(const char *file) {
    struct prog **list = 0;
    int n = 0, bad = 0;
    char what[200];
    struct result *r = xalloc(0, sizeof *r);
    u64 *want = xalloc(0, sizeof r->edge);
    load(file, &list, &n);
    for (int i = 0; i < n; i++) {
        prog_print(stdout, list[i]);
        int t = judge(list[i], what, sizeof what, r);
        printf("# %s%s%s; status %d, %u pairs, %d new, %u lost; returned:", g_type[t], t ? ": " : "", t ? what : "",
               r->r.status, r->n, news(r, want), r->lost);
        for (u32 k = 0; k < r->r.at && k < FUZZ_CALLS; k++)
            printf(" %ld", (long)r->r.ret[k]);
        printf("\n\n");
        bad += t != 0;
        fflush(stdout);
    }
    printf("[fuzz] %d programs, %d findings, %u pairs, %u blocks\n", n, bad, g_npairs, g_nblocks);
    return bad != 0;
}

/* Blocks that a program reaches in both of two rounds; then the one with the most new ones, again and again. */
static int cmd_thin(int most, const char *file) {
    struct prog **list = 0;
    int n = 0, taken = 0;
    char what[200];
    struct result *r = xalloc(0, sizeof *r);
    load(file, &list, &n);
    u32 **have = xalloc(0, sizeof *have * (size_t)(n + 1));
    int *nhave = xalloc(0, sizeof *nhave * (size_t)(n + 1));
    for (int round = 0; round < 2; round++)
        for (int i = 0; i < n; i++) {
            if (!round) {
                have[i] = xalloc(0, sizeof **have * FUZZ_EDGES);
                nhave[i] = -1;
            }
            if (judge(list[i], what, sizeof what, r) || r->r.slow || !nhave[i]) {
                nhave[i] = 0;                              /* a finding, or it waits for its end: not in a gate */
                continue;
            }
            qsort(r->edge, r->n, sizeof *r->edge, by_value);
            int m = 0, k = 0, got = 0;
            for (u32 e = 0; e < r->n; e++) {
                u32 b = (u32)(r->edge[e] >> 32);
                if (e && b == (u32)(r->edge[e - 1] >> 32))
                    continue;
                if (!round) {
                    have[i][m++] = b;
                    continue;
                }
                while (k < nhave[i] && have[i][k] < b)
                    k++;
                if (k < nhave[i] && have[i][k] == b)
                    have[i][got++] = b;
            }
            nhave[i] = round ? got : m;
        }
    g_nblocks = 0;
    memset(g_block, 0, sizeof *g_block << 18);
    for (; taken < most; taken++) {
        int best = -1, top = 0;
        for (int i = 0; i < n; i++) {
            int fresh = 0;
            for (int k = 0; k < nhave[i]; k++)
                fresh += !has_block(have[i][k]);
            if (fresh > top) {
                top = fresh;
                best = i;
            }
        }
        if (best < 0)
            break;
        for (int k = 0; k < nhave[best]; k++)
            add_block(have[best][k]);
        prog_print(stdout, list[best]);
        fprintf(stderr, "%d: %d new, %u blocks\n", taken + 1, top, g_nblocks);
    }
    printf("# %d of %d programs, both rounds: %u blocks\n", taken, n, g_nblocks);
    return 0;
}

static int arm(const char *name, int ok, const char *what) {
    printf("[fuzz] %s ok=%d %s .\n", name, ok, what);
    fflush(stdout);
    return !ok;
}

/* The programs in `file` find nothing and reach what its line "# blocks <n>" says. */
static int kept_ones(const char *file) {
    char l[200], what[200], text[300];
    unsigned floor = 0;
    FILE *f = fopen(file, "r");
    while (f && !floor && fgets(l, sizeof l, f))
        sscanf(l, "# blocks %u", &floor);
    if (f)
        fclose(f);
    struct prog **list = 0;
    int n = 0, bad = 0;
    struct result *r = xalloc(0, sizeof *r);
    u64 *want = xalloc(0, sizeof r->edge);
    load(file, &list, &n);
    for (int i = 0; i < n; i++) {
        if (judge(list[i], what, sizeof what, r)) {
            printf("[fuzz] %s in kept program %d:\n", what, i + 1);
            prog_print(stdout, list[i]);
            bad++;
        }
        news(r, want);
    }
    snprintf(text, sizeof text, "%d programs, %d findings, %u blocks of at least %u", n, bad, g_nblocks, floor);
    return arm("Z5", n && !bad && floor && g_nblocks >= floor, text);
}

static struct prog one(const char *name) {
    struct prog p;
    memset(&p, 0, sizeof p);
    p.n = 1;
    p.c[0].d = desc_find(name);
    if (p.c[0].d < 0)
        exit(2);
    const struct desc *d = &g_desc[p.c[0].d];
    for (int k = 0; k < d->nargs; k++)
        p.c[0].a[k] = (struct fuzz_arg){ d->arg[k]->item[0].kind == I_SLOT ? EA_SLOT : FA_VALUE, 0, d->arg[k]->item[0].lo };
    return p;
}

static int cmd_gate(const char *numbers, const char *calls, const char *gate, const char *kept) {
    int bad = 0;
    char what[200] = "", text[300];
    struct result *r = xalloc(0, sizeof *r);
    double t0 = now();

    desc_load(gate, numbers);
    g_limit = 20000;
    g_count_pages = 0;                                     /* Z4 does that */
    session(600, t0);
    snprintf(text, sizeof text, "the door is open, %ld programs", g_ran);
    bad += arm("Z1", g_door, text);
    if (g_found.type && g_found.type != F_LOG) {
        printf("[fuzz] not the mistake on purpose: %s\n", g_found.what);
        prog_print(stdout, &g_found.p);
        machine_log(stdout, 40);
    }
    int how = g_found.type == F_LOG ? repeat(&g_found, r) : 0;
    if (how == 2)
        shorten(&g_found, r);
    snprintf(text, sizeof text, "after %ld programs: %.100s; %s, %d calls", g_ran, g_found.type ? g_found.what : "nothing found",
             how == 2 ? "repeated alone" : "not repeated", how == 2 ? g_found.p.n : 0);
    if (how == 2)
        prog_print(stdout, &g_found.p);
    bad += arm("Z2", how == 2 && !strncmp(g_found.what, "freed", 5) && g_found.p.n == 2, text);

    struct prog p = one("fuzz$stuck");
    g_dirty = 1;
    int t = judge(&p, what, sizeof what, r);
    snprintf(text, sizeof text, "%s: %.100s", g_type[t], what);
    bad += arm("Z3", t == F_STUCK, text);

    p = one("fuzz$keep");
    struct prog q = one("getpid");
    if (machine_start())
        return 1;
    int yes = keeps_pages(0, &p, r);
    long lost = (long)(r->r.pages[0] - r->r.pages[1]);
    int no = keeps_pages(0, &q, r);
    snprintf(text, sizeof text, "a page each time: %s, %ld lost in %d; getpid: %s", yes ? "seen" : "not seen", lost, 4 * ROUNDS,
             no ? "seen" : "not seen");
    bad += arm("Z4", yes && !no, text);

    g_ndesc = 0;
    memset(g_desc, 0, sizeof g_desc);
    memset(g_pair, 0, sizeof *g_pair * PAIRS);
    memset(g_block, 0, sizeof *g_block << 18);
    g_npairs = g_nblocks = 0;
    desc_load(calls, numbers);
    g_dirty = 1;
    bad += kept_ones(kept);
    machine_stop();
    int left = desc_check();
    snprintf(text, sizeof text, "%d lines, %d calls without one", g_ndesc, left);
    bad += arm("Z6", !left, text);
    printf("[fuzz] %.0f s\n", now() - t0);
    return bad != 0;
}

int main(int argc, char **argv) {
    static char work[300];
    pthread_rwlockattr_t w;
    if (argc >= 4 && !strcmp(argv[1], "check")) {
        desc_load(argv[3], argv[2]);
        return desc_check() != 0;
    }
    g_cfg = (struct config){ "build", "build/fuzz", "build/fuzz/bad.txt", 1, 0 };
    const char *src = "tools/fuzz";
    int c, rc = 2;
    g_seed = (u64)time(0) * 1000 + (u64)getpid();
    optind = 2;
    while ((c = getopt(argc, argv, "b:w:l:c:s:e")) != -1)
        switch (c) {
        case 'b': g_cfg.build = optarg; break;             /* the images */
        case 'w': g_cfg.work = optarg; break;              /* what this makes */
        case 'l': g_cfg.bad = optarg; break;               /* lines that no log may have */
        case 'c': g_cfg.cpus = atoi(optarg); break;
        case 'e': g_cfg.ext4 = 1; break;                   /* build/ext4.img too */
        case 's': g_seed = strtoull(optarg, 0, 0); break;
        default: return 2;
        }
    snprintf(work, sizeof work, "%s", g_cfg.work);
    mkdir(work, 0777);
    prog_seed(g_seed);
    g_pair = xalloc(0, sizeof *g_pair * PAIRS);
    g_block = xalloc(0, sizeof *g_block << 18);
    memset(g_pair, 0, sizeof *g_pair * PAIRS);
    memset(g_block, 0, sizeof *g_block << 18);
    pthread_rwlockattr_init(&w);
    pthread_rwlockattr_setkind_np(&w, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
    pthread_rwlock_init(&g_alone, &w);
    char calls[400], gate[400], kept[400];
    const char *numbers = "kernel/syscall/syscall.h", *cmd = argc > 1 ? argv[1] : "";
    snprintf(calls, sizeof calls, "%s/calls.txt", src);
    snprintf(gate, sizeof gate, "%s/gate.txt", src);
    snprintf(kept, sizeof kept, "%s/kept.txt", src);
    if (!strcmp(cmd, "gate")) {
        rc = cmd_gate(numbers, calls, gate, kept);
    } else if (!strcmp(cmd, "run") && optind < argc) {
        desc_load(calls, numbers);
        rc = cmd_run(atof(argv[optind]), argv[optind + 1]);
    } else if (!strcmp(cmd, "play") && optind < argc) {
        desc_load(calls, numbers);
        rc = cmd_play(argv[optind]);
    } else if (!strcmp(cmd, "thin") && optind + 1 < argc) {
        desc_load(calls, numbers);
        rc = cmd_thin(atoi(argv[optind]), argv[optind + 1]);
    } else {
        fprintf(stderr, "fuzz check|gate|run|play|thin, see the top of tools/fuzz/fuzz.c\n");
    }
    machine_stop();
    return rc;
}
