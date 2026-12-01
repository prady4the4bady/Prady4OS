/* user/swaptest.c -- DDR-1190 A1.11/A1.12: C2.1 P1a probe, gate smoke-swapent.
 *
 * Swap-outs come from SYS_SWAP_PROBE (NSI 125), never from memory pressure.
 * One role per process, named in argv[1]:
 *   MAIN    arms N, N2, O, P, U
 *   TAMPER  the tamper half of arm C: a flipped byte of a sealed copy kills
 *           the process at its next touch
 *   REPLAY  the same, with the slot's EARLIER sealed copy and metadata put
 *           back (a replay): the trusted counter makes it fail
 *   C2      a handler for every catchable signal, then read() into a page
 *           whose sealed copy fails the tag check: killed, handlers never run
 *   LEDGER  arm N3 (sovereign): ledger_sign into a swapped-out buffer
 *
 * The probe REPORTS and the gate JUDGES (DDR-1020). Each line is ONE write(2)
 * (DDR-1056). Freestanding, no writable globals (user.ld). */
#include "uline.h"

#define SYS_EXIT        4
#define SYS_READ        5
#define SYS_WRITE       6
#define SYS_OPEN        7
#define SYS_CLOSE       8
#define SYS_MMAP       12
#define SYS_MUNMAP     13
#define SYS_FORK       15
#define SYS_WAIT4      16
#define SYS_SIGACTION  22
#define SYS_MPROTECT   97
#define SYS_LEDGER    106
#define SYS_SWAP_PROBE 125

#define SP_EVICT    0
#define SP_PIN      1
#define SP_UNPIN    2
#define SP_CORRUPT  3
#define SP_COUNT    4
#define SP_STATE    5
#define SP_SNAP     6
#define SP_RESTORE  7

#define PROT_READ   1
#define PROT_WRITE  2
#define PROT_EXEC   4
#define MAP_PRIVATE 0x02
#define MAP_FIXED   0x10
#define MAP_ANON    0x20

#define LEDGER_KEYGEN 1
#define LEDGER_SIGN   4
#define MSG_BYTES    58

#define PG 4096L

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
static long anon(void) {
    return nsi6(SYS_MMAP, 0, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
}
static void fill(volatile unsigned char *p, unsigned char v) { for (long i = 0; i < PG; i++) p[i] = v; }
static int all(volatile unsigned char *p, long from, unsigned char v) {
    for (long i = from; i < PG; i++) if (p[i] != v) return 0;
    return 1;
}
static void line2(const char *tag, const char *k1, long v1) {
    uline u; ul_init(&u);
    ul_s(&u, tag); ul_c(&u, ' '); ul_s(&u, k1); ul_c(&u, '='); ul_d(&u, v1); ul_c(&u, '\n');
    emit(&u);
}

/* Arm N: read() from a file into a swapped-out arena buffer (A1.4). */
static void arm_n(void) {
    volatile unsigned char *p = (volatile unsigned char *)anon();
    fill(p, 0xA5);
    long ev = sp(SP_EVICT, (long)p, 0);
    long st = sp(SP_STATE, (long)p, 0);
    long ct = sp(SP_COUNT, (long)p, 0);
    static const char path[] = "/HELLO.TXT";
    static const char want[] = "PRADYOS filesystem works!";
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    long rd = nsi(SYS_READ, fd, (long)p, 25);
    nsi(SYS_CLOSE, fd, 0, 0);
    int data = 1;
    for (int i = 0; i < 25; i++) if (p[i] != (unsigned char)want[i]) data = 0;
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_N evict="); ul_d(&u, ev);
    ul_s(&u, " state="); ul_d(&u, st);
    ul_s(&u, " count="); ul_d(&u, ct);
    ul_s(&u, " read="); ul_d(&u, rd);
    ul_s(&u, " data="); ul_d(&u, data);
    ul_s(&u, " rest="); ul_d(&u, all(p, 25, 0xA5));
    ul_c(&u, '\n'); emit(&u);
}

/* Arm N2: reclaim honours the pin (A1.10 point 2). */
static void arm_n2(void) {
    volatile unsigned char *q = (volatile unsigned char *)anon();
    fill(q, 0x3C);
    long pin  = sp(SP_PIN, (long)q, PG);
    long ev1  = sp(SP_EVICT, (long)q, 0);
    long c0   = sp(SP_COUNT, (long)q, 0);
    sp(SP_UNPIN, 0, 0);
    long ev2  = sp(SP_EVICT, (long)q, 0);
    long c1   = sp(SP_COUNT, (long)q, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_N2 pin="); ul_d(&u, pin);
    ul_s(&u, " evict1="); ul_d(&u, ev1);
    ul_s(&u, " cnt0="); ul_d(&u, c0);
    ul_s(&u, " evict2="); ul_d(&u, ev2);
    ul_s(&u, " cnt1="); ul_d(&u, c1);
    ul_s(&u, " back="); ul_d(&u, all(q, 0, 0x3C));
    ul_c(&u, '\n'); emit(&u);
}

/* Arm O: bit 53 survives swap (A1.5), and mprotect on a swap entry (A1.12
 * point 4). The page must be one that MAY become executable (a private
 * mapping of a read-only file), or the L1 refusal would not depend on bit 53. */
static void arm_o(void) {
    static const char path[] = "/HELLO.TXT";
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    volatile unsigned char *o = (volatile unsigned char *)
        nsi6(SYS_MMAP, 0, PG, PROT_READ, MAP_PRIVATE, fd, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    long w  = nsi(SYS_MPROTECT, (long)o, PG, PROT_READ | PROT_WRITE);   /* sets bit 53 */
    o[100] = 0x77;
    long r  = nsi(SYS_MPROTECT, (long)o, PG, PROT_READ);
    long e1 = sp(SP_EVICT, (long)o, 0);
    long x1 = nsi(SYS_MPROTECT, (long)o, PG, PROT_READ | PROT_EXEC); /* on the entry */
    long ro = nsi(SYS_MPROTECT, (long)o, PG, PROT_READ);             /* walker keeps it */
    long st = sp(SP_STATE, (long)o, 0);
    int back = o[100] == 0x77 && o[0] == 'P';                        /* fault swap-in */
    long x2 = nsi(SYS_MPROTECT, (long)o, PG, PROT_READ | PROT_EXEC); /* after swap-in */
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_O w="); ul_d(&u, w);
    ul_s(&u, " r="); ul_d(&u, r);
    ul_s(&u, " evict="); ul_d(&u, e1);
    ul_s(&u, " x_entry="); ul_d(&u, x1);
    ul_s(&u, " ro_entry="); ul_d(&u, ro);
    ul_s(&u, " state="); ul_d(&u, st);
    ul_s(&u, " back="); ul_d(&u, back);
    ul_s(&u, " x_after="); ul_d(&u, x2);
    ul_c(&u, '\n'); emit(&u);
}

/* Arm P: fork brings swapped pages back first (A1.6). */
static void arm_p(void) {
    volatile unsigned char *f = (volatile unsigned char *)anon();
    fill(f, 0x5A);
    long ev = sp(SP_EVICT, (long)f, 0);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        line2("PRADYOS_SWAP_P child", "ok", all(f, 0, 0x5A));
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    int status = -1;
    long w = nsi(SYS_WAIT4, pid, (long)&status, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_P evict="); ul_d(&u, ev);
    ul_s(&u, " reaped="); ul_d(&u, w == pid);
    ul_s(&u, " status="); ul_d(&u, status);
    ul_s(&u, " parent="); ul_d(&u, all(f, 0, 0x5A));
    ul_c(&u, '\n'); emit(&u);
}

/* Arm U: munmap of a swapped-out page leaves nothing behind (A1.12 point 3):
 * a new mapping at the same address reads zeros, not the old page. */
static void arm_u(void) {
    long a = anon();
    fill((volatile unsigned char *)a, 0xC3);
    long ev = sp(SP_EVICT, a, 0);
    long um = nsi(SYS_MUNMAP, a, PG, 0);
    long b  = nsi6(SYS_MMAP, a, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    long st = sp(SP_STATE, a, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_U evict="); ul_d(&u, ev);
    ul_s(&u, " unmap="); ul_d(&u, um);
    ul_s(&u, " same="); ul_d(&u, b == a);
    ul_s(&u, " state="); ul_d(&u, st);
    ul_s(&u, " zero="); ul_d(&u, b == a ? all((volatile unsigned char *)b, 0, 0) : 0);
    ul_c(&u, '\n'); emit(&u);
}

/* Arm N4 (A1.12 point 12): with a swap entry live, a PIN of va=0, len=-1
 * returns -EFAULT instead of walking forever. */
static void arm_n4(void) {
    volatile unsigned char *a = (volatile unsigned char *)anon();
    fill(a, 0x6B);
    long ev = sp(SP_EVICT, (long)a, 0);
    long pin = sp(SP_PIN, 0, -1);
    int back = all(a, 0, 0x6B);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_N4 evict="); ul_d(&u, ev);
    ul_s(&u, " pin="); ul_d(&u, pin);
    ul_s(&u, " back="); ul_d(&u, back);
    ul_c(&u, '\n'); emit(&u);
}

static void role_main(void) {
    arm_n4();
    arm_n();
    arm_n2();
    arm_o();
    arm_p();
    arm_u();
    nsi(SYS_WRITE, 1, (long)"PRADYOS_SWAP_MAIN_DONE\n", 23);
}

/* Tamper: one flipped byte. The touch must kill the process. */
static void role_tamper(void) {
    volatile unsigned char *t = (volatile unsigned char *)anon();
    fill(t, 0x11);
    long ev = sp(SP_EVICT, (long)t, 0);
    long co = sp(SP_CORRUPT, (long)t, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_TAMPER armed evict="); ul_d(&u, ev);
    ul_s(&u, " corrupt="); ul_d(&u, co); ul_c(&u, '\n'); emit(&u);
    volatile unsigned char v = t[7];
    line2("PRADYOS_SWAP_TAMPER SURVIVED", "v", v);
}

/* Replay: the slot's earlier sealed copy and its metadata are put back. The
 * replay must land in the SAME slot (AAD carries the slot, so a copy moved to
 * another slot fails whatever the counter says, and mutant M3c would pass).
 * The other roles evict at the same time, so the second eviction may get
 * another slot: RESTORE then refuses with -EAGAIN and the cycle is retried. */
static void role_replay(void) {
    volatile unsigned char *t = (volatile unsigned char *)anon();
    long e1 = -1, sn = -1, e2 = -1, rs = -1;
    for (int tries = 0; tries < 16; tries++) {
        fill(t, 0x22);
        e1 = sp(SP_EVICT, (long)t, 0);
        sn = sp(SP_SNAP, (long)t, 0);
        (void)t[0];                                /* swap in */
        fill(t, 0x33);
        e2 = sp(SP_EVICT, (long)t, 0);
        rs = sp(SP_RESTORE, (long)t, 0);
        if (rs != -11)                             /* -EAGAIN: another slot */
            break;
        (void)t[0];                                /* back in; try again */
    }
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_REPLAY armed evict1="); ul_d(&u, e1);
    ul_s(&u, " snap="); ul_d(&u, sn);
    ul_s(&u, " evict2="); ul_d(&u, e2);
    ul_s(&u, " restore="); ul_d(&u, rs); ul_c(&u, '\n'); emit(&u);
    volatile unsigned char v = t[0];
    line2("PRADYOS_SWAP_REPLAY SURVIVED", "v", v);
}

static void c2_handler(int sig) {
    line2("PRADYOS_SWAP_C2 HANDLER", "sig", sig);
    nsi(SYS_EXIT, 3, 0, 0);
}

/* C2: handlers everywhere; a tag failure in a syscall's pre-pass still kills. */
static void role_c2(void) {
    long set = 0;
    for (int s = 1; s < 32; s++)
        if (s != 9 && nsi(SYS_SIGACTION, s, (long)c2_handler, 0) == 0)
            set++;
    volatile unsigned char *t = (volatile unsigned char *)anon();
    fill(t, 0x44);
    long ev = sp(SP_EVICT, (long)t, 0);
    long co = sp(SP_CORRUPT, (long)t, 0);
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_C2 armed handlers="); ul_d(&u, set);
    ul_s(&u, " evict="); ul_d(&u, ev);
    ul_s(&u, " corrupt="); ul_d(&u, co); ul_c(&u, '\n'); emit(&u);
    static const char path[] = "/HELLO.TXT";
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    long rd = nsi(SYS_READ, fd, (long)t, 25);
    line2("PRADYOS_SWAP_C2 SURVIVED", "read", rd);
}

/* N3: ledger_sign into a swapped-out buffer (A1.10 point 3). */
static void role_ledger(void) {
    static const char dom[] = "PRADYOS-LEDGER-v1";
    long seedbuf = anon();
    long kg = nsi(SYS_LEDGER, LEDGER_KEYGEN, seedbuf, PG);
    volatile unsigned char *b = (volatile unsigned char *)anon();
    fill(b, 0x66);
    long ev = sp(SP_EVICT, (long)b, 0);
    long ct = sp(SP_COUNT, (long)b, 0);
    long sg = nsi(SYS_LEDGER, LEDGER_SIGN, (long)b, PG);
    int d = 1;
    for (int i = 0; i < 18; i++) if (b[i] != (unsigned char)dom[i]) d = 0;
    uline u; ul_init(&u);
    ul_s(&u, "PRADYOS_SWAP_N3 keygen="); ul_d(&u, kg);
    ul_s(&u, " evict="); ul_d(&u, ev);
    ul_s(&u, " count="); ul_d(&u, ct);
    ul_s(&u, " sign="); ul_d(&u, sg);
    ul_s(&u, " dom="); ul_d(&u, d);
    ul_c(&u, '\n'); emit(&u);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call swap_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void swap_main(long *spp) {
    long argc = spp[0];
    const char *role = (argc >= 2) ? (const char *)spp[2] : "NOARGS";
    if (streq(role, "MAIN"))        role_main();
    else if (streq(role, "TAMPER")) role_tamper();
    else if (streq(role, "REPLAY")) role_replay();
    else if (streq(role, "C2"))     role_c2();
    else if (streq(role, "LEDGER")) role_ledger();
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
