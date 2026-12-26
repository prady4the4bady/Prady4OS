/* user/fpustate.c — the FPU and vector registers are right on every processor
 * and at every start (DDR-1250), for smoke-fpu-state.
 *
 * Built with -mgeneral-regs-only: the compiler never touches the registers that
 * are looked at here, so what load() puts in stays until the kernel changes it.
 *
 * Exit code of a child: 0 all right, else a sum of BAD_*; anything else (a
 * killed child) counts as wrong too.
 */
#include <stdint.h>
#include "uline.h"

#define SYS_EXIT            4
#define SYS_WRITE           6
#define SYS_YIELD           3
#define SYS_GETPID          2
#define SYS_MMAP           12
#define SYS_EXECVE         14
#define SYS_FORK           15
#define SYS_WAIT4          16
#define SYS_KILL           23
#define SYS_SIGRETURN      24
#define SYS_SIGACTION2    109
#define SYS_THREAD_CREATE 110
#define SYS_THREAD_EXIT   111
#define SYS_SCHED_CPU     118       /* 0 which CPU, 1 pin, 2 unpin */
#define SYS_NANOSLEEP     121

#define SIGUSR1    10
#define SA_SIGINFO  4

#define PROCS   8
#define HOPS   40
#define ROUNDS  8
#define MAXCPU 16

#define BAD_CTRL 1                  /* MXCSR or the x87 control word */
#define BAD_XMM  2
#define BAD_YMM  4
#define BAD_CPU  8
#define BAD_DIV 16

/* The layout XSAVE and FXSAVE write (Intel SDM vol. 1, 13.4). */
#define AT_FCW     0
#define AT_MXCSR  24
#define AT_XMM   160
#define AT_BV    512
#define AT_YMMH  576
#define FCW0    0x037Fu
#define MXCSR0  0x1F80u

struct area { uint8_t b[4096]; } __attribute__((aligned(64)));

static inline long nsi6(long n, long a1, long a2, long a3, long a4, long a5) {
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = 0;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static inline long nsi(long n, long a1, long a2, long a3) { return nsi6(n, a1, a2, a3, 0, 0); }

/* The parts of the state the kernel has switched on: 0 without XSAVE. */
static uint32_t parts(void) {
    uint32_t a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (!(c & (1u << 27)))          /* OSXSAVE */
        return 0;
    __asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    return a & 7;
}

static void clear(struct area *s) {
    for (unsigned i = 0; i < sizeof s->b; i += 8)
        *(volatile uint64_t *)(s->b + i) = 0;
}

static void save(struct area *s, uint32_t p) {
    clear(s);
    if (p)
        __asm__ volatile("xsave64 (%0)" :: "r"(s->b), "a"(p), "d"(0) : "memory");
    else
        __asm__ volatile("fxsave64 (%0)" :: "r"(s->b) : "memory");
}

static uint8_t sign(unsigned seed, unsigned i) { return (uint8_t)(seed * 37 + i * 5 + 1); }

/* The registers of `seed`: each byte its own value, and a rounding mode. */
static void load(struct area *s, uint32_t p, unsigned seed) {
    clear(s);
    *(volatile uint16_t *)(s->b + AT_FCW)   = (uint16_t)(FCW0 | (seed & 3) << 10);
    *(volatile uint32_t *)(s->b + AT_MXCSR) = MXCSR0 | (seed & 3) << 13;
    for (unsigned i = 0; i < 256; i++) {
        s->b[AT_XMM + i] = sign(seed, i);
        if (p & 4)
            s->b[AT_YMMH + i] = sign(seed + 100, i);
    }
    if (p) {
        *(volatile uint64_t *)(s->b + AT_BV) = p;
        __asm__ volatile("xrstor64 (%0)" :: "r"(s->b), "a"(p), "d"(0) : "memory");
    } else {
        __asm__ volatile("fxrstor64 (%0)" :: "r"(s->b) : "memory");
    }
}

/* Are the registers those of `seed`? -1: those of a new program. */
static int wrong(struct area *s, uint32_t p, int seed) {
    int bad = 0;
    unsigned rc = seed < 0 ? 0 : (unsigned)seed & 3;
    save(s, p);
    if (*(volatile uint16_t *)(s->b + AT_FCW) != (FCW0 | rc << 10) ||
        *(volatile uint32_t *)(s->b + AT_MXCSR) != (MXCSR0 | rc << 13))
        bad |= BAD_CTRL;
    for (unsigned i = 0; i < 256; i++) {
        if (s->b[AT_XMM + i] != (seed < 0 ? 0 : sign((unsigned)seed, i)))
            bad |= BAD_XMM;
        if ((p & 4) && s->b[AT_YMMH + i] != (seed < 0 ? 0 : sign((unsigned)seed + 100, i)))
            bad |= BAD_YMM;
    }
    return bad;
}

/* 1.0 / 3.0: inexact, so it raises #XM unless the exception is masked. */
static int divide(void) {
    uint64_t r;
    __asm__ volatile("cvtsi2sdq %1, %%xmm0\n\t"
                     "cvtsi2sdq %2, %%xmm1\n\t"
                     "divsd %%xmm1, %%xmm0\n\t"
                     "movq %%xmm0, %0"
                     : "=r"(r) : "r"(1L), "r"(3L));
    return r == 0x3FD5555555555555ull ? 0 : BAD_DIV;
}

__attribute__((noreturn)) static void leave(int code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}

static int status(long pid) {
    int st = -1;
    if (pid <= 0 || nsi(SYS_WAIT4, pid, (long)&st, 0) != pid)
        return -1;
    return st;
}

static void emit(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    unsigned n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
}

/* F2: from processor to processor, with company, and nothing changes. */
__attribute__((noreturn)) static void hopper(struct area *s, uint32_t p, unsigned me, int cpus) {
    int bad = 0;
    load(s, p, me);
    for (unsigned k = 0; k < HOPS && !bad; k++) {
        long cpu = (long)((me + k) % (unsigned)cpus);
        if (nsi(SYS_SCHED_CPU, 1, cpu, 0) != 0 || nsi(SYS_SCHED_CPU, 0, 0, 0) != cpu)
            bad |= BAD_CPU;
        for (volatile int i = 0; i < 1000000; i++) { }
        bad |= wrong(s, p, (int)me);
    }
    leave(bad);
}

struct job { uint32_t p; int seed; volatile int bad; volatile int alive; };

static void thread(long arg) {
    struct job *j = (struct job *)arg;
    struct area s;
    j->bad = wrong(&s, j->p, j->seed);
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
}

static int in_thread(struct area *s, uint32_t p, int seed) {
    uint8_t stack[16384] __attribute__((aligned(16)));
    struct job j = { p, seed, -1, 1 };
    load(s, p, (unsigned)seed);
    if (nsi6(SYS_THREAD_CREATE, (long)thread, (long)(stack + sizeof stack), (long)&j,
             0, (long)&j.alive) <= 0)
        return -1;
    while (j.alive)                         /* the kernel clears it at the thread's exit */
        nsi(SYS_YIELD, 0, 0, 0);
    return j.bad;
}

/* F6: what the handler and the program share. This program is one read-only
 * segment, so it is a page of its own at a fixed address. */
struct hand { volatile int runs, clean; uint32_t p; struct area s; };
#define HAND ((struct hand *)0x8E00000000ul)

__attribute__((noreturn, force_align_arg_pointer)) static void on_usr1(void) {
    int bad = wrong(&HAND->s, HAND->p, -1);     /* before anything else */
    HAND->clean += bad == 0;
    load(&HAND->s, HAND->p, 77);
    HAND->runs++;
    nsi(SYS_SIGRETURN, 0, 0, 0);
    for (;;) { }
}

/* A child signals this process while it only counts. 1: every value stayed,
 * 0: not, -1: the signal came before the values were loaded. */
static int interrupted(struct area *s, uint32_t p, int seed, long me) {
    int before = HAND->runs, ok = -1;
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        long t[2] = { 0, 100000000 };
        nsi(SYS_NANOSLEEP, (long)t, 0, 0);
        leave(nsi(SYS_KILL, me, SIGUSR1, 0) != 0);
    }
    load(s, p, (unsigned)seed);
    if (HAND->runs == before) {
        while (HAND->runs == before) { }
        ok = wrong(s, p, seed) == 0;
    }
    return status(pid) == 0 ? ok : 0;
}

__attribute__((noreturn, used)) void fpu_main(const uint64_t *sp) {
    struct area s;
    uline u;
    uint32_t p = parts();
    int bad = wrong(&s, p, -1);             /* first of all: nothing has touched them yet */
    if (sp[0] == 2)                         /* F5: started by execve below */
        leave(bad | divide());

    ul_init(&u);
    ul_s(&u, "PRADYOS_FPUST_F1 mxcsr="); ul_d(&u, *(volatile uint32_t *)(s.b + AT_MXCSR));
    ul_s(&u, " fcw="); ul_d(&u, *(volatile uint16_t *)(s.b + AT_FCW));
    ul_s(&u, " bad="); ul_d(&u, bad);
    ul_s(&u, " ymm="); ul_d(&u, (p & 4) != 0);
    emit(&u);

    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0)
        leave(divide());
    ul_init(&u);
    ul_s(&u, "PRADYOS_FPUST_F3 st="); ul_d(&u, status(pid));
    emit(&u);

    int cpus = 0, ok = 0;
    while (cpus < MAXCPU && nsi(SYS_SCHED_CPU, 1, cpus, 0) == 0)
        cpus++;
    nsi(SYS_SCHED_CPU, 2, 0, 0);
    long pids[PROCS];
    for (unsigned i = 0; i < PROCS; i++) {
        pids[i] = nsi(SYS_FORK, 0, 0, 0);
        if (pids[i] == 0)
            hopper(&s, p, i, cpus);
    }
    for (unsigned i = 0; i < PROCS; i++)
        ok += status(pids[i]) == 0;
    ul_init(&u);
    ul_s(&u, "PRADYOS_FPUST_F2 cpus="); ul_d(&u, cpus);
    ul_s(&u, " ok="); ul_d(&u, ok);
    emit(&u);

    int forks = 0, threads = 0;
    for (int i = 0; i < ROUNDS; i++) {
        load(&s, p, (unsigned)i + 20);
        pid = nsi(SYS_FORK, 0, 0, 0);
        if (pid == 0)
            leave(wrong(&s, p, i + 20));
        forks += status(pid) == 0;
        threads += in_thread(&s, p, i + 40) == 0;
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_FPUST_F4 fork="); ul_d(&u, forks);
    ul_s(&u, " thread="); ul_d(&u, threads);
    emit(&u);

    pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        static const char name[] = "/FPUSTATE.ELF";
        const char *argv[3] = { name, name, 0 };
        load(&s, p, 63);
        nsi(SYS_EXECVE, (long)name, (long)argv, 0);
        leave(99);
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_FPUST_F5 st="); ul_d(&u, status(pid));
    emit(&u);

    unsigned long act[3] = { (unsigned long)on_usr1, SA_SIGINFO, 0 };
    long me = nsi(SYS_GETPID, 0, 0, 0);
    int self = 0, async = 0;
    if (nsi6(SYS_MMAP, (long)HAND, sizeof *HAND, 3, 0x22, -1) == (long)HAND) {
        HAND->p = p;
        nsi(SYS_SIGACTION2, SIGUSR1, (long)act, 0);
        for (int i = 0; i < ROUNDS; i++) {
            load(&s, p, (unsigned)i + 60);
            nsi(SYS_KILL, me, SIGUSR1, 0);      /* runs before the call returns */
            self += wrong(&s, p, i + 60) == 0;
        }
        for (int i = 0, r; i < ROUNDS; i++) {
            while ((r = interrupted(&s, p, i + 80, me)) < 0) { }
            async += r;
        }
        ul_init(&u);
        ul_s(&u, "PRADYOS_FPUST_F6 self="); ul_d(&u, self);
        ul_s(&u, " async="); ul_d(&u, async);
        ul_s(&u, " clean="); ul_d(&u, HAND->runs >= 2 * ROUNDS && HAND->clean == HAND->runs);
        emit(&u);
    }
    leave(0);
}

__asm__(".text\n"
        ".globl _start\n"
        ".type _start, @function\n"
        "_start:\n"
        "    mov %rsp, %rdi\n"
        "    and $-16, %rsp\n"
        "    call fpu_main\n"
        "    ud2\n");
