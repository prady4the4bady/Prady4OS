/* user/porttest.c: a program looks at the kernel on another processor (DDR-1260 P4, 6.4). One line
 * per arm; every number that decides it is measured here. No writable globals: the program is one
 * read-only piece, so what processes and handlers share is in mapped pages. */
#include "arch_user.h"
#include "sha256.h"
#include "uline.h"

#define SYS_GETPID       2
#define SYS_YIELD        3
#define SYS_EXIT         4
#define SYS_READ         5
#define SYS_WRITE        6
#define SYS_OPEN         7
#define SYS_CLOSE        8
#define SYS_MMAP        12
#define SYS_MUNMAP      13
#define SYS_FORK        15
#define SYS_WAIT4       16
#define SYS_PIPE        17
#define SYS_SIGACTION   22
#define SYS_KILL        23
#define SYS_SIGRETURN   24
#define SYS_SET_TLS     27
#define SYS_UNLINK      68
#define SYS_POWEROFF    69
#define SYS_REBOOT      70
#define SYS_MEMINFO     74
#define SYS_THREAD_CREATE 110
#define SYS_THREAD_EXIT 111
#define SYS_FUTEX      117
#define SYS_CLOCK_GETTIME 120
#define SYS_NANOSLEEP  121
#define SYS_SYNC       127

#define SHARED   0x21                                     /* MAP_SHARED | MAP_ANONYMOUS */
#define PRIVATE  0x22
#define EFAULT   (-14)
#define ENOSYS   (-38)
#define SIGKILL  9
#define SIGUSR1  10
#define FLAG_VA  0x8E00000000ul                           /* the handler finds its page here */
#define CLOCK_VA 0x00007FFFFFF00000ul

static long nsi(long n, long a, long b, long c) { return sys6(n, a, b, c, 0, 0, 0); }

struct ts { long s, ns; };
static long mono(void) {
    struct ts t = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)&t, 0);
    return t.s * 1000000000l + t.ns;
}
static void nap(long ms) {
    struct ts t = { ms / 1000, ms % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}
static unsigned long in_ms(unsigned long ms) { return counter() + counter_rate() / 1000 * ms; }

static void *page(long flags, long bytes) {
    long p = sys6(SYS_MMAP, 0, bytes, 3, flags, -1, 0);
    return p > 0 ? (void *)p : 0;
}

/* The end of child `pid`: its exit code, or -999 if there is none after 20 seconds. */
static long end_of(long pid) {
    int st = 0;
    for (int i = 0; i < 2000; i++) {
        long r = nsi(SYS_WAIT4, pid, (long)&st, 1);
        if (r == pid)
            return st;
        nap(10);
    }
    return -999;
}

static void say(const char *arm, long ok, long a, long b, long c) {
    uline u;
    ul_init(&u);
    ul_s(&u, "[port] ");
    ul_s(&u, arm);
    ul_s(&u, " ok=");
    ul_d(&u, ok);
    ul_s(&u, " .");
    if (!ok) {
        ul_s(&u, " a=");
        ul_d(&u, a);
        ul_s(&u, " b=");
        ul_d(&u, b);
        ul_s(&u, " c=");
        ul_d(&u, c);
    }
    ul_c(&u, '\n');
    const char *s = ul_end(&u);
    long n = 0;
    while (s[n])
        n++;
    nsi(SYS_WRITE, 1, (long)s, n);
}

static long s1_call(void) {
    long pid = -1, none = 0;
    long a = regs_call(SYS_GETPID, &pid), b = regs_call(191, &none);
    long ok = a && b && pid == nsi(SYS_GETPID, 0, 0, 0) && none == ENOSYS;
    say("S1 call", ok, a, b, none);
    return ok;
}

static long s2_fork(void) {
    volatile long *own = page(PRIVATE, 4096), *both = page(SHARED, 4096);
    if (!own || !both) {
        say("S2 fork", 0, -1, 0, 0);
        return 0;
    }
    long mark = 77;                                       /* lives in a register or on the stack */
    __asm__ volatile("" : "+r"(mark));
    own[0] = 1;
    long pid = nsi(SYS_FORK, 99, 98, 97);                 /* not 0: the child's 0 must come from the kernel */
    if (pid == 0) {
        both[0] = own[0] == 1 && mark == 77;
        own[0] = 2;
        both[1] = own[0];
        while (!both[2])
            nap(1);
        both[3] = own[0];                                 /* the parent wrote 3 in the meantime */
        nsi(SYS_EXIT, 42, 0, 0);
    }
    for (int i = 0; i < 2000 && !both[1]; i++)
        nap(1);
    long seen = own[0];
    own[0] = 3;
    both[2] = 1;
    long st = end_of(pid);
    long ok = pid > 0 && both[0] == 1 && both[1] == 2 && seen == 1 && both[3] == 2 && own[0] == 3 && st == 42;
    say("S2 fork", ok, seen, both[3], st);
    nsi(SYS_MUNMAP, (long)own, 4096, 0);
    nsi(SYS_MUNMAP, (long)both, 4096, 0);
    return ok;
}

/* Two programs wait for each other in loops without a system call. */
static long s3_slice(void) {
    volatile long *w = page(SHARED, 4096);
    if (!w)
        return 0;
    long pid = nsi(SYS_FORK, 0, 0, 0);
    unsigned long until = in_ms(5000);
    long me = pid == 0, i = 0;
    for (; i < 10; i++) {
        while (w[0] != 2 * i + me && counter() < until)
            ;
        if (w[0] != 2 * i + me)
            break;
        w[0] = w[0] + 1;
    }
    if (pid == 0)
        nsi(SYS_EXIT, i, 0, 0);
    long st = end_of(pid), ok = i == 10 && st == 10;
    say("S3 slice", ok, i, st, w[0]);
    nsi(SYS_MUNMAP, (long)w, 4096, 0);
    return ok;
}

static void on_signal(long sig) {
    volatile int *flag = (volatile int *)FLAG_VA;
    flag[1] = (int)sig;
    flag[2]++;
    flag[0] = 1;
    nsi(SYS_SIGRETURN, 0, 0, 0);
}

static long s4_signal(void) {
    volatile int *flag = (volatile int *)sys6(SYS_MMAP, FLAG_VA, 4096, 3, SHARED, -1, 0);
    if ((unsigned long)flag != FLAG_VA) {
        say("S4 signal", 0, (long)flag, 0, 0);
        return 0;
    }
    nsi(SYS_SIGACTION, SIGUSR1, (long)on_signal, 0);
    long me = nsi(SYS_GETPID, 0, 0, 0), pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        while (!flag[3])                                  /* the registers are loaded */
            nap(1);
        nap(20);
        nsi(SYS_KILL, me, SIGUSR1, 0);
        nsi(SYS_EXIT, 0, 0, 0);
    }
    long same = regs_wait(flag), n = flag[2] == 1 && flag[1] == SIGUSR1;
    end_of(pid);
    pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0)
        for (;;)
            ;
    nap(30);
    long k = nsi(SYS_KILL, pid, SIGKILL, 0), st = end_of(pid);
    nsi(SYS_SIGACTION, SIGUSR1, 0, 0);
    nsi(SYS_MUNMAP, FLAG_VA, 4096, 0);
    long ok = same && n && k == 0 && st == -1;
    say("S4 signal", ok, same, n, st);
    return ok;
}

static long s5_fp(void) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    unsigned long until = in_ms(200);
    long r = fp_hold(pid ? 0x1111000000400003ul : 0x222200000080000Cul, until);
    if (pid == 0)
        nsi(SYS_EXIT, r, 0, 0);
    long st = end_of(pid), ok = r == 1 && st == 1;
    say("S5 fp", ok, r, st, 0);
    return ok;
}

/* A child that must not live through its act. */
static long ends(int act) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        volatile long x = 0;
        switch (act) {
        case 0: x = *(volatile long *)KERNEL_TEXT; break;
        case 1: *(volatile int *)(unsigned long)ends = 0; break;
        case 2: {
            void (*f)(void) = (void (*)(void))(unsigned long)&x;
            f();
            break;
        }
        case 3: {
            volatile long *none = (volatile long *)0;
            __asm__ volatile("" : "+r"(none));
            x = *none;
            break;
        }
        case 4: privileged(); break;
        case 5: x = *(volatile long *)(KERNEL_TEXT | 0xFFFF000000000000ul); break;
        case 6: *(volatile long *)KERNEL_TEXT = 1; break;
        default: {                                        /* past the end of the stack */
            char *at = (char *)&x;
            for (long i = 0; i < 9l * 1024 * 1024; i += 4096)
                *(volatile char *)(at - i) = 1;
        }
        }
        nsi(SYS_EXIT, 5, 0, 0);
    }
    return end_of(pid) == -1;
}

static long s6_wall(void) {
    long good = 0;
    for (int i = 0; i < 7; i++)
        good |= ends(i) << i;
    say("S6 wall", good == 0x7F, good, 0, 0);
    return good == 0x7F;
}

static long s7_pointer(void) {
    int fd[2] = { -1, -1 };
    nsi(SYS_PIPE, (long)fd, 0, 0);
    char *one = (char *)sys6(SYS_MMAP, FLAG_VA, 4096, 3, PRIVATE, -1, 0);   /* nothing behind it */
    if ((unsigned long)one != FLAG_VA) {
        say("S7 pointer", 0, (long)one, 0, 0);
        return 0;
    }
    one[0] = 1;
    long bad = 0;
    bad |= (nsi(SYS_WRITE, fd[1], KERNEL_TEXT, 8) != EFAULT) << 0;
    bad |= (nsi(SYS_WRITE, fd[1], 0x9999999000l, 8) != EFAULT) << 1;
    bad |= (nsi(SYS_WRITE, fd[1], (long)one + 4092, 8) != EFAULT) << 2;
    bad |= (nsi(SYS_WRITE, fd[1], -4096l, 8) != EFAULT) << 3;
    bad |= (nsi(SYS_MEMINFO, KERNEL_TEXT, 0, 0) != EFAULT) << 4;
    bad |= (nsi(SYS_MEMINFO, (long)s7_pointer, 0, 0) != EFAULT) << 5;
    bad |= (nsi(SYS_MEMINFO, (long)one + 4092, 0, 0) != EFAULT) << 6;
    bad |= (nsi(SYS_MEMINFO, (long)one + 4000, 0, 0) != 0) << 7;
    say("S7 pointer", bad == 0, bad, 0, 0);
    nsi(SYS_CLOSE, fd[0], 0, 0);
    nsi(SYS_CLOSE, fd[1], 0, 0);
    nsi(SYS_MUNMAP, (long)one, 4096, 0);
    return bad == 0;
}

struct shared {
    volatile int turn, tid;
    volatile long wrong, seen;
};
#define THREAD_TLS 0xA700000000ul                         /* the kernel takes 512 GiB and above */
#define MAIN_TLS   0xB600000000ul

static void thread_main(struct shared *s) {
    for (int i = 0; i < 50; i++) {
        while (s->turn != 1)
            sys6(SYS_FUTEX, (long)&s->turn, 0, 0, 0, 0, 0);
        if (thread_pointer() != THREAD_TLS)
            s->wrong++;
        s->seen++;
        s->turn = 0;
        sys6(SYS_FUTEX, (long)&s->turn, 1, 1, 0, 0, 0);
    }
    for (volatile int i = 0; i < 1000; i++)
        ;
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
}

static long s8_thread(void) {
    struct shared *s = page(PRIVATE, 4096);
    char *stack = page(PRIVATE, 65536);
    if (!s || !stack)
        return 0;
    nsi(SYS_SET_TLS, MAIN_TLS, 0, 0);
    s->tid = 1;
    long t = sys6(SYS_THREAD_CREATE, (long)thread_main, (long)stack + 65536, (long)s, THREAD_TLS, (long)&s->tid, 0);
    long wrong = 0, until = mono() + 10000000000l;
    for (int i = 0; i < 50 && t > 0 && mono() < until; i++) {
        s->turn = 1;
        sys6(SYS_FUTEX, (long)&s->turn, 1, 1, 0, 0, 0);
        while (s->turn != 0 && mono() < until) {
            struct ts w = { 0, 100000000 };
            sys6(SYS_FUTEX, (long)&s->turn, 0, 1, (long)&w, 0, 0);
        }
        wrong += thread_pointer() != MAIN_TLS;
    }
    while (t > 0 && s->tid && mono() < until)
        nap(1);
    long ok = t > 0 && s->seen == 50 && !s->wrong && !wrong && !s->tid;
    say("S8 thread", ok, t, s->seen, s->wrong * 1000 + wrong);
    nsi(SYS_MUNMAP, (long)s, 4096, 0);
    nsi(SYS_MUNMAP, (long)stack, 65536, 0);
    return ok;
}

struct clock_page {                                       /* kernel/vdso/vdso_page.h */
    volatile unsigned long wall;
    volatile unsigned seq, mult;
    volatile unsigned long base, ns, real;
    volatile unsigned shift;
};
static long clock_page(void) {
    const struct clock_page *c = (const struct clock_page *)CLOCK_VA;
    for (;;) {
        unsigned a = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
        unsigned long base = c->base, ns = c->ns, mult = c->mult, now = counter();
        unsigned shift = c->shift;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!(a & 1) && c->seq == a)
            return (long)(ns + (unsigned long)(((unsigned __int128)(now - base) * mult) >> shift));
    }
}

/* Up to five sleeps: a machine that stops for a moment makes one of them long, not all. A sleep
 * that ends too early is wrong every time. */
static long s9_time(void) {
    long k1 = 0, p1 = 0, real = 0, early = 0, good = 0;
    for (int i = 0; i < 5 && !good; i++) {
        unsigned long c0 = counter();
        long k0 = mono(), p0 = clock_page();
        nap(100);
        p1 = clock_page() - p0;
        k1 = mono() - k0;
        real = (long)((counter() - c0) * 1000000 / counter_rate() * 1000);
        early += k1 < 100000000;
        good = k1 < 500000000 && p1 >= 99000000 && p1 <= k1 && k1 <= real + 1000000 &&
               k1 >= real - real / 20 - 1000000;
    }
    say("S9 time", good && !early, k1, p1, real);
    return good && !early;
}

#define BYTES 100000l
static long s10_pipe(void) {
    int fd[2] = { -1, -1 };
    nsi(SYS_PIPE, (long)fd, 0, 0);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    unsigned char b[700];
    if (pid == 0) {
        nsi(SYS_CLOSE, fd[0], 0, 0);
        long at = 0;
        while (at < BYTES) {
            long n = BYTES - at < (long)sizeof b ? BYTES - at : (long)sizeof b;
            for (long i = 0; i < n; i++)
                b[i] = (unsigned char)((at + i) * 7 + ((at + i) >> 8));
            for (long done = 0; done < n;) {
                long w = nsi(SYS_WRITE, fd[1], (long)b + done, n - done);
                if (w <= 0)
                    nsi(SYS_EXIT, 1, 0, 0);
                done += w;
            }
            at += n;
            if (at % 7000 == 0)
                nap(1);                                   /* now the reader waits */
        }
        nsi(SYS_EXIT, 0, 0, 0);
    }
    nsi(SYS_CLOSE, fd[1], 0, 0);
    long at = 0, bad = 0, r;
    nap(20);                                              /* now the writer waits */
    while ((r = nsi(SYS_READ, fd[0], (long)b, sizeof b)) > 0)
        for (long i = 0; i < r; i++, at++)
            bad += b[i] != (unsigned char)(at * 7 + (at >> 8));
    nsi(SYS_CLOSE, fd[0], 0, 0);
    long st = end_of(pid), ok = at == BYTES && !bad && r == 0 && st == 0;
    say("S10 pipe", ok, at, bad, st);
    return ok;
}

/* The compiler must believe that all of b is used: without that it kept two bytes of it, and this
 * recursion needed 24 KB (mutant AB10 passed). *low: the lowest address reached. */
static __attribute__((noinline)) long deep(long n, unsigned long *low) {
    char b[4096], *p = b;
    __asm__ volatile("" : "+r"(p) :: "memory");
    p[0] = (char)n;
    p[4095] = (char)(n + 1);
    if ((unsigned long)p < *low)
        *low = (unsigned long)p;
    long r = n ? deep(n - 1, low) : 0;
    __asm__ volatile("" ::: "memory");
    return r + (p[0] == (char)n && p[4095] == (char)(n + 1));
}
static long s11_stack(void) {
    unsigned long here = 0, low = ~0ul;
    __asm__ volatile("" : "+r"(here));
    long n = deep(499, &low), past = ends(7), used = (long)((unsigned long)&here - low);
    long ok = n == 500 && past && used >= 499l * 4096;    /* 2 MiB of the 8 */
    say("S11 stack", ok, n, past, used);
    return ok;
}

struct memory { unsigned long total, free, used; unsigned size, pad; };
static long free_pages(void) {
    struct memory m = { 0, 0, 0, 0, 0 };
    nsi(SYS_MEMINFO, (long)&m, 0, 0);
    return (long)m.free;
}

static long all(void) {
    long ok = s2_fork();
    ok &= s3_slice();
    ok &= s4_signal();
    ok &= s5_fp();
    ok &= s6_wall();
    ok &= s7_pointer();
    ok &= s8_thread();
    ok &= s9_time();
    ok &= s10_pipe();
    return ok & s11_stack();
}

/* ---- P5, 7.5: with the argument "disk", as a process with the operator's rights ------------------ */

static int same(const char *a, const char *b) {
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}

/* tools/ci/portcheck.py made the file and knows its SHA-256. */
static void hash(const char *arm, const char *path) {
    char buf[4096];
    unsigned char sum[32];
    sha256_ctx c;
    long fd = nsi(SYS_OPEN, (long)path, 0, 0), n, total = 0;
    sha256_init(&c);
    while (fd >= 0 && (n = nsi(SYS_READ, fd, (long)buf, sizeof buf)) > 0) {
        sha256_update(&c, buf, (uint64_t)n);
        total += n;
    }
    sha256_final(&c, sum);
    uline u;
    ul_init(&u);
    ul_s(&u, "[port] ");
    ul_s(&u, arm);
    ul_s(&u, " fd=");
    ul_d(&u, fd);
    ul_s(&u, " bytes=");
    ul_d(&u, total);
    ul_s(&u, " sha256=");
    for (int i = 0; i < 32; i++) {
        ul_c(&u, "0123456789abcdef"[sum[i] >> 4]);
        ul_c(&u, "0123456789abcdef"[sum[i] & 15]);
    }
    ul_s(&u, " .\n");
    const char *s = ul_end(&u);
    for (n = 0; s[n]; n++)
        ;
    nsi(SYS_WRITE, 1, (long)s, n);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* The shell may not switch the machine off. It creates a file, and this program does it. */
static int asked(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0)
        return 0;
    nsi(SYS_CLOSE, fd, 0, 0);
    nsi(SYS_UNLINK, (long)path, 0, 0);
    nsi(SYS_SYNC, 0, 0, 0);
    return 1;
}
static void disk(void) {
    hash("T2 sfs", "/HOST.BIN");
    hash("T3 fat", "/fat/A long file name.bin");
    for (;;) {
        if (asked("/GO.RESTART"))
            nsi(SYS_REBOOT, 0, 0, 0);
        if (asked("/GO.OFF"))
            nsi(SYS_POWEROFF, 0, 0, 0);
        nap(100);
    }
}

__attribute__((noreturn, used)) void program(long *sp);  /* from _start in arch_user.h */
void program(long *sp) {
    const char *arg = sp[0] > 1 ? (const char *)sp[2] : "";
    if (same(arg, "disk"))
        disk();
    if (arg[0] == 'x')                                   /* T7: this is the exit code */
        nsi(SYS_EXIT, arg[1] - '0', 0, 0);
    long ok = s1_call();
    ok &= all();                                          /* fills the kernel's stores of small objects */
    nap(300);
    long before = free_pages();
    ok &= all();
    long after = 0;
    for (int i = 0; i < 100; i++) {                       /* ended threads are taken away a little later */
        after = free_pages();
        if (after >= before)
            break;
        nap(30);
    }
    say("S12 back", after >= before, before, after, 0);
    ok &= after >= before;
    say("done", ok, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;)
        ;
}
