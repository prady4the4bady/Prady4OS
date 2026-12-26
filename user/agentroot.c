/* user/agentroot.c — an agent is never root (DDR-1254 P1), for smoke-agent-root.
 *
 * The kernel starts it three times as user 0. Its argument says who it is:
 *   r  a normal process: the control
 *   a  an agent
 *   c  an agent whose forked child does the test
 *
 * It makes eleven calls that only root may make, each in a form that changes
 * nothing, and counts the ones refused for lack of rights. Then it opens a
 * window and looks at the list of windows, where the desktop's test windows are.
 *
 * NO WRITABLE GLOBALS (DDR-826).
 */
#include "uline.h"

#define SYS_EXIT            4
#define SYS_WRITE           6
#define SYS_FORK           15
#define SYS_WAIT4          16
#define SYS_READ_AUDIT     37
#define SYS_FB_MAP         44
#define SYS_FB_FLUSH       45
#define SYS_INPUT_POLL     46
#define SYS_MOUSE_POLL     47
#define SYS_SURFACE_CREATE 48
#define SYS_SURFACE_COMMIT 50
#define SYS_SURFACE_POLL   51
#define SYS_SURFACE_CMAP   52
#define SYS_DMESG          73
#define SYS_KEY_POLL       96
#define SYS_NANOSLEEP     121
#define SYS_MOUNTNS       149
#define SYS_DISPLAY       158
#define SYS_INPUT_HELP    160

#define EPERM 1

struct surface_info { unsigned id, w, h; int x, y, z; unsigned focused; char title[16]; unsigned gen; };

static inline long nsi(long n, long a1, long a2, long a3) {
    register long r10 __asm__("r10") = 0;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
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

static void calls(const char *who) {
    long room[8];
    const long r[] = {
        nsi(SYS_INPUT_POLL, (long)room, 0, 0),
        nsi(SYS_KEY_POLL, (long)room, 0, 0),
        nsi(SYS_MOUSE_POLL, (long)room, 0, 0),
        nsi(SYS_INPUT_HELP, 99, 0, 0),
        nsi(SYS_SURFACE_CMAP, -1, 0, 0),
        nsi(SYS_FB_MAP, 0, 0, 0),
        nsi(SYS_FB_FLUSH, 0, -1, 0),
        nsi(SYS_DISPLAY, 99, 0, 0),
        nsi(SYS_READ_AUDIT, (long)room, 0, 0),
        nsi(SYS_DMESG, (long)room, 0, 0),
        nsi(SYS_MOUNTNS, (long)"/NOSUCH", 0, 0),
    };
    const int n = sizeof r / sizeof r[0];
    int refused = 0;
    long which = 0;
    for (int i = 0; i < n; i++)
        if (r[i] == -EPERM) {
            refused++;
            which |= 1l << i;
        }
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_AROOT who=");
    ul_s(&u, who);
    put(&u, " n=", n);
    put(&u, " refused=", refused);
    put(&u, " . which=", which);
    say(&u);
}

/* `wait`: until the desktop's own test windows are there. */
static void windows(const char *who, int wait) {
    struct surface_info s[16];
    long id = nsi(SYS_SURFACE_CREATE, 8, 8, 0);
    int own = 0, others = 0;
    nsi(SYS_SURFACE_COMMIT, id, 0, 0);
    for (int left = wait ? 300 : 1; left && !others; left--) {
        long n = nsi(SYS_SURFACE_POLL, (long)s, 16, 0);
        own = others = 0;
        for (long i = 0; i < n; i++) {
            if ((long)s[i].id == id) own++;
            else others++;
        }
        if (!others && left > 1) {
            const long tenth[2] = { 0, 200000000 };
            nsi(SYS_NANOSLEEP, (long)tenth, 0, 0);
        }
    }
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_AROOT_D who=");
    ul_s(&u, who);
    put(&u, " own=", own);
    put(&u, " others=", others != 0);
    say(&u);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call aroot\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void aroot(long *sp) {
    char part = ((const char *)sp[2])[0];
    if (part == 'r') {
        calls("root");
        windows("root", 1);
    } else if (part == 'a') {
        calls("agent");
        windows("agent", 0);
    } else {
        long pid = nsi(SYS_FORK, 0, 0, 0);
        if (pid == 0)
            calls("child");
        else
            nsi(SYS_WAIT4, pid, 0, 0);
    }
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
