/* user/memtest.c -- DDR-1190 A1.11, Amendment 2: C2.1 P1b probe, gate
 * smoke-mempressure.
 *
 * Swap-outs come from memory pressure (reclaim, A2.2), onto the type-0x82
 * partition that SWAP_PROBE_SWAPON switches on (A2.5). MAIN is sovereign: it
 * switches swap on, then runs each arm that must end in its own process.
 *   A  a child maps (free frames + 16 MiB) of anonymous memory, writes a
 *      pattern to every page and reads every page back.
 *   B  slots in use are above 0 while A's child lives and 0 once it is reaped.
 *   J  a child maps until swap is full (mmap -ENOMEM), then touches every
 *      page: the swap-ins find no frame and it is killed (V4, A2.11); slots
 *      return to 0 and a second child still maps, writes and reads 1 MiB.
 *
 * Each page starts with the marker MEMPAT_MARK, so the gate's host-side check
 * can look for plaintext in the raw partition (arm C, at rest).
 *
 * The probe REPORTS and the gate JUDGES (DDR-1020). Each line is ONE write(2)
 * (DDR-1056). Freestanding, no writable globals (user.ld). */
#include "uline.h"

#define SYS_EXIT        4
#define SYS_WRITE       6
#define SYS_MMAP       12
#define SYS_FORK       15
#define SYS_WAIT4      16
#define SYS_MEMINFO    74
#define SYS_SWAP_PROBE 125

#define SP_SWAPON   8
#define SP_INUSE    9

#define PROT_READ   1
#define PROT_WRITE  2
#define MAP_PRIVATE 0x02
#define MAP_ANON    0x20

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

/* Arm A, in the child. Exit status 0 only when every page reads back. */
static void arm_a_child(void) {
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
    for (int z = 0; z < 4; z++)
        for (;;) {
            long p = nsi6(SYS_MMAP, 0, sizes[z] * PG, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p < 0 && p > -4096) { last = p; break; }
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

static void role_main(void) {
    long on = sp(SP_SWAPON, 0, 0);
    { uline u; ul_init(&u); ul_s(&u, "PRADYOS_MEM_ON slots="); ul_d(&u, on); ul_c(&u, '\n'); emit(&u); }
    if (on <= 0)
        return;
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        arm_a_child();
        for (;;) { }
    }
    int status = -1;
    long w = nsi(SYS_WAIT4, pid, (long)&status, 0);
    long after = sp(SP_INUSE, 0, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_MEM_B reaped="); ul_d(&u, w == pid);
    ul_s(&u, " status="); ul_d(&u, status);
    ul_s(&u, " inuse_after="); ul_d(&u, after);
    ul_c(&u, '\n'); emit(&u);

    int js = -1, j2 = -1;
    long jr = run_child(arm_j_child, on, &js);
    long jafter = sp(SP_INUSE, 0, 0);
    long j2r = run_child(arm_j2_child, 0, &j2);
    uline v; ul_init(&v);
    ul_s(&v, "PRADYOS_MEM_J reaped="); ul_d(&v, jr);
    ul_s(&v, " killed="); ul_d(&v, js != 0);
    ul_s(&v, " inuse_after="); ul_d(&v, jafter);
    ul_s(&v, " second="); ul_d(&v, j2r && j2 == 0);
    ul_c(&v, '\n'); emit(&v);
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
