/* user/ssptest.c — DDR-1232 P3: stack canaries in programs, arms F and G of
 * smoke-harden.
 *
 * It is linked against musl and built with the flags of the programs PRADYOS
 * ships. The kernel starts it once. That instance starts /SSPTEST.ELF with its
 * own 16 random bytes in argv[1], and the new one says whether it got others.
 *
 * The program reports and the gate judges. QEMU only, not verified on real
 * hardware. */
#include <stdint.h>
#include <string.h>
#include "uline.h"

#define SYS_EXIT    4
#define SYS_WRITE   6
#define SYS_EXECVE 14
#define SYS_FORK   15
#define SYS_WAIT4  16

#define AT_RANDOM  25

enum { RAN = 7, BACK = 8, OTHER = 40, SAME = 41, NONE = 42 };   /* exit codes */

extern char **environ;
extern uintptr_t __stack_chk_guard;      /* musl: what every canary is compared with */

static long nsi(long n, long a, long b, long c) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return r;
}

static void emit(uline *u) {
    const char *l = ul_end(u);
    nsi(SYS_WRITE, 1, (long)l, (long)strlen(l));
}

static int reap(long pid) {
    int st = -99;
    register long r10 __asm__("r10") = 0;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(SYS_WAIT4), "D"(pid), "S"(&st), "d"(0L), "r"(r10)
                     : "rcx", "r11", "memory");
    return r == pid ? st : -98;
}

/* The 16 bytes that the kernel passes to each program, or 0. */
static const uint8_t *random_bytes(void) {
    char **e = environ;
    while (*e)
        e++;
    for (const uint64_t *a = (const uint64_t *)(e + 1); a[0]; a += 2)
        if (a[0] == AT_RANDOM)
            return (const uint8_t *)a[1];
    return 0;
}

static void to_hex(char *h, const uint8_t *b) {
    for (int i = 0; i < 16; i++) {
        h[2 * i]     = "0123456789abcdef"[b[i] >> 4];
        h[2 * i + 1] = "0123456789abcdef"[b[i] & 15];
    }
    h[32] = 0;
}

static void landed(void) {
    nsi(SYS_EXIT, RAN, 0, 0);
}

/* With `over`, writes from its array up to and including its own return
 * address, which then points at landed(). */
__attribute__((noinline)) static long victim(long over) {
    uint64_t buf[4] = { 1 };
    if (over) {
        uint64_t *to = buf;
        long n = (uint64_t *)__builtin_frame_address(0) + 2 - buf;
        __asm__ volatile("rep stosq" : "+D"(to), "+c"(n) : "a"((uint64_t)(uintptr_t)landed)
                         : "memory");
    }
    return (long)buf[0];
}

int main(int argc, char **argv) {
    const uint8_t *r = random_bytes();
    char hex[33] = "";
    uline u;

    if (argc > 1) {                      /* the program that execve started */
        if (!r)
            return NONE;
        to_hex(hex, r);
        /* both halves: they are two draws */
        return strncmp(hex, argv[1], 16) && strncmp(hex + 16, argv[1] + 16, 16) ? OTHER : SAME;
    }

    int rnd = 0, set = 0;
    if (r) {
        uint64_t want;
        for (int i = 0; i < 16; i++)
            rnd |= r[i] != 0;
        memcpy(&want, r, sizeof want);
        want &= ~0xFF00ull;              /* musl clears the second byte */
        set = __stack_chk_guard == want;
        to_hex(hex, r);
    }
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        char *av[] = { "ssptest", hex, 0 }, *ev[] = { 0 };
        nsi(SYS_EXECVE, (long)"/SSPTEST.ELF", (long)av, (long)ev);
        nsi(SYS_EXIT, 9, 0, 0);
    }
    int st = reap(pid);
    ul_init(&u);
    ul_s(&u, "PRADYOS_SSP_F rnd=");
    ul_d(&u, rnd);
    ul_s(&u, " set=");
    ul_d(&u, set);
    ul_s(&u, " new=");
    ul_d(&u, st == OTHER);
    ul_s(&u, " .\n");
    emit(&u);

    long ok = victim(0) == 1;
    pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        victim(1);
        nsi(SYS_EXIT, BACK, 0, 0);
    }
    st = reap(pid);
    ul_init(&u);
    ul_s(&u, "PRADYOS_SSP_G ok=");
    ul_d(&u, ok);
    ul_s(&u, " stop=");
    ul_d(&u, st == -1);
    ul_s(&u, " ran=");
    ul_d(&u, st == RAN);
    ul_s(&u, " .\n");
    emit(&u);
    return 0;
}
