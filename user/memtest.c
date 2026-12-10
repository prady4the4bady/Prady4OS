/* user/memtest.c -- DDR-1190 A1.11, Amendment 2: C2.1 P1b probe, gate
 * smoke-mempressure.
 *
 * Swap-outs come from memory pressure (reclaim, A2.2), onto the type-0x82
 * partition that SWAP_PROBE_SWAPON switches on (A2.5). MAIN is sovereign: it
 * switches swap on, then runs each arm that must end in its own process.
 *   A  a child maps (free frames + 16 MiB) of anonymous memory, writes a
 *      pattern to every page and reads every page back.
 *   B  slots in use are above 0 while A's child lives and 0 once it is reaped.
 *   C2 right after B, before J: SWAP_PROBE_SCAN reads every disk slot; none
 *      may start with the marker, and at least 1,000 must be written (A2.17).
 *   J  a child maps in shrinking sizes until swap is full, writing the marker
 *      into each page as it maps it (A2.16); then it grows its stack below its
 *      frame, a fault-time allocation that fails below the floor, so it is
 *      killed (V4, A2.11, A2.13). Slots return to 0 and a second child still
 *      maps, writes and reads 1 MiB. The lowest free-frame count a user
 *      allocation left during J must sit between 496 and 2047: the floor held,
 *      and J reached it (A2.19).
 *   D  an shm segment shared with an idle child keeps cross-process writes
 *      through A's pressure (shm pages are never evicted).
 *   K  the vDSO clock still advances in an idle child after A's pressure.
 *   M  a reader thread on CPU 1 never sees a frame reused after evictions on
 *      CPU 0 (the TLB shootdown), and reads during the evictions (A2.16).
 *
 * Each page starts with the marker, so the scans can look for plaintext on
 * the disk: C2 in the kernel between A and J, and the gate's host-side check
 * of the raw partition at rest (arm C), which covers J's slots.
 *
 * The probe REPORTS and the gate JUDGES (DDR-1020). Each line is ONE write(2)
 * (DDR-1056). Freestanding, no writable globals (user.ld). */
#include "uline.h"

#define SYS_GETPID      2
#define SYS_YIELD       3
#define SYS_KILL       23
#define SYS_EXIT        4
#define SYS_WRITE       6
#define SYS_MMAP       12
#define SYS_FORK       15
#define SYS_WAIT4      16
#define SYS_MEMINFO    74
#define SYS_MUNMAP     13
#define SYS_THREAD_CREATE 110
#define SYS_THREAD_EXIT   111
#define SYS_FUTEX     117          /* DDR-1190 A6.8 arm I9 */
#define SYS_SCHED_CPU 118
#define SYS_SHMGET    112
#define SYS_SHMAT     113
#define SYS_NANOSLEEP 121
#define SYS_PSI       124          /* DDR-1188 A8 M3: res 2 = memory */
#define IPC_PRIVATE     0
#define VDSO_USER_VA  0x00007FFFFFF00000L
#define SHM_PAGES       4
#define SYS_SWAP_PROBE 125

#define SP_SWAPON   8
#define SP_INUSE    9
#define SP_EVICT    0
#define SP_COUNT    4
#define SP_WATCH    10
#define SP_SCAN     11
#define SP_MINFREE  12
#define SP_STATE    5
#define SYS_MEM_SOFTLIMIT 129      /* DDR-1190 A4.4 */
#define SYS_MLOCK     130          /* DDR-1190 A5.3 */
#define SYS_MUNLOCK   131
#define SYS_MPROTECT   97
#define H_N   16L                  /* A5.4: pages in L and in U */
#define H_LIM 8L                   /* A5.4: the holder's soft limit, pages */
#define E_NOMEM  (-12L)
#define E_BUSY   (-16L)
#define E_INVAL  (-22L)
#define E_AGAIN  (-11L)
#define G_N   1024L                /* A4.5: pages per G child */
#define G_L   128L                 /* A4.5: G1's soft limit, pages */
#define G_X   256L                 /* A4.5: pressure past the low mark */
#define G_LOW 2048L                /* SWAP_WMARK_LOW */

#define PROT_READ   1
#define PROT_WRITE  2
#define PROT_EXEC   4
#define MAP_SHARED  0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED   0x10
#define MAP_ANON    0x20
#define MAP_HUGETLB 0x40000        /* DDR-1190 A6.2 */
#define SP_HUGE     13             /* SWAP_PROBE_HUGE: 2 = aligned PS leaf */
#define HUGE        0x200000L
#define SYS_READ    5
#define SYS_CLOSE   8
#define SYS_PIPE   17

#define PG          4096L
#define CHUNK_PAGES 2048L                 /* 8 MiB per mmap: 64 regions is the cap */
#define EXTRA_PAGES 4096L                 /* + 16 MiB over the free frames */

struct meminfo {
    unsigned long total_pages, free_pages, used_pages;
    unsigned int  page_size, pad;
};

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
static inline long nsi(long n, long a1, long a2, long a3) { return nsi6(n, a1, a2, a3, 0, 0, 0); }
static inline long sp(long op, long va, long len) { return nsi(SYS_SWAP_PROBE, op, va, len); }

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void emit(uline *u) {
    const char *l = ul_end(u);
    nsi(SYS_WRITE, 1, (long)l, slen(l));
}
static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* The marker is built on the stack, so it is in no page of the ELF image. */
static void mark(char m[16]) {
    const char s[16] = { 'P','R','A','D','Y','O','S','-','M','E','M','P','A','T','!',0 };
    for (int i = 0; i < 16; i++) m[i] = s[i];
}

static unsigned long word(long page, long j) {
    return 0x9E3779B97F4A7C15ul ^ ((unsigned long)page << 20) ^ (unsigned long)j;
}

struct ts { long sec, nsec; };
static void nap_ms(long ms) {
    struct ts t = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}

/* Arm A, in the child. Exit status 0 only when every page reads back.
 * DDR-1188 A8 M6.5: with shm (`hold`), the child stays alive after its report
 * until MAIN has read Y and Y0: word 4 = 1 says done, word 5 releases it. */
static void arm_a_child(volatile long *hold) {
    /* DDR-1190 A6.4 I6: one 2 MiB huge page, written before the fill and
     * checked after the readback, so reclaim ran over a PS leaf. */
    long hp = nsi6(SYS_MMAP, 0, HUGE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_HUGETLB, -1, 0);
    int hok = !(hp < 0 && hp > -4096);
    if (hok) {
        /* A6.9: page 0's words each look like a present, user, accessed PTE
         * (bits 0, 2, 5). A walker that took the PS entry for a page-table
         * pointer would read page 0 as PTEs and clear bit 5 (M24h). */
        for (long j = 0; j < PG / 8; j++)
            ((volatile unsigned long *)hp)[j] = word(0, j) | 0x25;
        for (long o = PG; o < HUGE; o += PG)
            ((volatile unsigned long *)(hp + o))[1] = word(o / PG, 77);
    }
    struct meminfo mi;
    mi.free_pages = 0;
    nsi(SYS_MEMINFO, (long)&mi, 0, 0);
    long want = (long)mi.free_pages + EXTRA_PAGES;
    long base[64];
    long nchunk = 0, pages = 0, mapfail = 0;
    while (pages < want && nchunk < 64) {
        long n = want - pages < CHUNK_PAGES ? want - pages : CHUNK_PAGES;
        long p = nsi6(SYS_MMAP, 0, n * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p < 0 && p > -4096) { mapfail = p; break; }
        base[nchunk++] = p;
        pages += n;
    }
    char m[16];
    mark(m);
    for (long i = 0; i < pages; i++) {
        volatile unsigned long *w = (volatile unsigned long *)
            (base[i / CHUNK_PAGES] + (i % CHUNK_PAGES) * PG);
        volatile char *c = (volatile char *)w;
        for (int k = 0; k < 16; k++) c[k] = m[k];
        for (long j = 2; j < PG / 8; j++) w[j] = word(i, j);
    }
    long inuse = sp(SP_INUSE, 0, 0);
    long bad = 0;
    for (long i = 0; i < pages; i++) {
        volatile unsigned long *w = (volatile unsigned long *)
            (base[i / CHUNK_PAGES] + (i % CHUNK_PAGES) * PG);
        volatile char *c = (volatile char *)w;
        int ok = 1;
        for (int k = 0; k < 16; k++) if (c[k] != m[k]) ok = 0;
        for (long j = 2; j < PG / 8 && ok; j++) if (w[j] != word(i, j)) ok = 0;
        if (!ok) bad++;
    }
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_A free="); ul_d(&u, (long)mi.free_pages);
    ul_s(&u, " want="); ul_d(&u, want);
    ul_s(&u, " pages="); ul_d(&u, pages);
    ul_s(&u, " mapfail="); ul_d(&u, mapfail);
    ul_s(&u, " inuse="); ul_d(&u, inuse);
    ul_s(&u, " bad="); ul_d(&u, bad);
    ul_c(&u, '\n'); emit(&u);
    long hbad = 0, hs = -1;
    if (hok) {
        for (long j = 0; j < PG / 8; j++)
            if (((volatile unsigned long *)hp)[j] != (word(0, j) | 0x25)) hbad++;
        for (long o = PG; o < HUGE; o += PG)
            if (((volatile unsigned long *)(hp + o))[1] != word(o / PG, 77)) hbad++;
        hs = sp(SP_HUGE, hp, 0);
        nsi(SYS_MUNMAP, hp, HUGE, 0);    /* M24e is I4's alone: no leak here */
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I6 mapped="); ul_d(&u, hok);
    ul_s(&u, " state="); ul_d(&u, hs);
    ul_s(&u, " bad="); ul_d(&u, hbad);
    ul_c(&u, '\n'); emit(&u);
    if (hold) {
        hold[4] = 1;
        for (long i = 0; i < 3000 && !hold[5]; i++)   /* at most 30 s */
            nap_ms(10);
        if (!hold[5])
            hold[6] = 1;        /* M6.6: timed out; written before the exit's release */
    }
    nsi(SYS_EXIT, (bad == 0 && mapfail == 0 && pages == want && inuse > 0) ? 0 : 1, 0, 0);
}

/* Arm J, in the child (A2.13): fill memory and swap, show the store is full,
 * then force an allocation at fault time by growing the stack. Expected to be
 * killed there (V4). `slots` is the partition's slot count. */
static void arm_j_child(long slots) {
    /* A2.13: 8 MiB, 1 MiB, 64 KiB, then 4 KiB mappings, each size until
     * refused. Stopping short of VM_AREA_MAX (64) regions shows the last
     * refusal was memory, not the region table. */
    static const long sizes[4] = { CHUNK_PAGES, 256, 16, 1 };
    long nregion = 0, npage = 0, last = 0;
    char m[16];
    mark(m);
    /* DDR-1190 A4.9: the calls after the fill (the INUSE probe, the report)
     * run deeper than the loop. Write that stack now, while frames are free:
     * a page still shared with the parent since fork is copied here, not at
     * the floor. The only allocation at the floor is then the growth below. */
    volatile char *top = (volatile char *)__builtin_frame_address(0);
    for (long k = 1; k <= 8; k++)
        top[-k * 512] = 0;
    for (int z = 0; z < 4; z++)
        for (;;) {
            long p = nsi6(SYS_MMAP, 0, sizes[z] * PG, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p < 0 && p > -4096) { last = p; break; }
            /* A2.16: mark each page now, so the pages later chunks evict carry
             * the marker and arm C's at-rest scan covers J's slots. */
            for (long i = 0; i < sizes[z]; i++) {
                volatile char *q = (volatile char *)(p + i * PG);
                for (int k = 0; k < 16; k++) q[k] = m[k];
            }
            nregion++;
            npage += sizes[z];
        }
    long nchunk = nregion;
    long inuse = sp(SP_INUSE, 0, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_J regions="); ul_d(&u, nchunk);
    ul_s(&u, " pages="); ul_d(&u, npage);
    ul_s(&u, " last="); ul_d(&u, last);
    ul_s(&u, " full="); ul_d(&u, inuse == slots);
    ul_s(&u, " memref="); ul_d(&u, nchunk < 64);
    ul_c(&u, '\n'); emit(&u);
    /* 256 KiB below this frame: vmm_stack_fault needs fresh frames. */
    volatile char *fp = (volatile char *)__builtin_frame_address(0);
    for (long k = 1; k <= 64; k++)
        fp[-k * PG] = (char)k;
    nsi(SYS_WRITE, 1, (long)"PRADYOS_MEM_J SURVIVED\n", 23);
    nsi(SYS_EXIT, 0, 0, 0);
}

/* After J: a small process still runs. */
static void arm_j2_child(long unused) {
    (void)unused;
    long n = 256;
    long p = nsi6(SYS_MMAP, 0, n * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    long ok = !(p < 0 && p > -4096);
    for (long i = 0; ok && i < n; i++) ((volatile unsigned long *)(p + i * PG))[3] = word(i, 3);
    for (long i = 0; ok && i < n; i++)
        if (((volatile unsigned long *)(p + i * PG))[3] != word(i, 3)) ok = 0;
    nsi(SYS_EXIT, ok ? 0 : 1, 0, 0);
}

static long run_child(void (*fn)(long), long arg, int *status) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        fn(arg);
        for (;;) { }
    }
    *status = -1;
    long w = nsi(SYS_WAIT4, pid, (long)status, 0);
    return w == pid;
}


/* DDR-1190 A6.4 arm I: MAP_HUGETLB, I0 to I5 and I7 to I9, in one child before arm A. */
static long free_frames(void) {
    struct meminfo mi;
    mi.free_pages = 0;
    nsi(SYS_MEMINFO, (long)&mi, 0, 0);
    return (long)mi.free_pages;
}
static long huge_map(long len, long prot, long flags) {
    return nsi6(SYS_MMAP, 0, len, prot, MAP_PRIVATE | MAP_ANON | MAP_HUGETLB | flags, -1, 0);
}
static int is_err(long r) { return r < 0 && r > -4096; }

/* I4's grandchild: map 2 MiB huge, touch it, exit without unmapping. */
static void arm_i4_child(long unused) {
    (void)unused;
    long p = huge_map(HUGE, PROT_READ | PROT_WRITE, 0);
    if (is_err(p))
        nsi(SYS_EXIT, 1, 0, 0);
    for (long o = 0; o < HUGE; o += PG) ((volatile long *)(p + o))[0] = o;
    nsi(SYS_EXIT, sp(SP_HUGE, p, 0) == 2 ? 0 : 1, 0, 0);
}

static void arm_i_child(long unused) {
    (void)unused;
    uline u;
    /* I0: 4 MiB, 2 MiB aligned, a PS leaf at both halves. */
    long f0 = free_frames();
    long p = huge_map(2 * HUGE, PROT_READ | PROT_WRITE, 0);
    int ok = !is_err(p);
    long s0 = ok ? sp(SP_HUGE, p, 0) : -1, s1 = ok ? sp(SP_HUGE, p + HUGE, 0) : -1;
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I0 mapped="); ul_d(&u, ok);
    ul_s(&u, " aligned="); ul_d(&u, ok && !(p & (HUGE - 1)));
    ul_s(&u, " s0="); ul_d(&u, s0);
    ul_s(&u, " s1="); ul_d(&u, s1);
    ul_c(&u, '\n'); emit(&u);
    if (!ok)
        nsi(SYS_EXIT, 1, 0, 0);
    /* I1: a pipe read lands across both leaves. */
    int fds[2] = { -1, -1 };
    long got = -1, intact = 0;
    if (nsi(SYS_PIPE, (long)fds, 0, 0) == 0) {
        unsigned char blk[256];
        for (int i = 0; i < 256; i++) blk[i] = (unsigned char)(i * 7 + 3);
        for (int k = 0; k < 16; k++) nsi(SYS_WRITE, fds[1], (long)blk, 256);
        volatile unsigned char *dst = (volatile unsigned char *)(p + HUGE - 2048);
        got = 0;
        while (got < 4096) {
            long r = nsi(SYS_READ, fds[0], (long)(dst + got), 4096 - got);
            if (r <= 0) { if (got == 0) got = r; break; }
            got += r;
        }
        intact = got == 4096;
        for (long i = 0; intact && i < 4096; i++)
            if (dst[i] != (unsigned char)((i % 256) * 7 + 3)) intact = 0;
        nsi(SYS_CLOSE, fds[0], 0, 0);
        nsi(SYS_CLOSE, fds[1], 0, 0);
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I1 got="); ul_d(&u, got);
    ul_s(&u, " intact="); ul_d(&u, intact);
    ul_c(&u, '\n'); emit(&u);
    /* I2: fork copies both leaves; the copies are separate. */
    volatile long *w0 = (volatile long *)p, *w1 = (volatile long *)(p + HUGE + 8);
    *w0 = 0x1111; *w1 = 0x2222;
    int status = -1;
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        int cok = *w0 == 0x1111 && *w1 == 0x2222;
        *w0 = 0x3333; *w1 = 0x4444;
        nsi(SYS_EXIT, cok && sp(SP_HUGE, p, 0) == 2 ? 0 : 1, 0, 0);
    }
    long w = nsi(SYS_WAIT4, pid, (long)&status, 0);
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I2 reaped="); ul_d(&u, w == pid);
    ul_s(&u, " status="); ul_d(&u, status);
    ul_s(&u, " parent="); ul_d(&u, *w0 == 0x1111 && *w1 == 0x2222);
    ul_c(&u, '\n'); emit(&u);
    /* I3: munmap gives the 1,024 frames back. */
    long f1 = free_frames();
    long um = nsi(SYS_MUNMAP, p, 2 * HUGE, 0);
    long f2 = free_frames();
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I3 munmap="); ul_d(&u, um);
    ul_s(&u, " before="); ul_d(&u, f0);
    ul_s(&u, " mapped="); ul_d(&u, f1);
    ul_s(&u, " after="); ul_d(&u, f2);
    ul_s(&u, " freed_ok="); ul_d(&u, um == 0 && f2 - f1 >= 768);
    ul_c(&u, '\n'); emit(&u);
    /* I4: an exit frees a huge page left mapped. */
    long g0 = free_frames();
    status = -1;
    long rw = run_child(arm_i4_child, 0, &status);
    long g1 = free_frames();
    long d = g0 - g1;
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I4 reaped="); ul_d(&u, rw);
    ul_s(&u, " status="); ul_d(&u, status);
    ul_s(&u, " drift="); ul_d(&u, d);
    ul_s(&u, " back_ok="); ul_d(&u, d < 256 && d > -256);
    ul_c(&u, '\n'); emit(&u);
    /* I7 (A6.7): mlock of a whole huge area and of one page, and munlock,
     * return 0 (before: the count, then the marker walk, refused them). */
    long l7 = -1, p7 = -1, u7 = -1, r7 = huge_map(HUGE, PROT_READ | PROT_WRITE, 0);
    if (!is_err(r7)) {
        l7 = nsi(SYS_MLOCK, r7, HUGE, 0);
        p7 = nsi(SYS_MLOCK, r7, PG, 0);
        u7 = nsi(SYS_MUNLOCK, r7, HUGE, 0);
        nsi(SYS_MUNMAP, r7, HUGE, 0);
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I7 mlock="); ul_d(&u, l7);
    ul_s(&u, " page="); ul_d(&u, p7);
    ul_s(&u, " munlock="); ul_d(&u, u7);
    ul_c(&u, '\n'); emit(&u);
    /* I8 (A6.8): the huge probe refuses every address outside the arena,
     * above all each 2 MiB slot the slid kernel image can occupy. */
    long bad8 = 0, n8 = 0;
    for (long s = 0; s < 512; s++, n8++)
        if (sp(SP_HUGE, (long)(0xFFFFFFFF80000000ull + ((unsigned long)s << 21)), 0) != -22)
            bad8++;
    if (sp(SP_HUGE, 0x400000, 0) != -22) bad8++;
    n8++;
    if (sp(SP_HUGE, (long)0x8F00000000ull, 0) != -22) bad8++;   /* VMM_MMAP_TOP */
    n8++;
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I8 probed="); ul_d(&u, n8);
    ul_s(&u, " bad="); ul_d(&u, bad8);
    ul_c(&u, '\n'); emit(&u);
    /* I9 (A6.8): a futex word inside a 2 MiB leaf resolves: WAIT on a
     * mismatched value is -EAGAIN and WAKE is 0 (before: both -EFAULT). */
    long w9 = -1, k9 = -1, r9 = huge_map(HUGE, PROT_READ | PROT_WRITE, 0);
    if (!is_err(r9)) {
        volatile int *fw = (volatile int *)(r9 + PG + 8);
        *fw = 7;
        w9 = nsi6(SYS_FUTEX, (long)fw, 0 | 128, 8, 0, 0, 0);   /* WAIT|PRIVATE */
        k9 = nsi6(SYS_FUTEX, (long)fw, 1 | 128, 1, 0, 0, 0);   /* WAKE|PRIVATE */
        nsi(SYS_MUNMAP, r9, HUGE, 0);
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I9 wait="); ul_d(&u, w9);
    ul_s(&u, " wake="); ul_d(&u, k9);
    ul_c(&u, '\n'); emit(&u);
    /* I5: the refusals. MAP_FIXED last: its mutant (M24g) leaves the area
     * altered, and nothing after it but the munmap reads the area. */
    long e_sh = nsi6(SYS_MMAP, 0, HUGE, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANON | MAP_HUGETLB, -1, 0);
    long e_ex = huge_map(HUGE, PROT_READ | PROT_EXEC, 0);
    long q = huge_map(HUGE, PROT_READ | PROT_WRITE, 0);
    long e_mp = -1, e_fx = -1;
    if (!is_err(q)) {
        e_mp = nsi(SYS_MPROTECT, q, PG, PROT_READ);
        e_fx = nsi6(SYS_MMAP, q + PG, PG, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        nsi(SYS_MUNMAP, q, HUGE, 0);
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_I5 shared="); ul_d(&u, e_sh);
    ul_s(&u, " exec="); ul_d(&u, e_ex);
    ul_s(&u, " mprotect="); ul_d(&u, e_mp);
    ul_s(&u, " fixed="); ul_d(&u, e_fx);
    ul_c(&u, '\n'); emit(&u);
    nsi(SYS_EXIT, 0, 0, 0);
}

/* A2.14: D and K children wait, idle, for MAIN's flag (word 0 of the shm
 * segment). A2.16: at most 650 s, just under the gate's 720 s window, so the
 * bound only catches a broken flag, never a slow A or J. 1 when seen. */
static int wait_flag(volatile unsigned long *S) {
    for (long i = 0; i < 6500; i++) {
        if (S[0])
            return 1;
        nap_ms(100);
    }
    return 0;
}
static unsigned long dval(int v, long page) { return 0xD0D0D0D000000000ul + ((unsigned long)v << 16) + (unsigned long)page; }

/* Arm D, in the child: after A, still reads V1, then writes V2. Exit 0 / 1 (V1 lost) / 2 (timeout). */
static void arm_d_child(long sh) {
    volatile unsigned long *S = (volatile unsigned long *)sh;
    if (!wait_flag(S))
        nsi(SYS_EXIT, 2, 0, 0);
    int ok = 1;
    for (long i = 0; i < SHM_PAGES; i++)
        if (S[i * (PG / 8) + 1] != dval(1, i)) ok = 0;
    for (long i = 0; i < SHM_PAGES; i++)
        S[i * (PG / 8) + 1] = dval(2, i);
    nsi(SYS_EXIT, ok ? 0 : 1, 0, 0);
}

/* DDR-1188 A8 arm Y, in the child: sample memory `some` every 10 ms during
 * arm A's pressure; keep the largest value in shm word 3; stop on word 2. */
static void arm_y_sampler(long sh) {
    volatile long *S = (volatile long *)sh;
    for (long i = 0; i < 30000 && !S[2]; i++) {
        long v = nsi(SYS_PSI, 2, 0, 0);
        if (v > S[3])
            S[3] = v;
        nap_ms(10);
    }
    nsi(SYS_EXIT, 0, 0, 0);
}

/* Arm K, in the child: after A, the vDSO clock still advances. Exit 0 / 1 (frozen) / 2 (timeout). */
static void arm_k_child(long sh) {
    if (!wait_flag((volatile unsigned long *)sh))
        nsi(SYS_EXIT, 2, 0, 0);
    volatile unsigned long *v = (volatile unsigned long *)VDSO_USER_VA;
    unsigned long a = v[0];
    nap_ms(200);
    unsigned long b = v[0];
    nsi(SYS_EXIT, b > a ? 0 : 1, 0, 0);
}

/* Arm M (A2.14): a shootdown on swap-out, two CPUs. */
#define M_P1 0x5151515151515151ul
#define M_P2 0x2A2A2A2A2A2A2A2Aul
#define M_ROUNDS 50
#define M_FILL   64
struct mctl { volatile long stop, ready, done, reads, stale; long page; };

__attribute__((noreturn, force_align_arg_pointer)) static void m_reader(long arg) {
    struct mctl *c = (struct mctl *)arg;
    nsi(SYS_SCHED_CPU, 1, 1, 0);                 /* CPU 1 */
    volatile unsigned long *pg = (volatile unsigned long *)c->page;
    c->ready = 1;
    while (!c->stop) {
        unsigned long v = pg[7];
        c->reads++;
        if (v == M_P2) c->stale++;
    }
    c->done = 1;
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

static long map_anon(long pages) {
    return nsi6(SYS_MMAP, 0, pages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
}

static void arm_m_child(long unused) {
    (void)unused;
    nsi(SYS_SCHED_CPU, 1, 0, 0);                 /* this thread: CPU 0 */
    struct mctl *c = (struct mctl *)map_anon(1);
    long page = map_anon(1);
    long stk = map_anon(4);
    volatile unsigned long *pg = (volatile unsigned long *)page;
    for (long j = 0; j < PG / 8; j++) pg[j] = M_P1;
    c->page = page;
    sp(SP_WATCH, page, 0);
    long tid = nsi6(SYS_THREAD_CREATE, (long)m_reader, stk + 4 * PG, (long)c, 0, 0, 0);
    for (long i = 0; tid >= 0 && !c->ready && i < 300; i++) nap_ms(10);
    long evicts = 0;
    int ready_before = tid >= 0 && c->ready;     /* A2.16: no reader, no loop */
    long reads0 = c->reads;
    for (long r = 0; ready_before && r < M_ROUNDS; r++) {
        if (sp(SP_EVICT, page, 0) == 0) evicts++;
        long f = map_anon(M_FILL);              /* likely reuses the freed frame */
        if (!(f < 0 && f > -4096)) {
            for (long i = 0; i < M_FILL; i++)
                for (long j = 0; j < PG / 8; j++)
                    ((volatile unsigned long *)(f + i * PG))[j] = M_P2;
            nsi(SYS_MUNMAP, f, M_FILL * PG, 0);
        }
        nap_ms(2);                               /* let the reader fault it back in */
    }
    long reads_during = c->reads - reads0;       /* A2.16: reads while evicting */
    c->stop = 1;
    for (long i = 0; !c->done && i < 300; i++) nap_ms(10);
    long count = sp(SP_COUNT, page, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_M stale="); ul_d(&u, c->stale);
    ul_s(&u, " counted="); ul_d(&u, count >= 1);
    ul_s(&u, " tid="); ul_d(&u, tid > 0);
    ul_s(&u, " active="); ul_d(&u, ready_before && c->done && reads_during > 0);   /* A2.16 */
    ul_s(&u, " evicts="); ul_d(&u, evicts);
    ul_s(&u, " count="); ul_d(&u, count);
    ul_s(&u, " reads="); ul_d(&u, c->reads);
    ul_c(&u, '\n'); emit(&u);
    nsi(SYS_EXIT, 0, 0, 0);
}

/* A4.5 arm G: G1 (limit G_L) and G2 (none) each map and touch G_N pages,
 * report ready, idle until P's pressure is over, then count their own
 * swapped-out pages with SWAP_PROBE_STATE. W: [0] go, [1..2] ready,
 * [3..4] swapped, [5] G1's limit result, [6..7] swapped before P runs. */
static void arm_g_child(long arg) {
    volatile long *W = (volatile long *)(arg & ~1L);
    int lim = (int)(arg & 1L);
    if (lim)
        W[5] = nsi(SYS_MEM_SOFTLIMIT, 0, G_L * PG, 0);
    long p = nsi6(SYS_MMAP, 0, G_N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p < 0 && p > -4096)
        nsi(SYS_EXIT, 3, 0, 0);
    for (long i = 0; i < G_N; i++) ((volatile unsigned long *)(p + i * PG))[3] = word(i, 3);
    long s0 = 0;
    for (long i = 0; i < G_N; i++) s0 += sp(SP_STATE, p + i * PG, 0) == 1;
    W[lim ? 6 : 7] = s0;
    W[lim ? 1 : 2] = 1;
    for (long i = 0; i < 6000 && !W[0]; i++) nap_ms(100);
    long s = 0;
    for (long i = 0; i < G_N; i++) s += sp(SP_STATE, p + i * PG, 0) == 1;
    W[lim ? 3 : 4] = s;
    nsi(SYS_EXIT, W[0] ? 0 : 2, 0, 0);
}
/* A4.5 arm G0: another process's limit is refused (-EPERM = -1). `arg` is
 * the parent's pid (no getppid here). */
static void arm_g0_child(long ppid) {
    long r = nsi(SYS_MEM_SOFTLIMIT, ppid, 4096, 0);
    nsi(SYS_EXIT, r == -1 ? 0 : 1, 0, 0);
}
/* A4.5 arm G, the pressure child P: free + G_X pages, touched once. */
static void arm_gp_child(long unused) {
    (void)unused;
    struct meminfo mi;
    mi.free_pages = 0;
    nsi(SYS_MEMINFO, (long)&mi, 0, 0);
    /* Below SWAP_WMARK_LOW (2048) reclaim runs to SWAP_WMARK_HIGH (3072):
     * stop X pages under the low mark, so one episode (~1024 frames)
     * is all the reclaim this arm causes. */
    long want = (long)mi.free_pages - G_LOW + G_X, pages = 0;
    while (pages < want) {
        long n = want - pages < CHUNK_PAGES ? want - pages : CHUNK_PAGES;
        long p = nsi6(SYS_MMAP, 0, n * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p < 0 && p > -4096) break;
        for (long i = 0; i < n; i++) ((volatile unsigned long *)(p + i * PG))[3] = word(i, 3);
        pages += n;
    }
    nsi(SYS_EXIT, pages == want ? 0 : 1, 0, 0);
}

/* DDR-1190 A5.4 arms H0, H, H1, H2, H5, H4, H3, in that order, in the holder.
 * `arg` is MAIN's shm page: W[1] the holder is ready, W[0] the pressure is
 * over. The holder must not fork before H3: a fork makes L and U COW. */
static void arm_h_exit(long unused) { (void)unused; nsi(SYS_EXIT, 0, 0, 0); }
static void arm_h_child(long arg) {
    volatile long *W = (volatile long *)arg;
    long lim = nsi(SYS_MEM_SOFTLIMIT, 0, H_LIM * PG, 0);
    long L = map_anon(H_N), U = map_anon(H_N);
    if ((L < 0 && L > -4096) || (U < 0 && U > -4096))
        nsi(SYS_EXIT, 3, 0, 0);
    for (long i = 0; i < H_N; i++) {
        for (long j = 0; j < PG / 8; j++) ((volatile unsigned long *)(L + i * PG))[j] = word(i, j);
        ((volatile unsigned long *)(U + i * PG))[3] = word(i, 3);
    }
    long lk = nsi(SYS_MLOCK, L, H_N * PG, 0);                 /* H0 */
    long e0 = sp(SP_EVICT, L, 0);
    W[1] = 1;
    for (long i = 0; i < 6000 && !W[0]; i++) nap_ms(100);
    long lout = 0, lbad = 0, uout = 0;                        /* H: U's states first */
    for (long i = 0; i < H_N; i++) uout += sp(SP_STATE, U + i * PG, 0) == 1;
    for (long i = 0; i < H_N; i++) {
        lout += sp(SP_STATE, L + i * PG, 0) == 1;
        for (long j = 0; j < PG / 8; j++)
            if (((volatile unsigned long *)(L + i * PG))[j] != word(i, j)) { lbad++; break; }
    }
    long unlim = nsi(SYS_MEM_SOFTLIMIT, 0, 0, 0);             /* A5.4: before H1 */
    long m17 = nsi(SYS_MLOCK, U, PG, 0);                      /* H1 */
    long Lz = L + (H_N - 1) * PG;                             /* H2: the last page */
    long ul = nsi(SYS_MUNLOCK, Lz, PG, 0);
    long e2 = sp(SP_EVICT, Lz, 0);
    long S = nsi6(SYS_MMAP, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    long m5 = (S < 0 && S > -4096) ? S : nsi(SYS_MLOCK, S, PG, 0);   /* H5, after H2 */
    long pr = nsi(SYS_MPROTECT, L, PG, PROT_READ);            /* H4: the first page */
    long pw = nsi(SYS_MPROTECT, L, PG, PROT_READ | PROT_WRITE);
    ((volatile unsigned long *)L)[1] = word(0, 1);
    long e4 = sp(SP_EVICT, L, 0);
    long k = nsi(SYS_FORK, 0, 0, 0);                          /* H3, last */
    if (k == 0) arm_h_exit(0);
    long e3a = sp(SP_EVICT, L, 0);
    ((volatile unsigned long *)L)[2] = word(0, 2);            /* the COW break */
    int ks = -1;
    long kr = nsi(SYS_WAIT4, k, (long)&ks, 0);
    long e3b = sp(SP_EVICT, L, 0);
    int h0 = lim == 0 && lk == 0 && e0 == E_BUSY;
    int h  = W[0] && lout == 0 && lbad == 0 && uout >= 1;
    int h1 = unlim == 0 && m17 == E_NOMEM;
    int h2 = ul == 0 && e2 == 0;
    int h5 = m5 == E_NOMEM && !(S < 0 && S > -4096);
    int h4 = pr == 0 && pw == 0 && e4 == E_BUSY;
    int h3 = k > 0 && kr == k && ks == 0 && e3a == E_INVAL && e3b == E_BUSY;
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_H h0="); ul_d(&u, h0);
    ul_s(&u, " h="); ul_d(&u, h);
    ul_s(&u, " h1="); ul_d(&u, h1);
    ul_s(&u, " h2="); ul_d(&u, h2);
    ul_s(&u, " h5="); ul_d(&u, h5);
    ul_s(&u, " h4="); ul_d(&u, h4);
    ul_s(&u, " h3="); ul_d(&u, h3);
    ul_s(&u, " | lk="); ul_d(&u, lk);
    ul_s(&u, " e0="); ul_d(&u, e0);
    ul_s(&u, " lout="); ul_d(&u, lout);
    ul_s(&u, " lbad="); ul_d(&u, lbad);
    ul_s(&u, " uout="); ul_d(&u, uout);
    ul_s(&u, " m17="); ul_d(&u, m17);
    ul_s(&u, " e2="); ul_d(&u, e2);
    ul_s(&u, " m5="); ul_d(&u, m5);
    ul_s(&u, " prot="); ul_d(&u, pr); ul_c(&u, '/'); ul_d(&u, pw);
    ul_s(&u, " e4="); ul_d(&u, e4);
    ul_s(&u, " e3="); ul_d(&u, e3a); ul_c(&u, '/'); ul_d(&u, e3b);
    ul_c(&u, '\n'); emit(&u);
    nsi(SYS_EXIT, (h0 && h && h1 && h2 && h5 && h4 && h3) ? 0 : 1, 0, 0);
}

static long spawn(void (*fn)(long), long arg) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        fn(arg);
        for (;;) { }
    }
    return pid;
}

/* DDR-1212 arm FS: a fork whose swap-in pre-pass sleeps on the disk must still
 * start the child at the PARENT's return point. One spinner per CPU makes
 * syscalls until MAIN raises S[0]; each entry rewrites that CPU's entry
 * snapshot while MAIN's fork sleeps in blk_read. */
#define FS_PAGES 8
static void arm_fs_spin(long arg) {
    volatile unsigned long *S = (volatile unsigned long *)(arg & ~1L);
    nsi(SYS_SCHED_CPU, 1, arg & 1L, 0);
    S[1 + (arg & 1L)] = 1;
    for (long i = 0; i < 20000000L && !S[0]; i++)
        nsi(SYS_YIELD, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
}
static void arm_fs(void) {
    long sid = nsi(SYS_SHMGET, IPC_PRIVATE, PG, 0);
    long sw = nsi(SYS_SHMAT, sid, 0, 0);
    if (sw < 0 && sw > -4096) {
        uline e; ul_init(&e); ul_s(&e, "PRADYOS_MEM_FS shm="); ul_d(&e, sw); ul_c(&e, '\n'); emit(&e);
        return;
    }
    volatile unsigned long *S = (volatile unsigned long *)sw;
    S[0] = S[1] = S[2] = 0;
    long s0 = spawn(arm_fs_spin, sw);
    long s1 = spawn(arm_fs_spin, sw | 1L);
    for (long i = 0; i < 300 && !(S[1] && S[2]); i++) nap_ms(10);
    long pages = map_anon(FS_PAGES);
    volatile unsigned long *w = (volatile unsigned long *)pages;
    for (long j = 0; j < FS_PAGES * PG / 8; j++) w[j] = 0xF5F5000000000000ul + (unsigned long)j;
    long ev = 0;
    for (long p = 0; p < FS_PAGES; p++)
        ev |= sp(SP_EVICT, pages + p * PG, 0);
    volatile unsigned long canary = 0xF5C0DE5EEDul ^ (unsigned long)s0;
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        int ok = canary == (0xF5C0DE5EEDul ^ (unsigned long)s0);
        for (long j = 0; j < FS_PAGES * PG / 8; j++)
            if (w[j] != 0xF5F5000000000000ul + (unsigned long)j) { ok = 0; break; }
        uline c; ul_init(&c); ul_s(&c, "PRADYOS_MEM_FS child ok="); ul_d(&c, ok); ul_c(&c, '\n'); emit(&c);
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    int status = -1;
    long r = -1;
    for (long i = 0; pid > 0 && i < 3000; i++) {           /* at most 30 s */
        r = nsi(SYS_WAIT4, pid, (long)&status, 1 /* WNOHANG */);
        if (r == pid) break;
        nap_ms(10);
    }
    int in_time = pid > 0 && r == pid;
    if (pid > 0 && !in_time) {
        nsi(SYS_KILL, pid, 9, 0);
        nsi(SYS_WAIT4, pid, (long)&status, 0);
    }
    S[0] = 1;
    int a = -1, b = -1;
    long ra = nsi(SYS_WAIT4, s0, (long)&a, 0), rb = nsi(SYS_WAIT4, s1, (long)&b, 0);
    int par = 1;
    for (long j = 0; j < FS_PAGES * PG / 8; j++)
        if (w[j] != 0xF5F5000000000000ul + (unsigned long)j) { par = 0; break; }
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_FS evict="); ul_d(&u, ev);
    ul_s(&u, " reaped="); ul_d(&u, in_time);
    ul_s(&u, " status="); ul_d(&u, status);
    ul_s(&u, " spin="); ul_d(&u, ra == s0 && rb == s1 && a == 0 && b == 0);
    ul_s(&u, " parent="); ul_d(&u, par);
    ul_c(&u, '\n'); emit(&u);
}

static void role_main(void) {
    long on = sp(SP_SWAPON, 0, 0);
    { uline u; ul_init(&u); ul_s(&u, "PRADYOS_MEM_ON slots="); ul_d(&u, on); ul_c(&u, '\n'); emit(&u); }
    if (on <= 0)
        return;
    {   /* DDR-1190 A6.4: arm I before A, while free memory is not fragmented. */
        int ist = -1;
        long ir = run_child(arm_i_child, 0, &ist);
        uline u; ul_init(&u);
        ul_s(&u, "PRADYOS_MEM_I reaped="); ul_d(&u, ir);
        ul_s(&u, " status="); ul_d(&u, ist);
        ul_c(&u, '\n'); emit(&u);
    }
    /* A2.14: the shm segment, then the idle D and K children, before A. */
    long shmid = nsi(SYS_SHMGET, IPC_PRIVATE, SHM_PAGES * PG, 0);
    long sh = nsi(SYS_SHMAT, shmid, 0, 0);
    int shm_ok = !(sh < 0 && sh > -4096);
    volatile unsigned long *S = (volatile unsigned long *)sh;
    long dpid = -1, kpid = -1, ypid = -1;
    if (shm_ok) {
        S[0] = 0;
        for (long i = 0; i < SHM_PAGES; i++) S[i * (PG / 8) + 1] = dval(1, i);
        dpid = spawn(arm_d_child, sh);
        kpid = spawn(arm_k_child, sh);
        ((volatile long *)sh)[2] = 0;            /* DDR-1188 A8: the sampler */
        ((volatile long *)sh)[3] = -99;
        ((volatile long *)sh)[4] = 0;            /* A8 M6.5: A's child done */
        ((volatile long *)sh)[5] = 0;            /* A8 M6.5: release A's child */
        ((volatile long *)sh)[6] = 0;            /* A8 M6.6: A's child timed out */
        ypid = spawn(arm_y_sampler, sh);
    }
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        arm_a_child(shm_ok ? (volatile long *)sh : 0);
        for (;;) { }
    }
    int status = -1;
    long w = 0;
    if (shm_ok && pid > 0)  /* A8 M6.5/M6.6: wait for A's report; an exit or an error ends it */
        while (!((volatile long *)sh)[4]) {
            w = nsi(SYS_WAIT4, pid, (long)&status, 1 /* WNOHANG */);
            if (w == pid || (w < 0 && w != E_AGAIN))   /* -EAGAIN: still running */
                break;
            nap_ms(10);
        }

    if (shm_ok) {   /* DDR-1188 A8 arms Y and Y0, A's child still alive (M6.5) */
        volatile long *Y = (volatile long *)sh;
        Y[2] = 1;
        int ys = -1;
        long yw = nsi(SYS_WAIT4, ypid, (long)&ys, 0);
        long peak = Y[3];
        nap_ms(2000);
        long y0 = nsi(SYS_PSI, 2, 0, 0);
        long held = Y[6] == 0 && Y[4] == 1;      /* M6.6: A's child alive at the sample */
        uline y; ul_init(&y);
        ul_s(&y, "PRADYOS_MEM_Y psi_ok="); ul_d(&y, peak > 0 && yw == ypid);
        ul_s(&y, " peak="); ul_d(&y, peak);
        ul_c(&y, '\n'); emit(&y);
        uline z; ul_init(&z);
        ul_s(&z, "PRADYOS_MEM_Y0 idle_ok="); ul_d(&z, y0 >= 0 && y0 <= 5 && held);
        ul_s(&z, " after="); ul_d(&z, y0);
        ul_s(&z, " held="); ul_d(&z, held);
        ul_c(&z, '\n'); emit(&z);
        Y[5] = 1;
    }
    if (w != pid)
        w = nsi(SYS_WAIT4, pid, (long)&status, 0);
    long after = sp(SP_INUSE, 0, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_B reaped="); ul_d(&u, w == pid);
    ul_s(&u, " status="); ul_d(&u, status);
    ul_s(&u, " inuse_after="); ul_d(&u, after);
    ul_c(&u, '\n'); emit(&u);

    /* A2.17 arm C2: A's slots, read before J rewrites them. */
    char pm[16];
    mark(pm);
    long sc = sp(SP_SCAN, (long)pm, 0);
    long chits = sc < 0 ? -1 : (long)((unsigned long)sc >> 32);
    long cwr = sc < 0 ? sc : (long)((unsigned long)sc & 0xFFFFFFFFul);
    uline c2; ul_init(&c2);
    ul_s(&c2, "PRADYOS_MEM_C hits="); ul_d(&c2, chits);
    ul_s(&c2, " written_ok="); ul_d(&c2, cwr >= 1000);
    ul_s(&c2, " written="); ul_d(&c2, cwr);
    ul_c(&c2, '\n'); emit(&c2);

    int js = -1, j2 = -1;
    sp(SP_MINFREE, 0, 0);                        /* A2.19: open the window */
    long jr = run_child(arm_j_child, on, &js);
    long jmin = sp(SP_MINFREE, 0, 0);
    long jafter = sp(SP_INUSE, 0, 0);
    long j2r = run_child(arm_j2_child, 0, &j2);
    uline v; ul_init(&v);
    ul_s(&v, "PRADYOS_MEM_J reaped="); ul_d(&v, jr);
    ul_s(&v, " killed="); ul_d(&v, js != 0);
    ul_s(&v, " inuse_after="); ul_d(&v, jafter);
    ul_s(&v, " second="); ul_d(&v, j2r && j2 == 0);
    ul_c(&v, '\n'); emit(&v);
    uline fl; ul_init(&fl);                      /* A2.19: the floor held */
    ul_s(&fl, "PRADYOS_MEM_J floor_ok="); ul_d(&fl, jmin >= 496 && jmin < 2048);
    ul_s(&fl, " minfree="); ul_d(&fl, jmin);
    ul_c(&fl, '\n'); emit(&fl);
    if (shm_ok) {
        S[0] = 1;                                /* release D and K */
        int ds = -1, ks = -1;
        long dw = nsi(SYS_WAIT4, dpid, (long)&ds, 0);
        long kw = nsi(SYS_WAIT4, kpid, (long)&ks, 0);
        int seen = 1;
        for (long i = 0; i < SHM_PAGES; i++)
            if (S[i * (PG / 8) + 1] != dval(2, i)) seen = 0;
        uline d; ul_init(&d);
        ul_s(&d, "PRADYOS_MEM_D reaped="); ul_d(&d, dw == dpid);
        ul_s(&d, " status="); ul_d(&d, ds);
        ul_s(&d, " seen="); ul_d(&d, seen);
        ul_c(&d, '\n'); emit(&d);
        uline k; ul_init(&k);
        ul_s(&k, "PRADYOS_MEM_K reaped="); ul_d(&k, kw == kpid);
        ul_s(&k, " status="); ul_d(&k, ks);
        ul_c(&k, '\n'); emit(&k);
    } else {
        uline e; ul_init(&e); ul_s(&e, "PRADYOS_MEM_D shm="); ul_d(&e, sh); ul_c(&e, '\n'); emit(&e);
    }
    { int ms = -1; run_child(arm_m_child, 0, &ms); }   /* arm M prints its own line */
    {   /* A4.5 arm G */
        long gid = nsi(SYS_SHMGET, IPC_PRIVATE, PG, 0);
        long gw = nsi(SYS_SHMAT, gid, 0, 0);
        if (gw < 0 && gw > -4096) {
            uline e; ul_init(&e); ul_s(&e, "PRADYOS_MEM_G shm="); ul_d(&e, gw); ul_c(&e, '\n'); emit(&e);
        } else {
            volatile long *W = (volatile long *)gw;
            for (int i = 0; i < 8; i++) W[i] = 0;
            W[5] = -99;
            long g1 = spawn(arm_g_child, gw | 1L);
            long g2 = spawn(arm_g_child, gw);
            for (long i = 0; i < 3000 && !(W[1] && W[2]); i++) nap_ms(100);
            struct meminfo gm;
            gm.free_pages = 0;
            nsi(SYS_MEMINFO, (long)&gm, 0, 0);
            int ps = -1;
            long pr = run_child(arm_gp_child, 0, &ps);
            W[0] = 1;
            int s1s = -1, s2s = -1;
            nsi(SYS_WAIT4, g1, (long)&s1s, 0);
            nsi(SYS_WAIT4, g2, (long)&s2s, 0);
            long s1 = W[3], s2 = W[4];
            uline g; ul_init(&g);
            ul_s(&g, "PRADYOS_MEM_G over="); ul_d(&g, s1);
            ul_s(&g, " under="); ul_d(&g, s2);
            ul_s(&g, " ok="); ul_d(&g, s1 >= (G_N - G_L) * 3 / 4 && s2 * 2 < s1);
            ul_s(&g, " lim="); ul_d(&g, W[5]);
            ul_s(&g, " p="); ul_d(&g, pr && ps == 0);
            ul_s(&g, " st="); ul_d(&g, s1s); ul_c(&g, '/'); ul_d(&g, s2s);
            ul_s(&g, " pre="); ul_d(&g, W[6]); ul_c(&g, '/'); ul_d(&g, W[7]);
            ul_s(&g, " free="); ul_d(&g, (long)gm.free_pages);
            ul_c(&g, '\n'); emit(&g);
        }
    }
    {   /* A4.5 arm G0 */
        int gs = -1;
        long me = nsi(SYS_GETPID, 0, 0, 0);
        long gr = run_child(arm_g0_child, me, &gs);
        uline e; ul_init(&e); ul_s(&e, "PRADYOS_MEM_G0 eperm="); ul_d(&e, gr && gs == 0); ul_c(&e, '\n'); emit(&e);
    }
    arm_fs();                                    /* DDR-1212 */
    {   /* DDR-1190 A5.4: arms H0..H3; MAIN gives the pressure, not the holder */
        long hid = nsi(SYS_SHMGET, IPC_PRIVATE, PG, 0);
        long hw = nsi(SYS_SHMAT, hid, 0, 0);
        uline e; ul_init(&e);
        if (hw < 0 && hw > -4096) {
            ul_s(&e, "PRADYOS_MEM_HM shm="); ul_d(&e, hw);
        } else {
            volatile long *W = (volatile long *)hw;
            for (int i = 0; i < 8; i++) W[i] = 0;
            long h = spawn(arm_h_child, hw);
            for (long i = 0; i < 3000 && !W[1]; i++) nap_ms(100);
            int ps = -1;
            long pr = run_child(arm_gp_child, 0, &ps);
            W[0] = 1;
            int hs = -1;
            long hr = nsi(SYS_WAIT4, h, (long)&hs, 0);
            ul_s(&e, "PRADYOS_MEM_HM reaped="); ul_d(&e, hr == h);
            ul_s(&e, " status="); ul_d(&e, hs);
            ul_s(&e, " p="); ul_d(&e, pr && ps == 0);
        }
        ul_c(&e, '\n'); emit(&e);
    }
    nsi(SYS_WRITE, 1, (long)"PRADYOS_MEM_MAIN_DONE\n", 22);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call mem_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void mem_main(long *spp) {
    long argc = spp[0];
    const char *role = (argc >= 2) ? (const char *)spp[2] : "NOARGS";
    if (streq(role, "MAIN"))
        role_main();
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
