/* user/guesttest.c -- DDR-1249 (C5.2): the monitor of gate smoke-guest, arms V1
 * to V11. user/guest.asm runs in the guest and does what it is asked to.
 * The image is one read-only segment, so every buffer is on the stack. */
#include "pradyos.h"
#include "../kernel/virt/vm.h"

#define NONE (-999999)
#define SIGKILL 9
#define PROT_RW 3
#define MAP_ANON 0x22
#define MAP_SHARED_ANON 0x21
#define MIB 0x100000L

#define nsi pradyos_syscall

/* The guest's commands, by their place in its table. */
enum { RING3 = 1, IRQS, TPR, PATTERN, FRESH, BEYOND, SPIN, FPU, PROBE, UPPER, TRIPLE, PROTECT };
#define G_MIB   24
#define PAT_AT  0x400000L
#define PAT_LEN 0x1000000L

struct ts { long s, ns; };
struct meminfo { unsigned long total, free, used; unsigned page, pad; };
struct part { const char *t; long v; };

extern const unsigned char guest_image[], guest_image_end[];
__asm__(".section .rodata\n"
        ".globl guest_image, guest_image_end\n"
        "guest_image: .incbin \"build/guest.bin\"\n"
        "guest_image_end:\n"
        ".text\n");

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
static long vm(long op, long h, const void *p, long len) {
    return nsi6(SYS_VM, op, h, (long)p, len, 0, 0);
}

static void say(const struct part *p, int parts) {
    char buf[240];
    long n = 0;
    for (int k = 0; k < parts; k++) {
        for (const char *t = p[k].t; *t && n < 210; t++)
            buf[n++] = *t;
        if (p[k].v == NONE)
            continue;
        unsigned long u = p[k].v < 0 ? 0UL - (unsigned long)p[k].v : (unsigned long)p[k].v;
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (p[k].v < 0)
            buf[n++] = '-';
        while (nd && n < 236)
            buf[n++] = d[--nd];
    }
    buf[n++] = ' ';
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}
#define SAY(...) do { const struct part p_[] = { __VA_ARGS__ }; \
                      say(p_, (int)(sizeof p_ / sizeof p_[0])); } while (0)

static long ms(void) {
    struct ts t = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)&t, 0);
    return t.s * 1000 + t.ns / 1000000;
}
static void nap(long n) {
    struct ts t = { n / 1000, n % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}
static long child_code(long pid) {
    int st = -1;
    return nsi(SYS_WAIT4, pid, (long)&st, 0) == pid ? st : -1;
}
static long free_pages(void) {
    struct meminfo m = { 0, 0, 0, 0, 0 };
    nsi(SYS_MEMINFO, (long)&m, 0, 0);
    return (long)m.free;
}

struct guest {
    long h;
    int  irq;                   /* goes in with the next run */
    int  wants;                 /* it stands on the IN for a command */
    int  n, len;
    unsigned rep[40];           /* what it reported since the command */
    char text[80];
    int  paged;                 /* it cannot start in real mode here */
    struct vm_run r;
};
static void turn_init(struct vm_run *r) {
    r->irq = -1;
    r->ms = 8000;               /* a guest that hangs ends the arm, not the boot */
    r->answer = 0;
}

/* Run until it reports, asks for a command, or something else happens. */
static long step(struct guest *g, unsigned command) {
    for (;;) {
        turn_init(&g->r);
        g->r.irq = g->irq;
        g->r.answer = command;
        g->irq = -1;
        long rc = vm(VM_RUN, g->h, &g->r, 0);
        if (rc)
            return rc;
        if (g->r.why != VM_X_IO)
            return 100 + (long)g->r.why;
        if (g->r.in && g->r.port == 0xF3) {
            g->wants = 1;
            return 1;
        }
        if (!g->r.in && g->r.port == 0x3F8 && g->len < 79) {
            g->text[g->len++] = (char)g->r.data;
        } else if (!g->r.in && g->r.port == 0xF2 && g->n < 40) {
            g->rep[g->n++] = g->r.data;
            return 0;
        } else {
            return 98;
        }
    }
}
/* Give it a command and run to the next one. 1, or how it ended otherwise. */
static long go(struct guest *g, unsigned command) {
    g->n = 0;
    long r;
    while ((r = step(g, command)) == 0) { }
    return r;
}

/* Bytes in or out, 1 MiB at a time. The last result, or the first refusal. */
static long copy(long h, long op, long at, const void *p, long len) {
    long r = 0;
    for (long k = 0; k < len; k += MIB) {
        const struct vm_copy c = { (unsigned long)(at + k), (unsigned long)p + (unsigned long)k,
                                   (unsigned long)(len - k < MIB ? len - k : MIB) };
        r = vm(op, h, &c, 0);
        if (r < 0)
            return r;
    }
    return r;
}
/* 64-bit mode with the first GiB mapped, where the guest would be by itself. */
static long set_long_mode(struct guest *g) {
    unsigned long t[512];
    long r = 0;
    for (int level = 0; level < 3; level++) {
        for (int k = 0; k < 512; k++)
            t[k] = level == 2 ? (unsigned long)k << 21 | 0x87 : 0;
        if (level < 2)
            t[0] = 0x11007UL + 0x1000UL * (unsigned long)level;
        r |= copy(g->h, VM_WRITE, 0x10000 + 0x1000 * level, t, 4096);
    }
    struct vm_state s;
    r |= vm(VM_GET, g->h, &s, 0);
    const struct vm_seg data = { 0x10, 0xC93, 0xFFFFFFFF, 0 };
    s.cs = (struct vm_seg){ 0x08, 0xA9B, 0xFFFFFFFF, 0 };
    s.ds = s.es = s.ss = data;
    s.cr0 = 0x80000013;                                 /* PG, ET, MP, PE */
    s.cr3 = 0x10000;
    s.cr4 = 0x620;                                      /* PAE, SSE */
    s.efer = 0x501;                                     /* LME, LMA, SCE */
    s.rip = *(const unsigned *)(guest_image + 4);
    return r | vm(VM_SET, g->h, &s, 0);
}
static long boot(struct guest *g) {
    g->irq = -1;
    g->len = g->n = g->wants = 0;
    g->h = vm(VM_CREATE, 0, 0, G_MIB);
    if (g->h < 0)
        return g->h;
    struct vm_info i = { 0, 0, 0, 0 };
    vm(VM_INFO, 0, &i, 0);
    g->paged = (int)i.paged;
    long r = copy(g->h, VM_WRITE, 0x7C00, guest_image, guest_image_end - guest_image);
    if (r == 0 && g->paged)
        r = set_long_mode(g);
    return r ? r : go(g, 0);
}
static int same(const char *a, const char *b, int n) {
    for (int k = 0; k < n; k++)
        if (a[k] != b[k])
            return 0;
    return !b[n];
}

static void rules(void) {
    struct vm_info i = { 0, 0, 0, 0 };
    long r = vm(VM_INFO, 0, &i, 0);
    SAY({"PRADYOS_VM_V1 r=", r}, {" kind=", i.kind}, {" mib=", i.max_mib}, {" free=", i.free},
        {" paged=", i.paged});
    SAY({"PRADYOS_VM_V1 none=", vm(VM_CREATE, 0, 0, 0)}, {" big=", vm(VM_CREATE, 0, 0, 129)},
        {" op=", vm(0, 0, 0, 0)}, {" op9=", vm(9, 0, 0, 0)}, {" ptr=", vm(VM_INFO, 0, (void *)0x1000, 0)},
        {" h=", vm(VM_DESTROY, 77, 0, 0)}, {" neg=", vm(VM_DESTROY, -5, 0, 0)});

    long h[4], bad = 0;
    for (int k = 0; k < 4; k++) {
        h[k] = vm(VM_CREATE, 0, 0, 1);
        bad |= h[k] < 0;
    }
    long five = vm(VM_CREATE, 0, 0, 1);
    for (int k = 1; k < 4; k++)
        bad |= vm(VM_DESTROY, h[k], 0, 0) != 0;
    long again = vm(VM_CREATE, 0, 0, 1);                /* in h[1]'s slot */
    long old = vm(VM_DESTROY, h[1], 0, 0);
    bad |= again % 4 != h[1] % 4 || vm(VM_DESTROY, again, 0, 0) != 0;
    SAY({"PRADYOS_VM_V1 four=", !bad}, {" five=", five}, {" old=", old});

    /* Another process, still root; then one that is not. */
    struct vm_state s;
    struct vm_run run;
    turn_init(&run);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        const struct vm_copy c = { 0, (unsigned long)&s, 8 };
        long ok = vm(VM_DESTROY, h[0], 0, 0) == -9 && vm(VM_GET, h[0], &s, 0) == -9 &&
                  vm(VM_READ, h[0], &c, 0) == -9 && vm(VM_RUN, h[0], &run, 0) == -9;
        ok |= (nsi(SYS_SETRESUID, 1000, 1000, 1000) == 0) << 1;
        long refused = 1;
        for (long op = VM_INFO; op <= VM_RUN; op++)
            refused &= vm(op, h[0], &s, 1) == -1;
        nsi(SYS_EXIT, ok | refused << 2, 0, 0);
    }
    SAY({"PRADYOS_VM_V1 other=", child_code(pid)});

    char b[16];
    const struct vm_copy over = { MIB - 8, (unsigned long)b, 16 }, past = { 1UL << 63, (unsigned long)b, 8 },
                         large = { 0, (unsigned long)b, MIB + 1 }, wild = { 0, 0x1000, 8 };
    r = vm(VM_READ, h[0], &over, 0);
    long p = vm(VM_WRITE, h[0], &past, 0), l = vm(VM_READ, h[0], &large, 0);
    run.irq = 31;
    long low = vm(VM_RUN, h[0], &run, 0);
    SAY({"PRADYOS_VM_V1 over=", r}, {" past=", p}, {" large=", l}, {" wild=", vm(VM_WRITE, h[0], &wild, 0)},
        {" irq=", low}, {" run=", vm(VM_RUN, h[0], (void *)0x1000, 0)}, {" gone=", vm(VM_DESTROY, h[0], 0, 0)});
}

/* 50 interrupts, vectors 0x40 .. 0x4F round and round. */
static void interrupts(struct guest *g) {
    int sent = 1;
    long two = 0, r;
    g->n = 0;
    r = step(g, IRQS);
    g->irq = 0x40;                                      /* it has them off now */
    while (r == 0 || r == 100 + VM_X_HLT) {
        r = step(g, 0);
        if (g->n == 2 && !two) {                        /* still off: a second has no room */
            two = NONE;
            struct vm_run t;
            turn_init(&t);
            t.irq = 0x41;
            if (g->r.waiting)
                two = vm(VM_RUN, g->h, &t, 0);
        }
        if (r == 100 + VM_X_HLT && !g->r.waiting && sent < 50)
            g->irq = 0x40 + sent++ % 16;
    }
    unsigned char log[64];
    long rd = copy(g->h, VM_READ, 0x15000, log, 64), good = 0;
    while (good < 50 && log[good] == 0x40 + good % 16)
        good++;
    SAY({"PRADYOS_VM_V3 r=", r}, {" off=", g->rep[1]}, {" first=", g->rep[2]}, {" all=", g->rep[3]},
        {" order=", good}, {" end=", log[50]}, {" two=", two}, {" rd=", rd});

    g->n = 0;
    r = step(g, TPR);
    g->irq = 0x55;              /* one class below: QEMU lets the same class through */
    while (r == 0) {
        r = step(g, 0);
        if (g->n == 2) {                                /* QEMU 8.2.2 ends when the guest does this */
            struct vm_state s;
            vm(VM_GET, g->h, &s, 0);
            s.cr8 = 0;
            vm(VM_SET, g->h, &s, 0);
        }
    }
    SAY({"PRADYOS_VM_V3 tpr=", r}, {" held=", g->rep[1]}, {" then=", g->rep[2]});
}

static void memory(struct guest *g) {
    long r = go(g, PATTERN);
    unsigned long *b = (unsigned long *)nsi6(SYS_MMAP, 0, MIB, PROT_RW, MAP_ANON, -1, 0);
    long wrong = 0, pages = 0;
    for (long at = PAT_AT; at < PAT_AT + PAT_LEN; at += MIB) {
        pages += copy(g->h, VM_READ, at, b, MIB);
        for (long k = 0; k < MIB / 8; k++)
            wrong += b[k] != (unsigned long)(PAT_AT + (at - PAT_AT) / 8 + k) * 0x9E3779B97F4A7C15UL;
    }
    const long zeros = copy(g->h, VM_READ, 0x1400000, b, MIB);
    long sum = 0;
    for (long k = 0; k < MIB / 8; k++)
        sum |= (long)b[k];
    long f = go(g, FRESH);
    SAY({"PRADYOS_VM_V4 r=", r}, {" pages=", pages}, {" wrong=", wrong}, {" none=", zeros},
        {" zero=", sum == 0}, {" fresh=", f == 1 ? (long)g->rep[0] : f});
    nsi(SYS_MUNMAP, (long)b, MIB, 0);
}

/* The guest changes every SSE and x87 register between two of this program's
 * instructions; with AVX on, the upper halves count too. */
static void registers(struct guest *g) {
    unsigned a = 1, c = 0;
    __asm__ volatile("cpuid" : "+a"(a), "+c"(c) :: "ebx", "edx");
    int avx = (c >> 27 & 1) && (c >> 28 & 1);
    unsigned char in[512] __attribute__((aligned(32))), out[512] __attribute__((aligned(32)));
    for (int k = 0; k < 512; k++) {
        in[k] = (unsigned char)(k * 37 + 11);
        out[k] = 0;
    }
    int st = 0;
    long r = 1;
    g->n = 0;
    /* One system call at a time, with every register loaded before each. */
    for (int turns = 0; turns < 60 && g->n < 2; turns++) {
        turn_init(&g->r);
        g->r.answer = FPU;
        long rc = SYS_VM;
        register long r10 __asm__("r10") = 0;
        const long two = 2;
        if (avx)
            __asm__ volatile("vmovdqa 0(%[i]), %%ymm0; vmovdqa 32(%[i]), %%ymm1; vmovdqa 64(%[i]), %%ymm7;"
                             "vmovdqa 96(%[i]), %%ymm15" :: [i] "r"(in)
                             : "xmm0", "xmm1", "xmm7", "xmm15");
        else
            __asm__ volatile("movdqa 0(%[i]), %%xmm0; movdqa 32(%[i]), %%xmm1; movdqa 64(%[i]), %%xmm7;"
                             "movdqa 96(%[i]), %%xmm15" :: [i] "r"(in)
                             : "xmm0", "xmm1", "xmm7", "xmm15");
        __asm__ volatile("fninit; fildq %[two]; syscall; fistpl %[st]"
                         : "+a"(rc), [st] "=m"(st)
                         : [two] "m"(two), "D"((long)VM_RUN), "S"(g->h), "d"(&g->r), "r"(r10)
                         : "rcx", "r11", "memory");
        if (avx)
            __asm__ volatile("vmovdqa %%ymm0, 0(%[o]); vmovdqa %%ymm1, 32(%[o]); vmovdqa %%ymm7, 64(%[o]);"
                             "vmovdqa %%ymm15, 96(%[o])" :: [o] "r"(out) : "memory");
        else
            __asm__ volatile("movdqa %%xmm0, 0(%[o]); movdqa %%xmm1, 32(%[o]); movdqa %%xmm7, 64(%[o]);"
                             "movdqa %%xmm15, 96(%[o])" :: [o] "r"(out) : "memory");
        for (int k = 0; k < 128; k++)
            if ((avx || k % 32 < 16) && in[k] != out[k])
                r = 0;
        if (rc || st != 2)
            r = 0;
        if (g->r.why == VM_X_IO && !g->r.in && g->r.port == 0xF2)
            g->rep[g->n++] = g->r.data;
    }
    long e = step(g, 0);
    SAY({"PRADYOS_VM_V7 mine=", r}, {" its=", g->rep[0]}, {" x87=", g->rep[1]}, {" end=", e});
    SAY({"[vm] avx=", avx});
    if (avx) {
        e = go(g, UPPER);
        SAY({"PRADYOS_VM_V7 upper r=", e}, {" xcr0=", g->rep[0]}, {" avx=", g->rep[1]}, {" set=", g->rep[2]});
    }
}

static void privileged(struct guest *g) {
    static const unsigned char want[18] = { 13, 13, 13, 13, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 13, 6, 0 };
    long r = go(g, PROBE), bad = -1;
    for (int k = 17; k >= 0; k--)
        if (g->rep[k] != want[k] && k != 14)            /* RDTSCP: QEMU lets it run (5.1) */
            bad = k;
    SAY({"PRADYOS_VM_V8 r=", r}, {" n=", g->n}, {" bad=", bad}, {" got=", bad < 0 ? 0 : (long)g->rep[bad]},
        {" efer=", g->rep[18]}, {" kgs=", g->rep[19]}, {" ecx=", g->rep[20]}, {" edx=", g->rep[21]},
        {" svm=", g->rep[22]}, {" sig=", g->rep[23]});
    SAY({"[vm] rdtscp=", g->rep[14]});
}

static void endings(struct guest *g) {
    long r = go(g, BEYOND);
    SAY({"PRADYOS_VM_V5 r=", r}, {" addr=", (long)g->r.addr});
    vm(VM_DESTROY, g->h, 0, 0);

    long b = boot(g);
    r = go(g, PROTECT);
    SAY({"PRADYOS_VM_V12 boot=", b}, {" r=", r}, {" code=", (long)g->r.code});
    vm(VM_DESTROY, g->h, 0, 0);

    b = boot(g);
    r = go(g, TRIPLE);
    struct vm_state s;
    vm(VM_GET, g->h, &s, 0);
    s.cr0 |= 0x20000000;                                /* NW without CD: refused */
    s.fpu[24] = s.fpu[25] = s.fpu[26] = s.fpu[27] = 0xFF;
    long set = vm(VM_SET, g->h, &s, 0);
    g->n = 0;
    long f = step(g, 0), code = (long)g->r.code;
    vm(VM_GET, g->h, &s, 0);
    SAY({"PRADYOS_VM_V9 boot=", b}, {" triple=", r}, {" set=", set}, {" bad=", f}, {" code=", code},
        {" mxcsr=", s.fpu[26] | s.fpu[27]});
    vm(VM_DESTROY, g->h, 0, 0);
}

/* A guest that never lets go, beside a process that counts; then a process
 * that is killed while its guest does the same. */
static void loops(struct guest *g) {
    volatile long *shared = (volatile long *)nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED_ANON, -1, 0);
    long b = boot(g);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0)
        for (;;)
            shared[0]++;
    struct vm_run t;
    turn_init(&t);
    t.ms = 300;
    t.answer = SPIN;
    long c0 = shared[0], t0 = ms(), r = vm(VM_RUN, g->h, &t, 0), took = ms() - t0, c1 = shared[0];
    nsi(SYS_KILL, pid, SIGKILL, 0);
    child_code(pid);
    vm(VM_DESTROY, g->h, 0, 0);
    SAY({"PRADYOS_VM_V6 boot=", b}, {" r=", r}, {" why=", t.why}, {" time=", took >= 300 && took < 600},
        {" other=", c1 - c0 > 1000});
    SAY({"[vm] V6 ms=", took}, {" count=", c1 - c0});

    long before = free_pages();
    pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        shared[1] = boot(g) == 1 && go(g, PATTERN) == 1;
        shared[2] = free_pages();
        turn_init(&t);
        t.ms = 0;
        t.answer = SPIN;
        shared[3] = 1;
        vm(VM_RUN, g->h, &t, 0);
        nsi(SYS_EXIT, 1, 0, 0);
    }
    for (int k = 0; k < 600 && !shared[3]; k++)
        nap(50);
    nap(200);
    t0 = ms();
    long kr = nsi(SYS_KILL, pid, SIGKILL, 0);
    child_code(pid);
    took = ms() - t0;
    long after = free_pages();
    struct vm_info i = { 0, 0, 0, 0 };
    vm(VM_INFO, 0, &i, 0);
    SAY({"PRADYOS_VM_V10 ran=", shared[1]}, {" had=", before - shared[2] >= 3840}, {" kill=", kr},
        {" quick=", took < 500}, {" back=", before - after < 256}, {" free=", i.free});
    SAY({"[vm] V10 ms=", took}, {" pages=", before - after}, {" had=", before - shared[2]});
}

__attribute__((noreturn, force_align_arg_pointer, used)) void guest_main(void) {
    struct guest g;
    struct vm_state s;
    if (vm(VM_INFO, 0, 0, 0) == -19) {
        SAY({"PRADYOS_VM_V11 make=", vm(VM_CREATE, 0, 0, 1)}, {" get=", vm(VM_GET, 1, &s, 0)},
            {" op=", vm(99, 0, 0, 0)});
        nsi(SYS_EXIT, 0, 0, 0);
    }
    rules();

    /* So that the machine's free pages are not all zero. */
    unsigned long *d = (unsigned long *)nsi6(SYS_MMAP, 0, 32 * MIB, PROT_RW, MAP_ANON, -1, 0);
    for (long k = 0; k < 32 * MIB / 8; k += 8)
        d[k] = ~0UL;
    nsi(SYS_MUNMAP, (long)d, 32 * MIB, 0);

    /* As a boot sector: it runs, or it is refused. */
    static const char text[] = "guest: real mode\r\nguest: 64-bit mode\r\n";
    long real = vm(VM_CREATE, 0, 0, G_MIB);
    g.h = real;
    g.irq = -1;
    g.len = g.n = 0;
    copy(real, VM_WRITE, 0x7C00, guest_image, guest_image_end - guest_image);
    real = go(&g, 0);
    const long said = real == 1 && same(g.text, text, g.len);
    vm(VM_DESTROY, g.h, 0, 0);
    long t0 = ms(), r = boot(&g);
    SAY({"PRADYOS_VM_V2 r=", r}, {" text=", same(g.text, g.paged ? text + 18 : text, g.len)},
        {" real=", real}, {" said=", said});
    SAY({"[vm] boot ms=", ms() - t0}, {" why=", g.r.why}, {" code=", (long)g.r.code}, {" len=", g.len});
    r = go(&g, RING3);
    SAY({"PRADYOS_VM_V2 ring3=", r}, {" call=", g.rep[0]}, {" hlt=", g.rep[1]});
    interrupts(&g);
    memory(&g);
    registers(&g);
    privileged(&g);
    endings(&g);
    loops(&g);
    SAY({"PRADYOS_VM_DONE", NONE});
    nsi(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call guest_main\n"
        "  ud2\n");
