/* user/fuzzexec.c — runs the programs that the fuzzing engine on the host makes (DDR-1264 3.4).
 *
 * argv[1] is the slot. This process only waits for programs. For each it starts a keeper, which makes a process
 * namespace, starts the child that runs the calls, and kills it with everything it started when its time is over.
 * Freestanding, no writable globals. */
#include <stdint.h>
#include "../kernel/san/fuzz.h"

enum { SYS_EXIT = 4, SYS_WRITE = 6, SYS_OPEN = 7, SYS_MMAP = 12, SYS_FORK = 15, SYS_WAIT4 = 16, SYS_KILL = 23,
       SYS_UNLINK = 68, SYS_MEMINFO = 74, SYS_RENAME = 95, SYS_NANOSLEEP = 121, SYS_LINK = 132, SYS_MKDIR = 136, SYS_SETRESUID = 140, SYS_SETRESGID = 141,
       SYS_UNSHARE = 147 };
#define WNOHANG 1
#define EAGAIN_ (-11)

static long sys(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
#define S3(n, a, b, c) sys(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)

static uint64_t now_ms(void) { return *(volatile uint64_t *)0x00007FFFFFF00000ull / 1000000u; }


static __attribute__((noreturn)) void quit(int c) {
    for (;;)
        S3(SYS_EXIT, c, 0, 0);
}

static long own_memory(int store, volatile uint8_t *at, const long *a) {
    long sum = 0;
    for (long i = 0; i < a[store ? 3 : 2] && i < (long)FUZZ_DATA; i++) {
        if (store)
            at[i] = ((const volatile uint8_t *)a[2])[i];
        sum += at[i];
    }
    return sum;
}

/* The calls. Only what the program does to its own memory may end this early. */
static __attribute__((noreturn)) void child(long slot, const struct fuzz_prog *p) {
    volatile uint8_t *data = (volatile uint8_t *)FUZZ_VA;
    long ret[FUZZ_CALLS];
    for (uint32_t i = 0; i < FUZZ_DATA; i++)
        data[i] = p->data[i];
    if (p->who == FW_USER) {
        S3(SYS_SETRESGID, 1000, 1000, 1000);
        S3(SYS_SETRESUID, 1000, 1000, 1000);
    }
    S3(SYS_FUZZ, FUZZ_ON, slot, p->who);
    for (uint32_t i = 0; i < p->ncalls && i < FUZZ_CALLS; i++) {
        long a[6];
        for (int k = 0; k < 6; k++) {
            const struct fuzz_arg *g = &p->c[i].a[k];
            a[k] = (long)g->v;
            if (g->kind == FA_RESULT && g->from < i && ret[g->from] >= 0)
                a[k] = ret[g->from];
            else if (g->kind == FA_DATA)
                a[k] = (long)(FUZZ_VA + g->v);
            else if (g->kind == FA_WORD && g->v <= FUZZ_DATA - 4)
                a[k] = *(volatile int32_t *)(data + g->v);
        }
        if (p->c[i].nr == FUZZ_STORE || p->c[i].nr == FUZZ_LOAD)
            ret[i] = own_memory(p->c[i].nr == FUZZ_STORE, (volatile uint8_t *)(a[0] + a[1]), a);
        else
            ret[i] = sys(p->c[i].nr, a[0], a[1], a[2], a[3], a[4], a[5]);
        sys(SYS_FUZZ, FUZZ_RET, slot, i, ret[i], 0, 0);
    }
    quit(0);
}

static void nap(long ms) {
    long ts[2] = { 0, ms * 1000000 };
    S3(SYS_NANOSLEEP, ts, 0, 0);
}

/* What an ended process had comes back a little later: ask until the number stays. */
static uint64_t free_pages(void) {
    struct { uint64_t total, free, used; uint32_t page_size, pad; } m = { 0, 0, 0, 0, 0 };
    uint64_t was = 0;
    for (int same = 0, i = 0; same < 3 && i < 100; i++) {
        nap(20);
        S3(SYS_MEMINFO, &m, 0, 0);
        same = m.free == was ? same + 1 : 0;
        was = m.free;
    }
    return was;
}

/* Waits for pid until `end`. 1: it is gone. */
static int gone(long pid, int *st, uint64_t end) {
    while (S3(SYS_WAIT4, pid, st, WNOHANG) == EAGAIN_) {
        if (now_ms() > end)
            return 0;
        nap(1);
    }
    return 1;
}

/* Does the program have a call that can leave a file behind? */
static int makes_files(const struct fuzz_prog *p) {
    for (uint32_t i = 0; i < p->ncalls && i < FUZZ_CALLS; i++)
        if (p->c[i].nr == SYS_OPEN || p->c[i].nr == SYS_RENAME || p->c[i].nr == SYS_LINK || p->c[i].nr == SYS_MKDIR)
            return 1;
    return 0;
}

static __attribute__((noreturn)) void keeper(long slot, const struct fuzz_prog *p, volatile struct fuzz_result *res) {
    int st = 0;
    S3(SYS_UNSHARE, 1, 0, 0);
    long pid = S3(SYS_FORK, 0, 0, 0);
    if (pid == 0)
        child(slot, p);
    if (pid < 0)
        quit(1);
    if (!gone(pid, &st, now_ms() + p->ms)) {
        res->slow++;
        S3(SYS_KILL, pid, 9, 0);
        if (!gone(pid, &st, now_ms() + 10000)) {
            res->stuck = 1;
            quit(2);
        }
    }
    res->status = st;
    quit(0);
}

__attribute__((noreturn, force_align_arg_pointer, used)) void xmain(long *sp) {
    long slot = sp[0] > 1 ? *(const char *)sp[2] - '0' : 0;
    long mem = sys(SYS_MMAP, 0, 3 * 4096, 3, 0x22, -1, 0);
    long shared = sys(SYS_MMAP, 0, 4096, 3, 0x21, -1, 0);
    long data = sys(SYS_MMAP, (long)FUZZ_VA, FUZZ_DATA, 3, 0x32, -1, 0);
    struct fuzz_prog *p = (struct fuzz_prog *)mem;
    volatile struct fuzz_result *res = (volatile struct fuzz_result *)shared;
    _Static_assert(sizeof(struct fuzz_prog) <= 3 * 4096, "three pages for a program");
    if (mem < 0 || shared < 0 || data != (long)FUZZ_VA) {
        S3(SYS_WRITE, 1, "PRADYOS_FUZZEXEC no memory .\n", 29);
        quit(1);
    }
    for (;;) {
        long g;
        while ((g = S3(SYS_FUZZ, FUZZ_GET, slot, p)) == EAGAIN_)
            nap(1);
        if (g < 0)
            quit(3);
        res->status = 0;
        res->stuck = res->slow = 0;
        res->pages[0] = p->times > 1 ? free_pages() : 0;
        for (uint32_t i = 0; i < p->times && !res->stuck; i++) {
            int st = 0;
            long pid = S3(SYS_FORK, 0, 0, 0);
            if (pid == 0)
                keeper(slot, p, res);
            if (pid > 0)
                S3(SYS_WAIT4, pid, &st, 0);
        }
        if (makes_files(p)) {
            static const char left[][7] = { "/D0/F0", "/D0/D1", "/D0", "/D1", "/F0", "/F1", "/F2", "/F9" };
            for (unsigned i = 0; i < sizeof left / sizeof *left; i++)
                S3(SYS_UNLINK, left[i], 0, 0);
        }
        res->pages[1] = p->times > 1 ? free_pages() : 0;
        if (S3(SYS_FUZZ, FUZZ_PUT, slot, res) < 0)
            quit(4);
    }
}
__asm__(".globl _start\n_start:\n\tmov %rsp, %rdi\n\tand $-16, %rsp\n\tcall xmain\n\tud2\n");
