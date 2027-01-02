/* user/argpar.c — execve gives each process its own strings (DDR-1229) and
 * respects the address space lock (DDR-1230), for smoke-execve-argv.
 *
 * Started without an id it forks CHAINS children, one per CPU. Each runs this
 * program again ROUNDS times through execve, all at the same moment, with its
 * process id as an argument and in the environment. The id outlives execve, so
 * every new image can tell whether the strings it got are its own.
 *
 * This is not the program but its interpreter (/LIB/ARGPAR.SO, named by the
 * PT_INTERP of /ARGPAR.ELF): the kernel starts it in the program's place. That
 * matters. execve reads the program, copies the strings in, opens and reads the
 * interpreter, then writes the strings to the new stack, so each chain waits for
 * the disk while the others copy theirs in. With one file and nothing to read
 * in between, the same test saw nothing wrong in three boots.
 *
 * Then the same once more while the parent holds their address spaces in turn,
 * as memory reclaim does (SWAP_PROBE_HOLD), until an execve has met it at both
 * places where that matters (DDR-1230 §3.1). There every program sleeps before its
 * execve: without that, the call before ends together with a hold, and the next
 * one comes too early for another (DDR-1230 A1). And execve from a process with a
 * second thread must be refused.
 *
 * Exit code of a chain: 0 all its own, 2 somebody else's, 3 execve said -EBUSY,
 * 1 it returned something else.
 */
#include <stdint.h>
#include "uline.h"

#define SYS_GETPID      2
#define SYS_EXIT        4
#define SYS_WRITE       6
#define SYS_EXECVE     14
#define SYS_FORK       15
#define SYS_WAIT4      16
#define SYS_YIELD         3
#define SYS_THREAD_CREATE 110
#define SYS_THREAD_EXIT   111
#define SYS_SCHED_CPU 118       /* op 1: pin to a CPU */
#define SYS_NANOSLEEP 121
#define SYS_SWAP_PROBE 125
#define PROBE_HOLD     15
#define EBUSY          16
#define WNOHANG         1

#define CHAINS  4
#define ROUNDS 20
#define TRIES  10

static inline long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static inline long nsi(long n, long a1, long a2, long a3) { return nsi6(n, a1, a2, a3, 0, 0, 0); }

static unsigned slen(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }

static int same(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* "ID=xxxxxxxx": the environment string; the argument is its last 8. */
static void id_str(char *p) {
    uint32_t v = (uint32_t)nsi(SYS_GETPID, 0, 0, 0);
    p[0] = 'I'; p[1] = 'D'; p[2] = '=';
    for (int i = 0; i < 8; i++) {
        unsigned d = (v >> (28 - 4 * i)) & 15;
        p[3 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    p[11] = 0;
}

__attribute__((noreturn)) static void again(int left, int hold) {
    static const char a0[] = "argpar";
    char id[12], n[3];
    const long nap[2] = { 0, 20000000 };    /* two holds */
    const char *argv[4], *envp[2];          /* on the stack: no writable globals */
    id_str(id);
    n[0] = (char)('A' + left); n[1] = hold ? 'h' : 0; n[2] = 0;
    argv[0] = a0; argv[1] = id + 3; argv[2] = n; argv[3] = 0;
    envp[0] = id; envp[1] = 0;
    if (hold)
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    long r = nsi(SYS_EXECVE, (long)"/ARGPAR.ELF", (long)argv, (long)envp);
    nsi(SYS_EXIT, r == -EBUSY ? 3 : 1, 0, 0);
    for (;;) { }
}

static void emit(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    nsi(SYS_WRITE, 1, (long)l, slen(l));
}

struct result { int done, bad, busy; long moved; };

/* The four chains, from start to end. With `hold` this process goes round
 * their address spaces meanwhile. */
static void chains(int hold, struct result *r) {
    long pid[CHAINS];
    r->done = r->bad = r->busy = 0;
    r->moved = 0;
    for (int i = 0; i < CHAINS; i++) {
        pid[i] = nsi(SYS_FORK, 0, 0, 0);
        if (pid[i] == 0) {
            if (nsi(SYS_SCHED_CPU, 1, i, 0) != 0)   /* not on its own CPU: no race */
                nsi(SYS_EXIT, 1, 0, 0);
            again(ROUNDS, hold);
        }
    }
    for (int left = CHAINS; left; ) {
        if (hold) {
            long h = nsi(SYS_SWAP_PROBE, PROBE_HOLD, 0, 0);
            if (h < 0) { hold = 0; continue; }
            r->moved += h & 0xFFFFFFFF;
        }
        for (int i = 0; i < CHAINS; i++) {
            int st = -1;
            if (pid[i] <= 0) { left -= pid[i] < 0; pid[i] = 0; continue; }   /* no fork */
            if (nsi(SYS_WAIT4, pid[i], (long)&st, hold ? WNOHANG : 0) != pid[i])
                continue;
            pid[i] = 0;
            left--;
            r->done += st == 0;
            r->bad  += st == 2;
            r->busy += st == 3;
        }
    }
}

static void waits(long arg) {
    while (!*(volatile int *)arg)
        nsi(SYS_YIELD, 0, 0, 0);
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
}

/* execve while a second thread is alive: its return value. */
static long exec_with_thread(void) {
    static const char a0[] = "argpar";
    char stack[2048] __attribute__((aligned(16)));
    const char *argv[3] = { a0, a0, 0 };       /* two: the new image only exits */
    volatile int go = 0, alive = 1;            /* the kernel clears `alive` at its exit */
    long tid = nsi6(SYS_THREAD_CREATE, (long)waits, (long)(stack + sizeof stack),
                    (long)&go, 0, (long)&alive, 0);
    if (tid <= 0)
        return tid;
    long r = nsi(SYS_EXECVE, (long)"/ARGPAR.ELF", (long)argv, 0);
    go = 1;
    while (alive)                              /* it runs on this function's stack */
        nsi(SYS_YIELD, 0, 0, 0);
    return r;
}

__attribute__((noreturn)) static void parent(void) {
    struct result r;
    uline u;
    chains(0, &r);
    ul_init(&u);
    ul_s(&u, "PRADYOS_ARGV_PAR done="); ul_d(&u, r.done);
    ul_s(&u, " bad="); ul_d(&u, r.bad);
    emit(&u);
    long was = nsi(SYS_SWAP_PROBE, PROBE_HOLD, 1, 0), met = 0, waited = 0;
    for (int i = 0; i < TRIES; i++) {
        chains(1, &r);
        long now = nsi(SYS_SWAP_PROBE, PROBE_HOLD, 1, 0);
        met    = (now >> 32) - (was >> 32);
        waited = (now & 0xFFFFFFFF) - (was & 0xFFFFFFFF);
        if ((met > 0 && waited > 0) || r.done != CHAINS || r.moved || r.busy)
            break;
    }
    long thr = exec_with_thread();
    ul_init(&u);
    ul_s(&u, "PRADYOS_ARGV_RC done="); ul_d(&u, r.done);
    ul_s(&u, " met="); ul_d(&u, met > 0);
    ul_s(&u, " waited="); ul_d(&u, waited > 0);
    ul_s(&u, " moved="); ul_d(&u, r.moved);
    ul_s(&u, " busy="); ul_d(&u, r.busy);
    ul_s(&u, " thr="); ul_d(&u, thr);
    ul_s(&u, " . met="); ul_d(&u, met);
    ul_s(&u, " waited="); ul_d(&u, waited);
    emit(&u);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}

__attribute__((noreturn, used)) void par_main(const uint64_t *sp) {
    const char *const *av = (const char *const *)(sp + 1);
    const char *const *ev = av + sp[0] + 1;
    char id[12];
    if (sp[0] < 2)
        parent();
    id_str(id);
    if (sp[0] != 3 || !same(av[1], id + 3) || !ev[0] || !same(ev[0], id))
        nsi(SYS_EXIT, 2, 0, 0);
    if (av[2][0] == 'A')
        nsi(SYS_EXIT, 0, 0, 0);
    again(av[2][0] - 'A' - 1, av[2][1] == 'h');
}

/* argc is on the stack at entry and must be read before any prologue runs
 * (DDR-823); the stub aligns RSP itself. */
__asm__(".text\n"
        ".globl _start\n"
        ".type _start, @function\n"
        "_start:\n"
        "    mov %rsp, %rdi\n"
        "    and $-16, %rsp\n"
        "    call par_main\n"
        "    ud2\n");
