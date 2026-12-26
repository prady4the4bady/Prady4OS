/* user/cowpagetest.c — pages both processes still share after fork
 * (DDR-1228), for smoke-cowpages.
 *
 * fork leaves every writable private page read-only and marked copy-on-write
 * in both processes until one of them writes to it. Arms, each in a forked
 * child so that a killed process is seen:
 *   R  a system call writes into such a page, in the child and in the parent;
 *      neither sees the other's bytes
 *   S  a signal with SA_SIGINFO is due before the stack is written again
 *   T  a thread's clear_tid word lies in such a page: the join must return
 *   C  a new thread's stack lies in such a page
 *   W  two threads write to the same page at the same moment
 *   V  a thread on another CPU reads the page while a write replaces it: once
 *      the write has returned, no read gives the old value
 *   P  mprotect(PROT_READ) on such a page holds against a system call and
 *      against a store
 *   Q  and in a child forked after it
 *   X  a page that was never writable stays refused
 *   G  system calls copy into a buffer while another thread forks
 *
 * Freestanding, no writable globals (user.ld): results go through one
 * MAP_SHARED page.
 */
#include <stdint.h>

#define SYS_GETPID          2
#define SYS_YIELD           3
#define SYS_EXIT            4
#define SYS_READ            5
#define SYS_WRITE           6
#define SYS_MMAP           12
#define SYS_FORK           15
#define SYS_WAIT4          16
#define SYS_PIPE           17
#define SYS_KILL           23
#define SYS_SIGRETURN      24
#define SYS_DMESG          73
#define SYS_MPROTECT       97
#define SYS_SIGPROCMASK   108
#define SYS_SIGACTION2    109
#define SYS_THREAD_CREATE 110
#define SYS_THREAD_EXIT   111
#define SYS_SCHED_CPU     118

#define PROT_READ      0x1
#define PROT_WRITE     0x2
#define MAP_SHARED     0x01
#define MAP_PRIVATE    0x02
#define MAP_ANONYMOUS  0x20
#define WNOHANG        1
#define SIGKILL        9
#define SIGUSR1       10
#define SA_SIGINFO     0x4ul
#define SIG_BLOCK      0
#define SIG_UNBLOCK    1
#define EAGAIN        11
#define EFAULT        14

#define MS             1000000ull
#define PG             4096
#define STK            16384
#define CPU_A          1        /* the arm's main thread */
#define CPU_B          2        /* its second thread     */
#define WPAGES         64
#define VPAGES         32
#define OLD            0x3131313131313131ull
#define NEW            0x3232323232323232ull
#define WROTE          7        /* exit code of a child whose store went through */
#define NOEXIT         (-99)    /* reap: it had to be killed */

#define S_VA           0x8E00000000ull   /* inside the mmap arena */

struct k_sigaction { unsigned long handler, flags, mask; };
struct k_siginfo   { int signo, code, pid, status; };

struct sh {
    volatile long over;                          /* the holder may go */
    volatile long kid_rc, par_rc, got, keep, kid_done, par_done;      /* R */
    volatile unsigned long set;                                       /* S */
    volatile long ran;
    volatile long t_go, joined;                                       /* T */
    volatile long made;                                               /* C */
    volatile unsigned ctid;
    volatile long up, at_a, at_b, fin_b, both;                        /* W */
    volatile uint64_t page;                                           /* W V */
    volatile long v_on, v_reads, v_flag, v_ack, v_stale, v_done;      /* V */
    volatile long p_rc, p_kread, q_store;                             /* P Q */
    volatile long x_rc;                                               /* X */
    volatile long g_end, g_forks, g_bad, g_ok;                        /* G */
    volatile int  st;
};
#define SH ((struct sh *)S_VA)

static inline long nsi6(long n, long a1, long a2, long a3,
                        long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static inline long nsi(long n, long a1, long a2, long a3) {
    return nsi6(n, a1, a2, a3, 0, 0, 0);
}

static uint64_t now(void) { return *(volatile uint64_t *)0x00007FFFFFF00000ull; }
static void relax(void) { __asm__ volatile("pause" ::: "memory"); }

/* One line in one write; understands %d only. */
static void say(const char *f, ...) {
    char b[160];
    long n = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, f);
    for (; *f && n < 130; f++) {
        if (f[0] != '%' || f[1] != 'd') { b[n++] = *f; continue; }
        long v = __builtin_va_arg(ap, long);
        unsigned long u = v < 0 ? 0ul - (unsigned long)v : (unsigned long)v;
        char d[20];
        int k = 0;
        do { d[k++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (v < 0) b[n++] = '-';
        while (k) b[n++] = d[--k];
        f++;
    }
    __builtin_va_end(ap);
    nsi(SYS_WRITE, 1, (long)b, n);
}

__attribute__((noreturn)) static void quit(long code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}
__attribute__((noreturn)) static void fail(long line) {
    say("COWTEST FAIL: line %d\n", line);
    quit(1);
}
#define MUST(x) do { if (!(x)) fail(__LINE__); } while (0)

static long map(long len, int flags) {
    long p = nsi6(SYS_MMAP, 0, len, PROT_READ | PROT_WRITE, flags | MAP_ANONYMOUS, -1, 0);
    MUST(p > 0);
    return p;
}

static void pin(long cpu) { MUST(nsi(SYS_SCHED_CPU, 1, cpu, 0) == 0); }

/* Wait, bounded, until *w is `v`. No system call: the waiter stays on its CPU. */
static int until(volatile long *w, long v, uint64_t ms) {
    uint64_t end = now() + ms * MS;
    while (*w != v) {
        if (now() > end) return 0;
        relax();
    }
    return 1;
}

/* The exit status of `pid`; NOEXIT if it had to be killed. */
static long reap(long pid, uint64_t ms) {
    int st = 0;
    long r;
    uint64_t end = now() + ms * MS;
    while ((r = nsi(SYS_WAIT4, pid, (long)&st, WNOHANG)) == -EAGAIN && now() < end)
        nsi(SYS_YIELD, 0, 0, 0);
    if (r == pid) return st;
    MUST(r == -EAGAIN);
    nsi(SYS_KILL, pid, SIGKILL, 0);
    end = now() + 5000 * MS;
    while (nsi(SYS_WAIT4, pid, (long)&st, WNOHANG) != pid) {
        MUST(now() < end);
        nsi(SYS_YIELD, 0, 0, 0);
    }
    return NOEXIT;
}

/* Runs one arm in a child of its own and returns the child's status. */
static long run(void (*arm)(void)) {
    SH->over = 0;
    long pid = nsi(SYS_FORK, 0, 0, 0);
    MUST(pid >= 0);
    if (pid == 0) {
        arm();
        quit(0);
    }
    long st = reap(pid, 30000);
    SH->over = 1;
    return st;
}

/* A child that changes nothing, so every page stays shared while it lives. */
static long holder(void) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    MUST(pid >= 0);
    if (pid == 0) {
        uint64_t end = now() + 40000 * MS;
        while (!SH->over && now() < end)
            nsi(SYS_YIELD, 0, 0, 0);
        quit(0);
    }
    return pid;
}
static void release(long pid) {
    SH->over = 1;
    reap(pid, 5000);
}

static long spawn(void (*fn)(long), long arg, long stk, uint64_t ctid) {
    return nsi6(SYS_THREAD_CREATE, (long)fn, stk + STK, arg, 0, (long)ctid, 0);
}
__attribute__((noreturn)) static void texit(void) {
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}
static int join(volatile unsigned *w, uint64_t ms) {
    uint64_t end = now() + ms * MS;
    while (*w != 0) {
        if (now() > end) return 0;
        nsi(SYS_YIELD, 0, 0, 0);
    }
    return 1;
}

/* ---- R ------------------------------------------------------------------ */
static void arm_r(void) {
    volatile uint64_t *p = (volatile uint64_t *)map(PG, MAP_PRIVATE);
    volatile uint64_t *q = (volatile uint64_t *)map(PG, MAP_PRIVATE);
    uint64_t kidb = NEW, parb = NEW + 1;
    int a[2], b[2];
    *p = OLD;
    *q = OLD;
    MUST(nsi(SYS_PIPE, (long)a, 0, 0) == 0 && nsi(SYS_PIPE, (long)b, 0, 0) == 0);
    MUST(nsi(SYS_WRITE, a[1], (long)&kidb, 8) == 8);
    MUST(nsi(SYS_WRITE, b[1], (long)&parb, 8) == 8);
    long kid = nsi(SYS_FORK, 0, 0, 0);
    MUST(kid >= 0);
    if (kid == 0) {
        SH->kid_rc = nsi(SYS_READ, a[0], (long)p, 8);
        SH->got += *p == NEW;
        SH->kid_done = 1;
        until(&SH->par_done, 1, 10000);
        SH->keep += *q == OLD;
        quit(0);
    }
    MUST(until(&SH->kid_done, 1, 10000));
    SH->par_rc = nsi(SYS_READ, b[0], (long)q, 8);
    SH->got += *q == NEW + 1;
    SH->keep += *p == OLD;
    SH->par_done = 1;
    reap(kid, 5000);
}

/* ---- S ------------------------------------------------------------------ */
__attribute__((noreturn, force_align_arg_pointer))
static void on_usr1(long sig, struct k_siginfo *si) {
    if (sig == SIGUSR1 && si->signo == SIGUSR1) SH->ran++;
    nsi(SYS_SIGRETURN, 0, 0, 0);
    for (;;) { }
}
static void arm_s(void) {
    struct k_sigaction sa = { (unsigned long)on_usr1, SA_SIGINFO, 0 };
    SH->set = 1ul << SIGUSR1;
    MUST(nsi(SYS_SIGACTION2, SIGUSR1, (long)&sa, 0) == 0);
    MUST(nsi(SYS_SIGPROCMASK, SIG_BLOCK, (long)&SH->set, 0) == 0);
    MUST(nsi(SYS_KILL, nsi(SYS_GETPID, 0, 0, 0), SIGUSR1, 0) == 0);
    /* fork, then unblock, with nothing but registers in between: the page the
     * kernel builds the signal's frame in is still shared. The child exits. */
    long kid;
    register long set __asm__("r12") = (long)&SH->set;
    __asm__ volatile(
        "syscall\n\t"
        "test %%rax, %%rax\n\t"
        "jz 1f\n\t"
        "mov %%rax, %%r13\n\t"
        "mov %[pm], %%eax\n\t"
        "mov %[unb], %%edi\n\t"
        "mov %%r12, %%rsi\n\t"
        "xor %%edx, %%edx\n\t"
        "syscall\n\t"
        "mov %%r13, %%rax\n\t"
        "jmp 2f\n"
        "1:\n\t"
        "mov %[ex], %%eax\n\t"
        "xor %%edi, %%edi\n\t"
        "syscall\n"
        "2:"
        : "=a"(kid)
        : "a"((long)SYS_FORK), "r"(set), [pm] "i"(SYS_SIGPROCMASK),
          [unb] "i"(SIG_UNBLOCK), [ex] "i"(SYS_EXIT)
        : "rcx", "r11", "rdi", "rsi", "rdx", "r13", "memory", "cc");
    MUST(kid > 0);
    reap(kid, 5000);
}

/* ---- T ------------------------------------------------------------------ */
__attribute__((noreturn, force_align_arg_pointer)) static void t_wait(long arg) {
    (void)arg;
    while (!SH->t_go) nsi(SYS_YIELD, 0, 0, 0);
    texit();
}
static void arm_t(void) {
    volatile unsigned *w = (volatile unsigned *)map(PG, MAP_PRIVATE);
    *w = 1;
    MUST(spawn(t_wait, 0, map(STK, MAP_PRIVATE), (uint64_t)w) > 0);
    long kid = holder();
    SH->t_go = 1;
    SH->joined = join(w, 5000);
    release(kid);
}

/* ---- C ------------------------------------------------------------------ */
__attribute__((noreturn, force_align_arg_pointer)) static void t_nop(long arg) {
    (void)arg;
    texit();
}
static void arm_c(void) {
    long stk = map(STK, MAP_PRIVATE);
    *(volatile long *)(stk + STK - 8) = 1;
    SH->ctid = 1;
    long kid = holder();
    if (spawn(t_nop, 0, stk, (uint64_t)&SH->ctid) > 0)
        SH->made = join(&SH->ctid, 5000);
    release(kid);
}

/* ---- W ------------------------------------------------------------------ */
__attribute__((noreturn, force_align_arg_pointer)) static void t_w(long arg) {
    volatile uint64_t *p = (volatile uint64_t *)arg;
    pin(CPU_B);
    SH->up = 1;
    for (long i = 0; i < WPAGES; i++) {
        SH->at_b = i + 1;
        while (SH->at_a != i + 1) relax();
        p[i * (PG / 8) + 1] = NEW;
    }
    SH->fin_b = 1;
    for (;;) relax();
}
static void arm_w(void) {
    volatile uint64_t *p = (volatile uint64_t *)map(WPAGES * PG, MAP_PRIVATE);
    for (long i = 0; i < WPAGES; i++)
        p[i * (PG / 8)] = p[i * (PG / 8) + 1] = OLD;
    pin(CPU_A);
    MUST(spawn(t_w, (long)p, map(STK, MAP_PRIVATE), 0) > 0);
    MUST(until(&SH->up, 1, 10000) && until(&SH->at_b, 1, 10000));
    long kid = holder();
    for (long i = 0; i < WPAGES; i++) {
        MUST(until(&SH->at_b, i + 1, 10000));
        SH->at_a = i + 1;
        p[i * (PG / 8)] = NEW;
    }
    MUST(until(&SH->fin_b, 1, 10000));
    for (long i = 0; i < WPAGES; i++)
        SH->both += p[i * (PG / 8)] == NEW && p[i * (PG / 8) + 1] == NEW;
    release(kid);
}

/* ---- V ------------------------------------------------------------------ */
/* `f` is read before the page, and the writer sets the flag only after its
 * write returned: a read that follows a set flag must see the new value. */
__attribute__((noreturn, force_align_arg_pointer)) static void t_v(long arg) {
    pin(CPU_B);
    for (long i = 0; i < VPAGES; i++) {
        volatile uint64_t *w = (volatile uint64_t *)(arg + i * PG);
        while (SH->v_on != i + 1) relax();
        for (;;) {
            long f = SH->v_flag;
            uint64_t v = *w;
            SH->v_reads++;
            if (f != i + 1) continue;
            if (v != NEW) SH->v_stale++;
            break;
        }
        SH->v_ack = i + 1;
    }
    for (;;) relax();
}
static void arm_v(void) {
    long p = map(VPAGES * PG, MAP_PRIVATE);
    uint64_t nb = NEW;
    int a[2];
    MUST(nsi(SYS_PIPE, (long)a, 0, 0) == 0);
    for (long i = 0; i < VPAGES; i++)
        *(volatile uint64_t *)(p + i * PG) = OLD;
    pin(CPU_A);
    MUST(spawn(t_v, p, map(STK, MAP_PRIVATE), 0) > 0);
    long kid = holder();
    for (long i = 0; i < VPAGES; i++) {
        volatile uint64_t *w = (volatile uint64_t *)(p + i * PG);
        SH->v_reads = 0;
        SH->v_on = i + 1;
        uint64_t end = now() + 10000 * MS;
        while (SH->v_reads < 1000) {         /* its CPU holds the translation */
            MUST(now() < end);
            relax();
        }
        long ok = 1;
        if (i & 1) {                         /* odd pages: a system call writes */
            MUST(nsi(SYS_WRITE, a[1], (long)&nb, 8) == 8);
            ok = nsi(SYS_READ, a[0], (long)w, 8) == 8;
            if (!ok) *w = NEW;
        } else {
            *w = NEW;
        }
        SH->v_flag = i + 1;
        MUST(until(&SH->v_ack, i + 1, 10000));
        SH->v_done += ok;
    }
    release(kid);
}

/* ---- P and Q ------------------------------------------------------------ */
static void arm_p(void) {
    volatile uint64_t *p = (volatile uint64_t *)map(PG, MAP_PRIVATE);
    uint64_t nb = NEW;
    int a[2];
    *p = OLD;
    MUST(nsi(SYS_PIPE, (long)a, 0, 0) == 0);
    MUST(nsi(SYS_WRITE, a[1], (long)&nb, 8) == 8);
    long kid = holder();                     /* the page is shared from here on */
    SH->p_rc = nsi(SYS_MPROTECT, (long)p, PG, PROT_READ);
    SH->p_kread = nsi(SYS_READ, a[0], (long)p, 8);
    long g = nsi(SYS_FORK, 0, 0, 0);         /* Q: a child forked after it */
    MUST(g >= 0);
    if (g == 0) {
        *p = NEW;
        quit(WROTE);
    }
    SH->q_store = reap(g, 5000);
    release(kid);
    *p = NEW;                                /* P: must end this process */
    quit(WROTE);
}

/* ---- X ------------------------------------------------------------------ */
static void arm_x(void) {
    uint64_t nb = NEW;
    int a[2];
    MUST(nsi(SYS_PIPE, (long)a, 0, 0) == 0);
    MUST(nsi(SYS_WRITE, a[1], (long)&nb, 8) == 8);
    SH->x_rc = nsi(SYS_READ, a[0], (long)(uintptr_t)arm_x, 8);
}

/* ---- G ------------------------------------------------------------------ */
#define G_ENOUGH (SH->g_ok >= 100 && SH->g_forks >= 100)
__attribute__((noreturn, force_align_arg_pointer)) static void t_g(long arg) {
    (void)arg;
    pin(CPU_B);
    while (!SH->g_end) {
        long pid = nsi(SYS_FORK, 0, 0, 0);
        if (pid == 0) quit(0);
        if (pid < 0) { nsi(SYS_YIELD, 0, 0, 0); continue; }
        nsi(SYS_WAIT4, pid, (long)&SH->st, 0);
        SH->g_forks++;
    }
    texit();
}
static void arm_g(void) {
    long buf = map(PG, MAP_PRIVATE);
    *(volatile long *)buf = 1;
    pin(CPU_A);
    SH->ctid = 1;
    MUST(spawn(t_g, 0, map(STK, MAP_PRIVATE), (uint64_t)&SH->ctid) > 0);
    /* 3 s, and on a slow machine on until there are enough of both, 20 s more
     * at most. */
    uint64_t end = now() + 3000 * MS;
    while (now() < end || (!G_ENOUGH && now() < end + 20000 * MS)) {
        long r = nsi(SYS_DMESG, buf, PG, 0);
        if (r > 0) SH->g_ok++;
        else SH->g_bad++;
    }
    SH->g_end = 1;
    MUST(join(&SH->ctid, 10000));
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    if (nsi6(SYS_MMAP, S_VA, PG, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_ANONYMOUS, -1, 0) != (long)S_VA)
        fail(__LINE__);
    long st = run(arm_r);
    say("PRADYOS_COW_R kid=%d par=%d got=%d keep=%d st=%d .\n",
        SH->kid_rc, SH->par_rc, SH->got, SH->keep, st);
    st = run(arm_s);
    say("PRADYOS_COW_S ran=%d st=%d .\n", SH->ran, st);
    st = run(arm_t);
    say("PRADYOS_COW_T joined=%d st=%d .\n", SH->joined, st);
    st = run(arm_c);
    say("PRADYOS_COW_C made=%d st=%d .\n", SH->made, st);
    st = run(arm_w);
    say("PRADYOS_COW_W both=%d st=%d .\n", SH->both, st);
    st = run(arm_v);
    say("PRADYOS_COW_V stale=%d done=%d st=%d .\n", SH->v_stale, SH->v_done, st);
    st = run(arm_p);
    say("PRADYOS_COW_P rc=%d kread=%d store=%d .\n", SH->p_rc, SH->p_kread, st);
    say("PRADYOS_COW_Q store=%d .\n", SH->q_store);
    st = run(arm_x);
    say("PRADYOS_COW_X text=%d st=%d .\n", SH->x_rc, st);
    st = run(arm_g);
    say("[cow] G reads=%d bad=%d forks=%d\n", SH->g_ok, SH->g_bad, SH->g_forks);
    say("PRADYOS_COW_G bad=%d enough=%d st=%d .\n", SH->g_bad,
        (long)G_ENOUGH, st);
    say("PRADYOS_COW_DONE .\n");
    quit(0);
}
