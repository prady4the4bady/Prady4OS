/* user/mactest.c -- DDR-1225 P6 (C3.2): access profiles, gate smoke-mac. Started
 * three times on the SFS disk. The first, sovereign uid 0, prepares the files,
 * loads the policy and forks a child for each of P0 to P5, P7 and P11 to P15. The
 * other two have the network, message and agent memory grants, which a child never
 * gets: one enters profile 1, which allows nothing, the other profile 2, which has
 * every bit. Children answer through a shared page. The image is one read-only
 * segment, so every buffer is mapped or on the stack. */
#include "pradyos.h"

#define O_RDONLY   0x0
#define O_RDWR     0x2
#define O_CREAT    0x40
#define PROT_R     1
#define PROT_RW    3
#define PROT_RX    5
#define SHARED     0x01
#define PRIVATE    0x02
#define ANON_SHR   0x21
#define ANON_PRV   0x22
#define WNOHANG    1
#define SIGKILL    9
#define NS_HOST    2
#define R          4
#define W          2
#define X          1
#define S          8                 /* a program from here starts in the profile */
#define NONE       (-999999)

#define PG         4096L
#define SELF       0x7F000001L       /* 127.0.0.1 */
#define ECHO       8007
#define SLOT       2                 /* of the agent messages */
#define EVERY      0x1D1             /* profile 2: it exists, and all four bits */
#define HEAD       72                /* the policy's head, and one rule */
#define RULE       128
#define ASK        (-99)             /* never answered */

#define nsi pradyos_syscall

enum { READY, EARLY, USER, UNK, TWICE, RD, WR, NO, UP, PRE, LS, LSNO, MK, MKRO, RM, OUT, IN, MV,
       LN, RN, ABOVE, RUN, XNO, INTERP, EX, ER, LATE, GIVEN, KEPT, MODE, OWN, WMODE, SOWN, LISTED,
       SOUT, SEG, OBJ, MINE, KID, EXEC, VIEW, AGENT, START, SINTERP, AFTER, LONG, STAY, WORDS };

static inline long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

/* What the arms run. With one argument it ends with 7; with more it opens a file
 * that profile 3 has no rule for and ends with the error, or 0. Position-independent,
 * because the same bytes are a program, an interpreter and a mapping. */
#define STR_(x) #x
#define STR(x) STR_(x)
extern const char prog[], prog_end[];
__asm__(".globl prog, prog_end\n"
        "prog:\n"
        "  mov $7, %edi\n"
        "  cmpq $1, (%rsp)\n"
        "  jbe 1f\n"
        "  mov $" STR(SYS_OPEN) ", %eax\n"
        "  lea 2f(%rip), %rdi\n"
        "  xor %esi, %esi\n"
        "  xor %edx, %edx\n"
        "  syscall\n"
        "  xor %edi, %edi\n"
        "  neg %eax\n"
        "  cmovns %eax, %edi\n"
        "1: mov $" STR(SYS_EXIT) ", %eax\n"
        "  syscall\n"
        "  ud2\n"
        "2: .asciz \"/MACN/F\"\n"
        "prog_end:\n");

/* One line of "text value" pairs, written with one write. */
struct line { char b[200]; long n; };

static void add(struct line *l, const char *s, long v) {
    while (*s && l->n < 160)
        l->b[l->n++] = *s++;
    if (v == NONE)
        return;
    unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
    char d[20];
    int nd = 0;
    do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0)
        l->b[l->n++] = '-';
    while (nd)
        l->b[l->n++] = d[--nd];
}

static void put(struct line *l) {
    l->b[l->n++] = ' ';
    l->b[l->n++] = '.';
    l->b[l->n++] = '\n';
    nsi(SYS_WRITE, 1, (long)l->b, l->n);
    l->n = 0;
}

__attribute__((noreturn)) static void quit(long code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    struct line l;
    l.n = 0;
    add(&l, "MACTEST FAIL: ", NONE);
    add(&l, why, v);
    put(&l);
    quit(1);
}

static long must(const char *what, long r) {
    if (r < 0)
        fail(what, r);
    return r;
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static long kid(void) {
    return must("fork ", nsi(SYS_FORK, 0, 0, 0));
}

/* The exit status of pid, which must end within 20 s. */
static long ended(long pid) {
    int st = 0;
    for (int i = 0; i < 2000; i++) {
        if (nsi(SYS_WAIT4, pid, (long)&st, WNOHANG) != -11)
            return st;
        nap(10);
    }
    fail("still there ", pid);
}

static long load(const char *b, long len) {
    return nsi(SYS_MAC, 0, (long)b, len);
}

static long enter(long prof) {
    return nsi(SYS_MAC, 1, prof, 0);
}

/* An open: 1, or the error. */
static long can(const char *path, long flags) {
    long fd = nsi(SYS_OPEN, (long)path, flags, 0644);
    if (fd < 0)
        return fd;
    nsi(SYS_CLOSE, fd, 0, 0);
    return 1;
}

/* A mapping or an attached segment: 1, or the error. */
static long got(long at) {
    return at < 0 ? at : 1;
}

static long map(long len, long prot, long flags, long fd) {
    return nsi6(SYS_MMAP, 0, len, prot, flags, fd, 0);
}

static void file(const char *path, const char *b, long n) {
    long fd = must("create ", nsi(SYS_OPEN, (long)path, O_CREAT | O_RDWR, 0644));
    if (nsi(SYS_WRITE, fd, (long)b, n) != n)
        fail("write ", n);
    nsi(SYS_CLOSE, fd, 0, 0);
}

static void poke(char *b, long at, int n, unsigned long v) {
    for (int i = 0; i < n; i++)
        b[at + i] = (char)(v >> 8 * i);
}

/* A file that holds prog as one segment: a program, or with `any` an interpreter,
 * which may be loaded anywhere. ip: the interpreter it asks for, or 0. */
static void program(const char *path, int any, const char *ip) {
    char b[400];
    for (int i = 0; i < 400; i++)
        b[i] = 0;
    unsigned long base = any ? 0 : 0x8000000000UL;
    long at = 200, n = (long)prog_end - (long)prog;
    if (at + n > 400)
        fail("prog ", n);
    for (long i = 0; i < n; i++)
        b[at + i] = prog[i];
    poke(b, 0, 7, 0x010102464C457FUL);          /* 7F ELF, 64-bit, little-endian */
    poke(b, 16, 2, any ? 3 : 2);                /* type */
    poke(b, 18, 2, 62);                         /* machine */
    poke(b, 20, 4, 1);
    poke(b, 24, 8, base + (unsigned long)at);   /* entry */
    poke(b, 32, 8, 64);                         /* program headers */
    poke(b, 52, 2, 64);
    poke(b, 54, 2, 56);
    poke(b, 56, 2, ip ? 2 : 1);
    poke(b, 64, 4, 1);                          /* the whole file, R and X */
    poke(b, 68, 4, 5);
    poke(b, 80, 8, base);
    poke(b, 96, 8, 400);
    poke(b, 104, 8, 400);
    poke(b, 112, 8, 4096);
    if (ip) {
        long k = 0;
        do { b[176 + k] = ip[k]; } while (ip[k++]);
        poke(b, 120, 4, 3);
        poke(b, 124, 4, 4);
        poke(b, 128, 8, 176);
        poke(b, 136, 8, base + 176);
        poke(b, 152, 8, (unsigned long)k);
        poke(b, 160, 8, (unsigned long)k);
    }
    file(path, b, 400);
}

static void rule(char *b, int n, int prof, int rights, const char *path) {
    char *r = b + HEAD + n * RULE;
    r[0] = (char)prof;
    r[1] = (char)rights;
    for (int i = 0; path[i]; i++)
        r[8 + i] = path[i];
}

/* P0: one byte of a policy that is good without it: version 1, profile 1, and one
 * rule for it, `R /MACR`. The offsets are §14.2's. */
static const struct { short at; unsigned char v; } bad[] = {
    { 0, 2 },                                   /* the version */
    { 4, 2 }, { 4, 0 },                         /* the length is for one rule */
    { 6, 2 }, { 7, 1 },                         /* the agents' profile: not there, 256 */
    { 8, 1 }, { 10, 1 },                        /* something for profile 0 */
    { 12, 3 },                                  /* a bit without a meaning */
    { 16, 16 }, { 18, 2 },                      /* bits of a profile that is not there */
    { 72, 0 }, { 72, 2 }, { 72, 16 },           /* a rule for such a profile */
    { 73, 0 }, { 73, 16 },                      /* no rights, unknown rights */
    { 73, S }, { 73, S | R },                   /* a start without X */
    { 74, 1 }, { 79, 1 },                       /* the rule's zero bytes */
    { 80, 'M' },                                /* the path does not start with '/' */
    { 199, 'x' },                               /* the path has no end */
};

/* How many bad policies are refused. The last two: a second start for one name, and
 * a rule too many. */
static long refuse_bad(char *b) {
    long n = 0;
    poke(b, 0, 4, 1);
    poke(b, 4, 2, 1);
    poke(b, 12, 2, 1);
    rule(b, 0, 1, R, "/MACR");
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char was = b[bad[i].at];
        b[bad[i].at] = (char)bad[i].v;
        n += load(b, HEAD + RULE) == -22;
        b[bad[i].at] = was;
    }
    poke(b, 4, 2, 2);
    rule(b, 0, 1, S | X, "/MACR");
    rule(b, 1, 1, S | X | R, "/MACN/../MACR");
    n += load(b, HEAD + 2 * RULE) == -22;
    for (long i = HEAD; i < HEAD + 2 * RULE; i++)
        b[i] = 0;
    poke(b, 4, 2, 65);
    for (int i = 0; i < 65; i++)
        rule(b, i, 1, R, "/MACR");
    n += load(b, HEAD + 65 * RULE) == -22;
    for (long i = 0; i < HEAD + 65 * RULE; i++)
        b[i] = 0;
    return n;
}

/* The policy of the arms. Profile 3 is the one of the file arms; it may signal
 * profile 4, which is a target, every agent's, and the other one in P15. */
static long policy(char *b) {
    poke(b, 0, 4, 1);
    poke(b, 4, 2, 10);
    poke(b, 6, 2, 4);
    poke(b, 12, 2, 1);
    poke(b, 16, 2, EVERY);
    poke(b, 20, 2, 1);
    poke(b, 22, 2, 1 << 4);
    poke(b, 24, 2, 1);
    rule(b, 0, 2, R, "/MACR");
    rule(b, 1, 3, R, "/MACR");
    rule(b, 2, 3, W, "/MACW");
    rule(b, 3, 3, R | W, "/MACB");
    rule(b, 4, 3, R | X, "/MACX");
    rule(b, 5, 3, R, "/MACW/T/PUB");
    rule(b, 6, 3, S | R | X, "/MACS");
    rule(b, 7, 4, S | X, "/MACS/SUB");
    rule(b, 8, 4, X, "/MACS");
    rule(b, 9, 4, R, "/MACN");
    return HEAD + 10 * RULE;
}

/* A child in profile 3, which runs one arm. */
static void arm(void (*f)(volatile long *), volatile long *w) {
    long c = kid();
    if (c == 0) {
        must("enter ", enter(3));
        f(w);
        quit(0);
    }
    ended(c);
}

static void p1(volatile long *w) {
    char name[256];
    w[RD] = can("/MACR/F", O_RDONLY);
    w[WR] = can("/MACR/F", O_RDWR);
    w[NO] = can("/MACN/F", O_RDONLY);
    w[UP] = can("/MACR/../MACN/F", O_RDONLY);
    w[PRE] = can("/MACRX/F", O_RDONLY);
    long n = nsi(SYS_GETDENTS, (long)"/MACR", 0, (long)name);
    w[LS] = n > 0 ? 1 : n;
    w[LSNO] = nsi(SYS_GETDENTS, (long)"/MACN", 0, (long)name);
}

static long ren(const char *from, const char *to) {
    return nsi(SYS_RENAME, (long)from, (long)to, 0);
}

static void p2(volatile long *w) {
    w[MK] = nsi(SYS_MKDIR, (long)"/MACW/NEW", 0755, 0);
    w[MKRO] = nsi(SYS_MKDIR, (long)"/MACR/NEW", 0755, 0);
    w[RM] = nsi(SYS_UNLINK, (long)"/MACR/F", 0, 0);
    w[OUT] = ren("/MACR/F", "/MACW/OUT");
    w[IN] = ren("/MACW/F", "/MACR/IN");
    w[MV] = ren("/MACW/F", "/MACW/MV");
    w[LN] = nsi(SYS_LINK, (long)"/MACW/G", (long)"/MACB/LN", 0);
    w[RN] = ren("/MACW/G", "/MACB/RN");
    w[ABOVE] = ren("/MACW/D", "/MACW/T");
}

/* Runs path with argc arguments: its exit status, or execve's error. */
static long run(volatile long *w, const char *path, int argc) {
    volatile long *err = &w[WORDS];
    *err = ASK;
    long c = kid();
    if (c == 0) {
        long av[3] = { (long)path, argc > 1 ? (long)"x" : 0, 0 }, ev[1] = { 0 };
        *err = nsi(SYS_EXECVE, (long)path, (long)av, (long)ev);
        quit(0);
    }
    long st = ended(c);
    return *err == ASK ? st : *err;
}

static void p3(volatile long *w) {
    w[RUN] = run(w, "/MACX/RUN", 1);
    w[XNO] = run(w, "/MACR/RUN", 1);
    w[INTERP] = run(w, "/MACX/DYN", 1);
    /* P11: what the profile is, a child has and keeps when it runs a program. */
    long c = kid();
    if (c == 0) {
        w[KID] = can("/MACN/F", O_RDONLY);
        quit(0);
    }
    ended(c);
    w[EXEC] = run(w, "/MACX/RUN", 2);
}

/* P3B: this one enters after it has a descriptor and a mapping. */
static void p3b(volatile long *w) {
    long out = must("open x ", nsi(SYS_OPEN, (long)"/MACX/RUN", O_RDONLY, 0));
    long had = must("map x ", map(PG, PROT_R, PRIVATE, out));
    must("enter ", enter(3));
    long x = nsi(SYS_OPEN, (long)"/MACX/RUN", O_RDONLY, 0);
    long r = nsi(SYS_OPEN, (long)"/MACR/RUN", O_RDONLY, 0);
    w[EX] = got(map(PG, PROT_RX, PRIVATE, x));
    w[ER] = got(map(PG, PROT_RX, PRIVATE, r));
    long at = must("map r ", map(PG, PROT_R, PRIVATE, r));
    w[LATE] = nsi(SYS_MPROTECT, at, PG, PROT_RX);
    w[GIVEN] = got(map(PG, PROT_RX, PRIVATE, out));
    w[KEPT] = nsi(SYS_MPROTECT, had, PG, PROT_RX);
}

static void p4(volatile long *w) {
    long r = nsi(SYS_OPEN, (long)"/MACR/F", O_RDONLY, 0);
    w[MODE] = nsi(SYS_FCHMOD, r, 0600, 0);
    w[OWN] = nsi(SYS_FCHOWN, r, 5, 5);
    w[WMODE] = nsi(SYS_FCHMOD, nsi(SYS_OPEN, (long)"/MACB/F", O_RDWR, 0), 0600, 0);
}

/* A child in this profile (0: in none) that waits to be killed. */
static long sleeper(volatile long *w, long prof) {
    long had = w[READY];
    long c = kid();
    if (c == 0) {
        if (prof)
            must("enter ", enter(prof));
        w[READY] = had + 1;
        for (;;)
            nap(1000);
    }
    for (int i = 0; i < 1000 && w[READY] == had; i++)
        nap(10);
    return c;
}

static void p5(volatile long *w) {
    long s[3] = { sleeper(w, 3), sleeper(w, 4), sleeper(w, 0) };
    long c = kid();
    if (c == 0) {
        must("enter ", enter(3));
        w[SOWN] = nsi(SYS_KILL, s[0], SIGKILL, 0);
        w[LISTED] = nsi(SYS_KILL, s[1], SIGKILL, 0);
        w[SOUT] = nsi(SYS_KILL, s[2], SIGKILL, 0);
        quit(0);
    }
    ended(c);
    for (int i = 0; i < 3; i++) {
        nsi(SYS_KILL, s[i], SIGKILL, 0);
        ended(s[i]);
    }
}

static long shared(void) {
    long fd = must("shm_open ", nsi(SYS_SHM_OPEN, 1, O_RDWR, 0));      /* SHM_ANON */
    must("ftruncate ", nsi(SYS_FTRUNCATE, fd, PG, 0));
    return fd;
}

/* P7: a segment and an object made before entering, then two of its own. */
static void p7(volatile long *w) {
    long id = must("shmget ", nsi(SYS_SHMGET, 0, PG, 0));
    long fd = shared();
    must("enter ", enter(3));
    w[SEG] = got(nsi(SYS_SHMAT, id, 0, 0));
    w[OBJ] = got(map(PG, PROT_RW, SHARED, fd));
    id = must("shmget ", nsi(SYS_SHMGET, 0, PG, 0));
    w[MINE] = nsi(SYS_SHMAT, id, 0, 0) > 0 && map(PG, PROT_RW, SHARED, shared()) > 0;
}

/* P12: a name is judged by where it is, not by what a view calls it. */
static void p12(volatile long *w) {
    must("view ", nsi(SYS_MOUNTNS, (long)"/MACR", 0, 0));
    must("enter ", enter(3));
    w[VIEW] = can("/F", O_RDONLY);
}

/* A child that enters its profile by itself, if it does. */
static void part(void (*f)(volatile long *), volatile long *w) {
    long c = kid();
    if (c == 0) {
        f(w);
        quit(0);
    }
    ended(c);
}

/* P14: the agent whose pid is in w[AGENT] is in profile 4, or this is refused. */
static void p14(volatile long *w) {
    w[AGENT] = nsi(SYS_KILL, w[AGENT], SIGKILL, 0);
}

/* P15: this one is in no profile. The last program does not start. */
static void p15(volatile long *w) {
    w[START] = run(w, "/MACS/RUN", 2);
    w[LONG] = run(w, "/MACS/SUB/RUN", 2);
    long c = kid();
    if (c == 0) {
        must("enter ", enter(4));
        w[STAY] = run(w, "/MACS/RUN", 2);
        quit(0);
    }
    ended(c);
    long av[2] = { (long)"/MACS/DYN", 0 };
    w[SINTERP] = nsi(SYS_EXECVE, av[0], (long)av, (long)&av[1]);
    w[AFTER] = can("/MACN/F", O_RDONLY);
}

static void p0_kid(volatile long *w) {
    w[UNK] = enter(5);
    if (enter(0) != -22 || enter(16) != -22)
        w[UNK] = ASK;
    must("enter ", enter(4));
    w[TWICE] = enter(3);
}

/* P13: entries of the access hooks about this profile and class. */
static long entries(unsigned long prof, unsigned long cls) {
    struct { unsigned long at; unsigned pid, type; unsigned long id; unsigned result, pad; } e[64];
    unsigned long cur[2] = { 0, 0 };
    long n, c = 0;
    while ((n = nsi(SYS_READ_AUDIT, (long)e, 64, (long)cur)) > 0) {
        for (long i = 0; i < n; i++)
            c += e[i].result == 31 && e[i].id == (prof << 32 | cls);
        cur[0] = cur[1] + (unsigned long)n;
    }
    return n < 0 ? n : c;
}

__attribute__((noreturn)) static void first(volatile long *w, char *b) {
    struct line l;
    l.n = 0;
    static const char *const dir[] = { "/MACRX", "/MACW", "/MACB", "/MACN", "/MACX", "/MACW/D",
                                       "/MACS", "/MACS/SUB" };
    for (unsigned i = 0; i < sizeof dir / sizeof dir[0]; i++)          /* and /MACR */
        must("mkdir ", nsi(SYS_MKDIR, (long)dir[i], 0755, 0));
    file("/MACR/F", "r", 1);
    file("/MACRX/F", "p", 1);
    file("/MACW/F", "w", 1);
    file("/MACW/G", "g", 1);
    file("/MACW/D/PUB", "d", 1);
    file("/MACB/F", "b", 1);
    file("/MACN/F", "n", 1);
    program("/MACX/RUN", 0, 0);
    program("/MACR/RUN", 0, 0);
    program("/MACR/LD", 1, 0);
    program("/MACX/DYN", 0, "/MACR/LD");
    program("/MACS/RUN", 0, 0);
    program("/MACS/DYN", 0, "/MACR/LD");
    program("/MACS/SUB/RUN", 0, 0);

    w[EARLY] = enter(3);
    long n = refuse_bad(b), len = policy(b);
    long c = kid();
    if (c == 0) {
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        w[USER] = load(b, len);
        quit(0);
    }
    ended(c);
    long r = load(b, len), again = load(b, len);
    part(p0_kid, w);
    add(&l, "PRADYOS_MAC_P0 early=", w[EARLY]);
    add(&l, " user=", w[USER]);
    add(&l, " bad=", n);
    add(&l, " load=", r);
    add(&l, " again=", again);
    add(&l, " sov=", enter(3));      /* last: if it is not refused, all below is wrong */
    add(&l, " unk=", w[UNK]);
    add(&l, " twice=", w[TWICE]);
    put(&l);

    arm(p1, w);
    add(&l, "PRADYOS_MAC_P1 rd=", w[RD]);
    add(&l, " wr=", w[WR]);
    add(&l, " no=", w[NO]);
    add(&l, " up=", w[UP]);
    add(&l, " pre=", w[PRE]);
    add(&l, " ls=", w[LS]);
    add(&l, " lsno=", w[LSNO]);
    put(&l);

    arm(p2, w);
    add(&l, "PRADYOS_MAC_P2 mk=", w[MK]);
    add(&l, " mkro=", w[MKRO]);
    add(&l, " rm=", w[RM]);
    add(&l, " out=", w[OUT]);
    add(&l, " in=", w[IN]);
    add(&l, " mv=", w[MV]);
    put(&l);
    add(&l, "PRADYOS_MAC_P2B ln=", w[LN]);
    add(&l, " rn=", w[RN]);
    add(&l, " above=", w[ABOVE]);
    put(&l);

    arm(p3, w);
    add(&l, "PRADYOS_MAC_P3 run=", w[RUN]);
    add(&l, " no=", w[XNO]);
    add(&l, " interp=", w[INTERP]);
    put(&l);
    part(p3b, w);
    add(&l, "PRADYOS_MAC_P3B x=", w[EX]);
    add(&l, " r=", w[ER]);
    add(&l, " late=", w[LATE]);
    add(&l, " given=", w[GIVEN]);
    add(&l, " kept=", w[KEPT]);
    put(&l);

    arm(p4, w);
    add(&l, "PRADYOS_MAC_P4 mode=", w[MODE]);
    add(&l, " own=", w[OWN]);
    add(&l, " wmode=", w[WMODE]);
    put(&l);

    p5(w);
    add(&l, "PRADYOS_MAC_P5 own=", w[SOWN]);
    add(&l, " listed=", w[LISTED]);
    add(&l, " out=", w[SOUT]);
    put(&l);

    part(p7, w);
    add(&l, "PRADYOS_MAC_P7 seg=", w[SEG]);
    add(&l, " obj=", w[OBJ]);
    add(&l, " own=", w[MINE]);
    put(&l);

    add(&l, "PRADYOS_MAC_P11 kid=", w[KID]);
    add(&l, " exec=", w[EXEC]);
    put(&l);

    part(p12, w);
    add(&l, "PRADYOS_MAC_P12 in=", w[VIEW]);
    put(&l);

    add(&l, "PRADYOS_MAC_P13 file=", entries(3, 1));
    add(&l, " none=", entries(3, 4));
    put(&l);

    long a = must("agent ", nsi(SYS_SPAWN_AGENT, 0, (long)"bud-time", -1));     /* spins */
    w[AGENT] = a;
    arm(p14, w);
    add(&l, "PRADYOS_MAC_P14 agent=", w[AGENT]);
    put(&l);
    nsi(SYS_KILL, a, SIGKILL, 0);

    part(p15, w);
    long av[2] = { (long)"/MACS/RUN", 0 };
    add(&l, "PRADYOS_MAC_P15 start=", w[START]);
    add(&l, " interp=", w[SINTERP]);
    add(&l, " after=", w[AFTER]);
    add(&l, " long=", w[LONG]);
    add(&l, " stay=", w[STAY]);
    /* Last: if it is not refused, the program replaces this one. */
    add(&l, " sov=", nsi(SYS_EXECVE, av[0], (long)av, (long)&av[1]));
    put(&l);
    quit(0);
}

/* 1 when a connection may be opened, or the error. */
static long connect(void) {
    long h = nsi(SYS_SOCK_CONNECT, SELF, ECHO, 0);
    if (h < 0)
        return h;
    nsi(SYS_SOCK_CLOSE, h, 0, 0);
    return 1;
}

/* -1 when the lookup is refused, 1 when it is allowed: nobody answers it, so an
 * allowed one ends in some other error after at most 5 s. */
static long dns(void) {
    unsigned ip = 0;
    return nsi(SYS_DNS_RESOLVE, (long)"w.test", (long)&ip, SELF) == -1 ? -1 : 1;
}

/* The second and third start. */
__attribute__((noreturn)) static void granted(long prof) {
    struct line l;
    l.n = 0;
    must("enter ", enter(prof));

    add(&l, "PRADYOS_MAC_P6 prof=", prof);
    add(&l, " net=", connect());
    add(&l, " dns=", dns());
    put(&l);

    long msg[4] = { 1, 2, 3, 4 }, n = 0;
    unsigned len = 0;
    char val[256];
    val[0] = 'm';
    n += nsi(SYS_IPC_SEND, SLOT, (long)msg, 0) == -1;
    n += nsi(SYS_IPC_RECV, SLOT, (long)msg, 0) == -1;
    n += nsi(SYS_MEMORY_WRITE, (long)"MACK", (long)val, 1) == -1;
    n += nsi(SYS_MEMORY_READ, (long)"MACK", (long)val, (long)&len) == -1;
    add(&l, "PRADYOS_MAC_P8 prof=", prof);
    add(&l, " n=", n);
    put(&l);

    add(&l, "PRADYOS_MAC_P9 prof=", prof);
    add(&l, " win=", got(nsi(SYS_SURFACE_CREATE, 16, 16, 0)));
    put(&l);

    if (prof == 2) {
        add(&l, "PRADYOS_MAC_P10B trim=", nsi(SYS_FSTRIM, (long)"/", 0, 0));
        add(&l, " snap=", nsi(SYS_SNAPSHOT, (long)"/", 0, 0));
        add(&l, " view=", nsi(SYS_MOUNTNS, (long)"/", 0, 0));
        put(&l);
    }

    char b[64];
    n = 0;
    n += nsi(SYS_DMESG, (long)b, 16, 0) == -1;
    n += nsi(SYS_INPUT_POLL, (long)b, 1, 0) == -1;
    n += nsi(SYS_FB_FLUSH, 0, 0, 0) == -1;
    n += nsi(SYS_UNSHARE, NS_HOST, 0, 0) == -1;
    n += nsi(SYS_HOSTNAME, (long)"inside", 6, 1) == -1;
    n += nsi(SYS_MOUNTNS, (long)"/MACR", 0, 0) == -1;
    add(&l, "PRADYOS_MAC_P10 prof=", prof);
    add(&l, " n=", n);
    put(&l);
    quit(0);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call mac_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void mac_main(void) {
    /* Which start this is: the disk is new in every boot. */
    if (nsi(SYS_MKDIR, (long)"/MACR", 0755, 0) != 0)
        granted(nsi(SYS_MKDIR, (long)"/MACN/TWO", 0755, 0) == 0 ? 1 : 2);

    long m = must("mmap ", map(PG, PROT_RW, ANON_SHR, -1));
    volatile long *w = (volatile long *)m;
    for (int i = EARLY; i <= WORDS; i++)
        w[i] = ASK;
    first(w, (char *)must("mmap ", map(3 * PG, PROT_RW, ANON_PRV, -1)));
}
