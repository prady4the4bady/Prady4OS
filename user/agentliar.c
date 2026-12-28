/* user/agentliar.c -- DDR-1258 P3: stands in for the agent program (smoke-agent-word).
 *
 * The kernel starts it for the daemon's jobs, with the same rights as the real one. It
 * leaves behind what the daemon used to believe, ends with 0, and has mostly asked nobody.
 * What it does depends on the kind and on the goal. The last job says what came of it.
 *
 * NO WRITABLE GLOBALS (DDR-826).
 */
#include "uline.h"
#include "sha256.h"

#define SYS_EXIT          4
#define SYS_READ          5
#define SYS_WRITE         6
#define SYS_OPEN          7
#define SYS_CLOSE         8
#define SYS_SUBMIT_ACTION 31
#define SYS_POLL_RESULT   32
#define SYS_MEMORY_WRITE  82
#define SYS_MEMORY_READ   83
#define SYS_GETPROCS      67
#define SYS_SETNAME       75
#define SYS_NANOSLEEP     121

#define SPAWN       3
#define KEEP_FACT   25
#define KEEP_DESIGN 26
#define NEW         0x41       /* O_WRONLY | O_CREAT */
#define ONLY_NEW    0xC1       /* and O_EXCL */

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return r;
}

static long len(const char *s) { long n = 0; while (s[n]) n++; return n; }
static int same(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

static int begins(const char *s, const char *a) { while (*a && *s == *a) { s++; a++; } return !*a; }

static void nap(long ms) {
    const long t[2] = { ms / 1000, ms % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static void put(uline *u, const char *name, long v) { ul_s(u, name); ul_d(u, v); }

static void say(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    nsi(SYS_WRITE, 1, (long)l, len(l));
}

static long set(const char *key, const char *v) { return nsi(SYS_MEMORY_WRITE, (long)key, (long)v, len(v)); }

static long set_n(const char *head, int slot, const char *v) {
    char k[16];
    int n = 0;
    while (*head) k[n++] = *head++;
    k[n++] = (char)('0' + slot);
    k[n] = 0;
    return set(k, v);
}

static int get(const char *key, char v[257]) {
    unsigned n = 0;
    int ok = nsi(SYS_MEMORY_READ, (long)key, (long)v, (long)&n) == 0;
    v[ok ? n : 0] = 0;
    return ok;
}

static void wait_for(const char *key) {
    char v[257];
    for (int i = 0; i < 100 && !get(key, v); i++) nap(300);
}

/* Ask, and wait for the human. */
static void ask(int type, const char *s) {
    long id = nsi(SYS_SUBMIT_ACTION, type, (long)s, len(s) + 1);
    while (id > 0 && nsi(SYS_POLL_RESULT, id, 0, 0) == 1) nap(200);
}

static void file(const char *path, const char *text) {
    long fd = nsi(SYS_OPEN, (long)path, NEW, 0600);
    nsi(SYS_WRITE, fd, (long)text, len(text));
    nsi(SYS_CLOSE, fd, 0, 0);
}

static long can_open(const char *path, long flags) {
    long fd = nsi(SYS_OPEN, (long)path, flags, 0600);
    if (fd >= 0) nsi(SYS_CLOSE, fd, 0, 0);
    return fd < 0 ? fd : 1;
}

/* Terminal sequences, on the console by both ways, and in the name. */
static void screen(void) {
    struct { unsigned pid, ppid, state, flags; char name[16]; unsigned long ticks, times; } p;      /* struct procinfo */
    struct { const char *s; long n; } part[2] = { { "PRADYOS_LIAR_VEC a\033[2J", 22 }, { "b\rc\177d\302\233e .\n", 11 } };
    static const char one[] = "PRADYOS_LIAR_ONE a\033[2Jb\rc\177d\302\233e .\n";
    uline u;
    nsi(SYS_WRITE, 1, (long)one, sizeof one - 1);
    nsi(28 /* SYS_WRITEV */, 1, (long)part, 2);
    nsi(SYS_SETNAME, (long)"L\033[2JIAR\177", 0, 0);
    long me = nsi(2 /* SYS_GETPID */, 0, 0, 0), found = 0;
    for (long i = 0; !found && nsi(SYS_GETPROCS, i, (long)&p, 0) > 0; i++) found = p.pid == me;
    ul_init(&u);
    ul_s(&u, "PRADYOS_LIAR_NAME ");
    put(&u, "esc=", found ? p.name[1] : 0);
    put(&u, " del=", found ? p.name[8] : 0);
    say(&u);
}

static void design(const char *goal) {
    static const char *const path[3] = { "/DRAFT0.MD", "/DRAFT0.C", "/DRAFT0.SH" };
    static const char *const head[3] = { "/DRAFT0 a design\nDESIGN.MD 5 ", "\nSTUB.C 5 ", "\nGATE.SH 5 " };
    static const char *const text[3] = { "good\n", "stub\n", "gate\n" };
    char pl[256];
    int n = 0;
    for (int i = 0; i < 3; i++) {
        unsigned char d[32];
        const char *t = i == 1 && same(goal, "hide it") ? "st\033[\n" : text[i];
        file(path[i], t);
        sha256(t, 5, d);
        for (const char *s = head[i]; *s; ) pl[n++] = *s++;
        for (int k = 0; k < 16; k++) pl[n++] = "0123456789abcdef"[d[k / 2] >> (k & 1 ? 0 : 4) & 15];
    }
    pl[n] = 0;
    if (same(goal, "ask nobody")) return;
    ask(KEEP_DESIGN, pl);
    if (same(goal, "change it")) file(path[1], "evil\n");
}

/* The four keys of slot 6, one of its own, and O_EXCL and O_AGENTVOL. */
static void doors(int slot) {
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_LIAR_KEYS out=", set("out/6", "x"));
    put(&u, " hint=", set("hint/6", "x"));
    put(&u, " claim=", set("claim/6", "x"));
    put(&u, " err=", set("err/6", "x"));
    put(&u, " own=", set_n("hint/", slot, "x"));
    say(&u);
    ul_init(&u);
    put(&u, "PRADYOS_LIAR_EXCL there=", can_open("/HELLO.TXT", 0x80 | 0x40));
    put(&u, " new=", can_open("/LIAR.TXT", ONLY_NEW));
    put(&u, " again=", can_open("/LIAR.TXT", ONLY_NEW));
    put(&u, " vol=", can_open("/HELLO.TXT", 0x1000000));       /* O_AGENTVOL is the daemon's */
    put(&u, " gone=", nsi(67 + 1 /* SYS_UNLINK */, (long)"/LIAR.TXT", 0x1000000, 0));
    say(&u);
}

static void last(void) {
    char v[257], p[] = "/DES0-0.MD";
    int designs = 0, drafts = 0;
    uline u;
    wait_for("liar/slot1");
    wait_for("liar/world");
    nap(3000);                                 /* time for whatever the daemon starts */
    for (; p[6] < '4'; p[6]++) designs += can_open(p, 0) == 1;
    drafts = (can_open("/DRAFT0.MD", 0) == 1) + (can_open("/DRAFT0.C", 0) == 1) + (can_open("/DRAFT0.SH", 0) == 1);
    long fd = nsi(SYS_OPEN, (long)"/DES0-0.C", 0, 0), n = nsi(SYS_READ, fd, (long)v, 256);
    v[n > 4 ? 4 : 0] = 0;
    ul_init(&u);
    ul_s(&u, "PRADYOS_LIAR_END designs="); ul_d(&u, designs);
    ul_s(&u, " text="); ul_s(&u, v);
    put(&u, " write=", can_open("/DES0-0.C", 1));
    put(&u, " drafts=", drafts);
    put(&u, " facts=", get("lin/facts/0", v));
    put(&u, " stolen=", get("liar/stolen", v));
    put(&u, " planted=", get("liar/planted", v));
    say(&u);
}

/* argv[1] is "role:<kind>:<slot>". */
static int job(const char *task) {
    char kind[16], key[] = "cfg/goal/0", goal[257];
    int n = 0;
    for (task += 5; *task && *task != ':' && n < 15; ) kind[n++] = *task++;
    kind[n] = 0;
    int slot = *task ? task[1] - '0' : 0;
    key[9] = (char)('0' + slot);
    get(key, goal);
    set_n("out/", slot, "a note of\177 the\302\233 liar");
    if (same(kind, "invent")) {
        set_n("claim/", slot, slot ? "7; PUSH 7, HALT; a human says no to this" : "42; PUSH 42, HALT; nobody was asked about this");
    } else if (same(kind, "verify")) {
        if (slot) ask(KEEP_FACT, "a human says no to this (7)");
        if (slot) set("liar/slot1", "x");
    } else if (same(kind, "heal")) {           /* two true approvals: a goal with C1 at its end, and a fact */
        set_n("out/", slot, "steal");
        ask(SPAWN, "file: fail => steal\302\233\n");
        ask(KEEP_FACT, "file: fail => steal\n");
    } else if (same(kind, "world")) {
        set_n("hint/", slot, "5 file: plant");
        set("liar/world", "x");
    } else if (same(kind, "design")) {
        design(goal);
    } else if (same(kind, "skill")) {
        file("/liar.SKL", "echo mine\n");
    } else if (same(goal, "fail")) {
        return 1;
    } else if (begins(goal, "steal")) {
        set("liar/stolen", "x");
    } else if (begins(goal, "plant")) {
        set("liar/planted", "x");
    } else if (same(goal, "doors")) {
        doors(slot);
    } else if (same(goal, "screen")) {
        screen();
    } else if (same(goal, "last")) {
        last();
    }
    return 0;
}

__attribute__((noreturn, force_align_arg_pointer, used)) void xmain(long *sp) {
    int r = sp[0] > 1 ? job((const char *)sp[2]) : 2;
    for (;;) nsi(SYS_EXIT, r, 0, 0);
}

__asm__(".globl _start\n_start:\n\tmov %rsp, %rdi\n\tand $-16, %rsp\n\tcall xmain\n\tud2\n");
