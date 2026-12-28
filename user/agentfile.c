/* user/agentfile.c: an agent tries to change files that are not the agents'
 * (DDR-1258 P2). Three processes of user 0, one after the other: part 1 an agent,
 * part 2 a normal process, part 3 another agent. */
#include "include/uline.h"

#define SYS_READ         5
#define SYS_WRITE        6
#define SYS_OPEN         7
#define SYS_CLOSE        8
#define SYS_EXIT         4
#define SYS_FORK        15
#define SYS_WAIT4       16
#define SYS_UNLINK      68
#define SYS_RENAME      95
#define SYS_NANOSLEEP  121
#define SYS_FCHMOD     135

#define WR      1
#define NEW     0x41            /* O_WRONLY | O_CREAT  */
#define EMPTY   0x201           /* O_WRONLY | O_TRUNC  */

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    register long r10 __asm__("r10") = 0;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}
static void put(uline *u, const char *name, long v) { ul_s(u, name); ul_d(u, v); }
static void say(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    unsigned n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
}
static void second(void) {      /* an agent has 60 calls in a second */
    const long t[2] = { 1, 100000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}
/* Open and close, with a byte written for `text`: 1, or the error. */
static long can(const char *path, long flags, const char *text) {
    long fd = nsi(SYS_OPEN, (long)path, flags, 0600);
    if (fd < 0) return fd;
    long r = text ? nsi(SYS_WRITE, fd, (long)text, 1) : 1;
    nsi(SYS_CLOSE, fd, 0, 0);
    return r;
}
static long gone(const char *path) { return nsi(SYS_UNLINK, (long)path, 0, 0); }
static long move(const char *from, const char *to) { return nsi(SYS_RENAME, (long)from, (long)to, 0); }

static void agent(void) {
    static const char him[] = "/HELLO.TXT";
    uline u;
    char c = 0;
    can("/AF0.TXT", NEW, "0");
    long fd = nsi(SYS_OPEN, (long)him, 0, 0);
    ul_init(&u);
    put(&u, "PRADYOS_FILE_W1 read=", nsi(SYS_READ, fd, (long)&c, 1));
    put(&u, " write=", can(him, WR, 0));
    put(&u, " trunc=", can(him, EMPTY, 0));
    put(&u, " mode=", nsi(SYS_FCHMOD, fd, 0600, 0));
    put(&u, " over=", move("/AF0.TXT", him));
    put(&u, " away=", move(him, "/AF9.TXT"));
    put(&u, " gone=", gone(him));
    say(&u);
    second();

    ul_init(&u);
    put(&u, "PRADYOS_FILE_W2 new=", can("/AF1.TXT", NEW, "1"));
    put(&u, " again=", can("/AF1.TXT", WR, "2"));
    put(&u, " move=", move("/AF1.TXT", "/AF2.TXT"));
    put(&u, " write=", can("/AF2.TXT", WR, "3"));
    put(&u, " over=", move("/AF2.TXT", "/AF0.TXT"));
    put(&u, " write=", can("/AF0.TXT", EMPTY, "4"));
    put(&u, " gone=", gone("/AF0.TXT"));
    say(&u);
    can("/AF3.TXT", NEW, "a");
    can("/AF4.TXT", NEW, "a");
    second();

    long kid = nsi(SYS_FORK, 0, 0, 0);
    if (kid == 0) {
        ul_init(&u);
        put(&u, "PRADYOS_FILE_W3 write=", can(him, WR, 0));
        put(&u, " gone=", gone(him));
        put(&u, " new=", can("/AF6.TXT", NEW, "k"));
        put(&u, " own=", gone("/AF6.TXT"));
        say(&u);
        return;
    }
    nsi(SYS_WAIT4, kid, 0, 0);
}

__asm__(".globl _start\n_start: mov %rsp, %rdi\n  and $-16, %rsp\n  call xmain\n  ud2\n");
__attribute__((noreturn, force_align_arg_pointer, used)) void xmain(long *sp) {
    const char part = *(const char *)sp[2];
    uline u;
    ul_init(&u);
    if (part == '1') {
        agent();
    } else if (part == '2') {
        put(&u, "PRADYOS_FILE_W4 write=", can("/HELLO.TXT", WR, 0));
        put(&u, " theirs=", can("/AF4.TXT", WR, "b"));
        put(&u, " take=", move("/AF3.TXT", "/AF5.TXT"));
        say(&u);
    } else {
        put(&u, "PRADYOS_FILE_W5 taken=", can("/AF5.TXT", WR, "c"));
        put(&u, " theirs=", can("/AF4.TXT", WR, "c"));
        say(&u);
    }
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
