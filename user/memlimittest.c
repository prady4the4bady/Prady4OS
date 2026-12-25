/* user/memlimittest.c -- DDR-1225 P5b (C3.2): a group's memory limit, gate
 * smoke-memlimit. P (this process, uid 0, rooted on the FAT disk) is in no group.
 * Each arm is a new child that joins a group of its own; answers travel in a
 * shared page or in the exit status, and P prints every line. The same program is
 * on the disk as /MEMLIM.ELF: started with an argument, it ends with the number of
 * pages its group is charged for, which is all M5 needs from it.
 * The image is one read-only segment, so every buffer is mapped or on the stack. */
#include "pradyos.h"

#define O_RDONLY   0
#define O_RDWR     0x2
#define O_CREAT    0x40
#define WNOHANG    1
#define PROT_R     1
#define PROT_RW    3
#define SHARED     0x01
#define PRIVATE    0x02
#define ANON_SHR   0x21
#define ANON_PRV   0x22
#define HUGE_PRV   0x40022
#define EAGAIN_    (-11)
#define ENOMEM_    (-12)
#define NONE       (-999999)

#define PG         4096L
#define GIB        (1L << 30)
#define ARENA      0x8800000000L          /* where the kernel looks at a hint */
#define LIMIT      300L                   /* pages, the group of most arms    */
#define WIDE       700L                   /* the group of the huge page       */
#define AREAS      27
#define THREADS    20

#define nsi pradyos_syscall

enum { VAL, LOW, THEN, OVER, FULL, OUT, BACK, FILE_, HUGE_, AREA, THR, KID,
       C_THR, C_PIPE, C_EP, C_SHM, C_MAP, C_FSHR, C_RING, C_WIN, C_SIZE, C_BACK,
       SAME, BIG, KBACK, GROW, NOPAGE, ALIVE, UP, END, FA, RA, FT, RT, FK, RK, WORDS };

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

/* One line of "text value" pairs, written with one write. */
struct line { char b[240]; long n; };

static void add(struct line *l, const char *s, long v) {
    while (*s && l->n < 200)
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
    add(&l, "MEMLIMTEST FAIL: ", NONE);
    add(&l, why, v);
    put(&l);
    quit(1);
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static long kid(void) {
    long p = nsi(SYS_FORK, 0, 0, 0);
    if (p < 0)
        fail("fork ", p);
    return p;
}

/* The exit status of pid, which must end within a minute. */
static long ended(long pid) {
    int st = 0;
    for (int i = 0; i < 6000; i++) {
        long r = nsi(SYS_WAIT4, pid, (long)&st, WNOHANG);
        if (r == pid)
            return st;
        if (r != EAGAIN_)
            fail("wait ", r);
        nap(10);
    }
    fail("still there ", pid);
}

/* Waits up to 10 s for *p to reach n. */
static void until(volatile long *p, long n) {
    for (int i = 0; i < 1000 && *p < n; i++)
        nap(10);
    if (*p < n)
        fail("not ready ", *p);
}

static void join(long pages) {
    long r = nsi(SYS_RGROUP, 0, pages * PG, 0);
    if (r != 0)
        fail("rgroup ", r);
}

static long map(long pages) {
    return nsi6(SYS_MMAP, 0, pages * PG, PROT_RW, ANON_PRV, -1, 0);
}

static long must(const char *what, long r) {
    if (r < 0)
        fail(what, r);
    return r;
}

static void unmap(long at, long pages) {
    must("munmap ", nsi(SYS_MUNMAP, at, pages * PG, 0));
}

/* What n neighbouring pages cost (§13.3). */
static long cost(long n) {
    return n + n / 256 + 4;
}

/* The pages the group has left: the cost of the largest mapping it accepts.
 * That is exact but for two cases the arms stay away from: fewer than 5 pages
 * (0 here), and the one number the cost leaves out for each 256 pages. */
static long room(void) {
    long lo = 0, hi = 1000;
    while (hi - lo > 1) {
        long n = (lo + hi) / 2, p = map(n);
        if (p >= 0) {
            unmap(p, n);
            lo = n;
        } else if (p == ENOMEM_) {
            hi = n;
        } else {
            fail("map ", p);
        }
    }
    return lo ? cost(lo) : 0;
}

/* The room, once it is `want` again. Threads and processes are freed a little
 * after they have ended; 3 s are the most this waits. */
static long settle(long want) {
    long r = room();
    for (int i = 0; i < 300 && r != want; i++) {
        nap(10);
        r = room();
    }
    return r;
}

/* Takes pages until exactly `left` are left. */
static void leave(long left) {
    long n = room() - left - 4;
    if (n < 1 || n > 255)
        fail("leave ", n);
    must("fill ", map(n));
}

static long free_pages(void) {
    struct { unsigned long total, free, used; unsigned size, pad; } mi;
    must("meminfo ", nsi(SYS_MEMINFO, (long)&mi, 0, 0));
    return (long)mi.free;
}

static long file(const char *path, long flags) {
    return must("open ", nsi(SYS_OPEN, (long)path, flags, 0644));
}

/* Writes one byte in each page from..to below `at`. */
__attribute__((noinline)) static void touch(char *at, long from, long to) {
    for (long i = from; i <= to; i++)
        *(volatile char *)(at - i * PG) = 1;
}

/* A thread or child that only exists until it is told to end. */
static void linger(volatile long *w) {
    __atomic_add_fetch(&w[UP], 1, __ATOMIC_ACQ_REL);
    for (int i = 0; i < 3000 && w[END] == 0; i++)
        nap(10);
}

__attribute__((noreturn, force_align_arg_pointer))
static void thr(long arg) {
    linger((volatile long *)arg);
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

static void start(volatile long *w, long stk, long n) {
    w[UP] = w[END] = 0;
    for (long i = 0; i < n; i++)
        must("thread ", nsi6(SYS_THREAD_CREATE, (long)thr, stk + (i + 1) * PG, (long)w, 0, 0, 0));
    until(&w[UP], n);
}

/* M0: calls that are refused, and one that is not after them. */
static void refusals(volatile long *w) {
    static const long bad[4] = { 1, 4095, (1L << 40) + 1, -1 };
    for (int i = 0; i < 4; i++)
        w[VAL] += nsi(SYS_RGROUP, 0, bad[i], 0) == -22;
    w[LOW] = nsi(SYS_RGROUP, 0, PG, 0);
    w[THEN] = nsi(SYS_RGROUP, 0, LIMIT * PG, 0);
}

/* M1: a full group, and what a mapping costs. */
static void full(volatile long *w) {
    join(LIMIT);
    long r = room(), n = r - 4, a = must("fill ", map(n)), p = map(1);
    w[OVER] = p < 0 ? p : 0;
    w[FULL] = 1;
    until(&w[OUT], 1);
    unmap(a, n);
    w[BACK] = room() == r;
    long fd = file("/MLFILE.BIN", O_RDONLY);
    must("map file ", nsi6(SYS_MMAP, 0, 16 * PG, PROT_R, PRIVATE, fd, 0));
    w[FILE_] = r - room();
}

static void huge(volatile long *w) {
    join(WIDE);
    long r = room();
    must("map huge ", nsi6(SYS_MMAP, 0, 512 * PG, PROT_RW, HUGE_PRV, -1, 0));
    w[HUGE_] = r - room();
}

/* M2: is what the machine lost no more than what the group was charged? Other
 * programs take and give pages meanwhile, so five tries, and one is enough. */
static long within(volatile long *w, int f, int r) {
    return w[f] > 0 && w[f] <= w[r];
}

static void against(volatile long *w) {
    join(LIMIT);
    long r = room();
    for (int t = 0; t < 5 && !within(w, FA, RA); t++) {
        long at[AREAS], f = free_pages();
        /* From the second GiB on: in the first, the kernel places the others. */
        for (long i = 0; i < AREAS; i++)
            at[i] = must("area ", nsi6(SYS_MMAP, ARENA + (i + 2) * GIB - 512 * PG, PG,
                                       PROT_RW, ANON_PRV, -1, 0));
        w[FA] = f - free_pages();
        w[RA] = r - room();
        for (int i = 0; i < AREAS; i++)
            unmap(at[i], 1);
    }
    w[AREA] = within(w, FA, RA);

    long stk = must("stacks ", map(THREADS));
    r = room();
    for (int t = 0; t < 5 && !within(w, FT, RT); t++) {
        long f = free_pages();
        start(w, stk, THREADS);
        w[FT] = f - free_pages();
        w[RT] = r - room();
        w[END] = 1;
        settle(r);
    }
    w[THR] = within(w, FT, RT);
    unmap(stk, THREADS);

    r = room();
    for (int t = 0; t < 5 && !within(w, FK, RK); t++) {
        w[UP] = w[END] = 0;
        long f = free_pages(), k = kid();
        if (k == 0) {
            linger(w);
            quit(0);
        }
        until(&w[UP], 1);
        w[FK] = f - free_pages();
        w[RK] = r - room();
        w[END] = 1;
        ended(k);
        settle(r);
    }
    w[KID] = within(w, FK, RK);
}

/* The pages taken since *r, which moves on. */
static long took(long *r) {
    long was = *r;
    *r = room();
    return was - *r;
}

/* M3: the price of one of each. */
static void prices(volatile long *w) {
    join(LIMIT);
    long stk = must("stack ", map(1)), first = room(), r = first;
    start(w, stk, 1);
    w[C_THR] = took(&r);
    w[END] = 1;
    r = settle(first);

    int p[2];
    must("pipe ", nsi(SYS_PIPE, (long)p, 0, 0));
    w[C_PIPE] = took(&r);
    long ep = must("epoll ", nsi(SYS_EPOLL_CREATE, 1, 0, 0));
    w[C_EP] = took(&r);
    nsi(SYS_CLOSE, p[0], 0, 0);
    nsi(SYS_CLOSE, p[1], 0, 0);
    nsi(SYS_CLOSE, ep, 0, 0);
    r = room();

    long fd = must("shm ", nsi(SYS_SHM_OPEN, 1, O_RDWR, 0));     /* SHM_ANON */
    must("size ", nsi(SYS_FTRUNCATE, fd, 64 * PG, 0));
    w[C_SHM] = took(&r);
    long m = must("map shm ", nsi6(SYS_MMAP, 0, 64 * PG, PROT_RW, SHARED, fd, 0));
    w[C_MAP] = took(&r);
    unmap(m, 64);
    nsi(SYS_CLOSE, fd, 0, 0);
    r = room();

    fd = file("/MLFILE.BIN", O_RDWR);
    m = must("map file shared ", nsi6(SYS_MMAP, 0, 16 * PG, PROT_RW, SHARED, fd, 0));
    w[C_FSHR] = took(&r);
    unmap(m, 16);
    nsi(SYS_CLOSE, fd, 0, 0);
    r = room();

    must("ring ", nsi(SYS_IO_URING_SETUP, 8, 0, 0));
    w[C_RING] = took(&r);

    long before = r, id = must("window ", nsi(SYS_SURFACE_CREATE, 100, 100, 0));
    w[C_WIN] = took(&r);
    must("resize ", nsi(SYS_SURFACE_RESIZE, id, 200, 200));
    w[C_SIZE] = before - room();
    must("close window ", nsi(SYS_SURFACE_CLOSE, id, 0, 0));
    w[C_BACK] = room() == first - 5;
}

/* M4: a child costs what its parent has. */
static void forks(volatile long *w) {
    join(LIMIT);
    long r = room();
    w[UP] = w[END] = 0;
    long k = kid();
    if (k == 0) {
        linger(w);
        quit(0);
    }
    until(&w[UP], 1);
    w[SAME] = r - room() == LIMIT - r;
    w[END] = 1;
    ended(k);
    long back = settle(r) == r;
    long a = must("fill ", map(150));
    k = nsi(SYS_FORK, 0, 0, 0);
    if (k == 0)
        quit(0);
    w[BIG] = k < 0 ? k : 0;
    if (k > 0)
        ended(k);
    unmap(a, 150);
    w[KBACK] = back && settle(r) == r;
}

/* M5: what execve needs for /MEMLIM.ELF: its file, and the new image. */
struct need { long buf, image; };

static struct need exec_need(void) {
    struct { unsigned char id[16]; unsigned short type, mach; unsigned ver;
             unsigned long entry, phoff, shoff; unsigned flags;
             unsigned short ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } eh;
    struct { unsigned type, flags; unsigned long off, va, pa, filesz, memsz, align; } ph;
    long fd = file("/MEMLIM.ELF", O_RDONLY);
    long size = must("size of file ", nsi(SYS_LSEEK, fd, 0, 2));
    struct need n = { 1, 13 + 8 };
    while (n.buf * PG < size)
        n.buf *= 2;
    nsi(SYS_LSEEK, fd, 0, 0);
    if (nsi(SYS_READ, fd, (long)&eh, sizeof eh) != (long)sizeof eh || eh.phentsize != sizeof ph)
        fail("header ", size);
    for (int i = 0; i < eh.phnum; i++) {
        nsi(SYS_LSEEK, fd, (long)(eh.phoff + (unsigned long)i * sizeof ph), 0);
        if (nsi(SYS_READ, fd, (long)&ph, sizeof ph) != (long)sizeof ph)
            fail("segment ", i);
        if (ph.type == 1 && ph.memsz)
            n.image += cost((long)(((ph.va + ph.memsz + 4095) >> 12) - (ph.va >> 12)));
    }
    nsi(SYS_CLOSE, fd, 0, 0);
    return n;
}

__attribute__((noreturn)) static void exec_with(long left) {
    static const char *const av[] = { "MEMLIM", "count", 0 };
    static const char *const ev[] = { 0 };
    join(LIMIT);
    leave(left);
    quit(nsi(SYS_EXECVE, (long)"/MEMLIM.ELF", (long)av, (long)ev));
}

/* M6: stack pages, one by one and when there is none left. */
static void stack(volatile long *w) {
    char *at = (char *)__builtin_frame_address(0);
    join(LIMIT);
    touch(at, 1, 30);
    long r = room();
    touch(at, 31, 50);
    w[GROW] = r - room();
}

static void no_page(volatile long *w) {
    char *at = (char *)__builtin_frame_address(0);
    join(LIMIT);
    leave(0);
    w[NOPAGE] = 1;
    touch(at, 40, 40);
    w[ALIVE] = 1;
}

/* Runs one arm in a child of its own. */
static void arm(void (*f)(volatile long *), volatile long *w) {
    long p = kid();
    if (p == 0) {
        f(w);
        quit(0);
    }
    long st = ended(p);
    if (st != 0)
        fail("arm ended with ", st);
}

__attribute__((noreturn)) static void tests(void) {
    long m = must("page ", nsi6(SYS_MMAP, 0, PG, PROT_RW, ANON_SHR, -1, 0));
    volatile long *w = (volatile long *)m;
    struct line l;
    l.n = 0;
    for (int i = 0; i < WORDS; i++)
        w[i] = 0;

    long fd = file("/MLFILE.BIN", O_CREAT | O_RDWR), b = must("buffer ", map(16));
    if (nsi(SYS_WRITE, fd, b, 16 * PG) != 16 * PG || nsi(SYS_FSYNC, fd, 0, 0) != 0)
        fail("write ", fd);
    nsi(SYS_CLOSE, fd, 0, 0);
    unmap(b, 16);

    arm(refusals, w);
    add(&l, "PRADYOS_ML_M0 val=", w[VAL]);
    add(&l, " low=", w[LOW]);
    add(&l, " then=", w[THEN]);
    put(&l);

    long p = kid();
    if (p == 0) {
        full(w);
        quit(0);
    }
    until(&w[FULL], 1);
    unmap(must("outside ", map(256)), 256);
    w[OUT] = 1;
    if (ended(p) != 0)
        fail("full ", p);
    arm(huge, w);
    add(&l, "PRADYOS_ML_M1 over=", w[OVER]);
    add(&l, " out=", w[OUT]);
    add(&l, " back=", w[BACK]);
    add(&l, " file=", w[FILE_]);
    add(&l, " huge=", w[HUGE_]);
    put(&l);

    arm(against, w);
    add(&l, "[ml] machine/charged: area ", w[FA]);
    add(&l, "/", w[RA]);
    add(&l, " threads ", w[FT]);
    add(&l, "/", w[RT]);
    add(&l, " child ", w[FK]);
    add(&l, "/", w[RK]);
    put(&l);
    add(&l, "PRADYOS_ML_M2 area=", w[AREA]);
    add(&l, " thr=", w[THR]);
    add(&l, " kid=", w[KID]);
    put(&l);

    arm(prices, w);
    add(&l, "PRADYOS_ML_M3 thr=", w[C_THR]);
    add(&l, " pipe=", w[C_PIPE]);
    add(&l, " ep=", w[C_EP]);
    add(&l, " shm=", w[C_SHM]);
    add(&l, " map=", w[C_MAP]);
    add(&l, " fshr=", w[C_FSHR]);
    add(&l, " ring=", w[C_RING]);
    add(&l, " win=", w[C_WIN]);
    add(&l, " size=", w[C_SIZE]);
    add(&l, " back=", w[C_BACK]);
    put(&l);

    arm(forks, w);
    add(&l, "PRADYOS_ML_M4 same=", w[SAME]);
    add(&l, " big=", w[BIG]);
    add(&l, " back=", w[KBACK]);
    put(&l);

    struct need n = exec_need();
    p = kid();
    if (p == 0)
        exec_with(n.buf + n.image - 1);
    long miss = ended(p);
    p = kid();
    if (p == 0)
        exec_with(n.buf + n.image);
    long used = ended(p);
    add(&l, "[ml] exec: file ", n.buf);
    add(&l, " image ", n.image);
    add(&l, " afterwards ", used);
    put(&l);
    add(&l, "PRADYOS_ML_M5 miss=", miss);
    add(&l, " fit=", used >= 0);
    add(&l, " back=", used == n.image + 10);
    put(&l);

    arm(stack, w);
    p = kid();
    if (p == 0) {
        no_page(w);
        quit(0);
    }
    long st = ended(p);
    add(&l, "PRADYOS_ML_M6 grow=", w[GROW]);
    add(&l, " dead=", w[NOPAGE] == 1 && w[ALIVE] == 0 && st == -1);
    put(&l);
    add(&l, "PRADYOS_ML_DONE", NONE);
    put(&l);
    quit(0);
}

/* argc at sp[0]. The kernel starts a program with argc 1, P's execve with 2. */
__attribute__((noreturn, used)) static void ml_main(const long *sp) {
    if (sp[0] > 1)
        quit(LIMIT - room());
    tests();
}

/* argc must be read before any prologue runs (DDR-823); the stub aligns RSP. */
__asm__(".text\n"
        ".globl _start\n"
        ".type _start, @function\n"
        "_start:\n"
        "    mov %rsp, %rdi\n"
        "    and $-16, %rsp\n"
        "    call ml_main\n"
        "    ud2\n");
