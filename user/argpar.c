/* user/argpar.c — execve gives each process its own strings (DDR-1229), for
 * smoke-execve-argv.
 *
 * Started without an id it forks CHAINS children, one per CPU. Each runs this
 * program again ROUNDS times through execve, all at the same moment, with its
 * process id as an argument and in the environment. The id outlives execve, so
 * every new image can tell whether the strings it got are its own.
 *
 * This is not the program but its interpreter (/LIB/ARGPAR.SO, named by the
 * PT_INTERP of /ARGPAR.ELF): the kernel starts it in the program's place. That
 * matters. execve reads the program, copies the strings in, opens and reads the
 * interpreter, then writes the strings to the new stack, so each chain waits for
 * the disk while the others copy theirs in. With one file and nothing to read
 * in between, the same test saw nothing wrong in three boots.
 *
 * Exit code of a chain: 0 all its own, 2 somebody else's, 1 execve returned.
 */
#include <stdint.h>
#include "uline.h"

#define SYS_GETPID      2
#define SYS_EXIT        4
#define SYS_WRITE       6
#define SYS_EXECVE     14
#define SYS_FORK       15
#define SYS_WAIT4      16
#define SYS_SCHED_CPU 118       /* op 1: pin to a CPU */

#define CHAINS  4
#define ROUNDS 20

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}

static unsigned slen(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }

static int same(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* "ID=xxxxxxxx": the environment string; the argument is its last 8. */
static void id_str(char *p) {
    uint32_t v = (uint32_t)nsi(SYS_GETPID, 0, 0, 0);
    p[0] = 'I'; p[1] = 'D'; p[2] = '=';
    for (int i = 0; i < 8; i++) {
        unsigned d = (v >> (28 - 4 * i)) & 15;
        p[3 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    p[11] = 0;
}

__attribute__((noreturn)) static void again(int left) {
    static const char a0[] = "argpar";
    char id[12], n[2];
    const char *argv[4], *envp[2];          /* on the stack: no writable globals */
    id_str(id);
    n[0] = (char)('A' + left); n[1] = 0;
    argv[0] = a0; argv[1] = id + 3; argv[2] = n; argv[3] = 0;
    envp[0] = id; envp[1] = 0;
    nsi(SYS_EXECVE, (long)"/ARGPAR.ELF", (long)argv, (long)envp);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

__attribute__((noreturn)) static void parent(void) {
    long pid[CHAINS];
    int done = 0, bad = 0;
    uline u;
    for (int i = 0; i < CHAINS; i++) {
        pid[i] = nsi(SYS_FORK, 0, 0, 0);
        if (pid[i] == 0) {
            if (nsi(SYS_SCHED_CPU, 1, i, 0) != 0)   /* not on its own CPU: no race */
                nsi(SYS_EXIT, 1, 0, 0);
            again(ROUNDS);
        }
    }
    for (int i = 0; i < CHAINS; i++) {
        int st = -1;
        if (pid[i] > 0 && nsi(SYS_WAIT4, pid[i], (long)&st, 0) == pid[i]) {
            done += st == 0;
            bad  += st == 2;
        }
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_ARGV_PAR done="); ul_d(&u, done);
    ul_s(&u, " bad="); ul_d(&u, bad);
    ul_s(&u, " .\n");
    const char *l = ul_end(&u);
    nsi(SYS_WRITE, 1, (long)l, slen(l));
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}

__attribute__((noreturn, used)) void par_main(const uint64_t *sp) {
    const char *const *av = (const char *const *)(sp + 1);
    const char *const *ev = av + sp[0] + 1;
    char id[12];
    if (sp[0] < 2)
        parent();
    id_str(id);
    if (sp[0] != 3 || !same(av[1], id + 3) || !ev[0] || !same(ev[0], id))
        nsi(SYS_EXIT, 2, 0, 0);
    if (av[2][0] == 'A')
        nsi(SYS_EXIT, 0, 0, 0);
    again(av[2][0] - 'A' - 1);
}

/* argc is on the stack at entry and must be read before any prologue runs
 * (DDR-823); the stub aligns RSP itself. */
__asm__(".text\n"
        ".globl _start\n"
        ".type _start, @function\n"
        "_start:\n"
        "    mov %rsp, %rdi\n"
        "    and $-16, %rsp\n"
        "    call par_main\n"
        "    ud2\n");
