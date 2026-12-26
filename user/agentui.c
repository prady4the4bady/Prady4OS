/* user/agentui.c — reading the state of the windows (DDR-1254 P2), smoke-agent-ui.
 *
 * The kernel starts it five times as user 0. Its argument is the role:
 *   b  an agent with the flag and the handle; its child is refused
 *   d  an agent with the flag only
 *   h  an agent with the handle only
 *   p  a normal process, neither
 *   a  a normal process that reads the audit log at the end
 *
 * NO WRITABLE GLOBALS (DDR-826).
 */
#include "uline.h"

#define SYS_EXIT         4
#define SYS_WRITE        6
#define SYS_FORK        15
#define SYS_WAIT4       16
#define SYS_READ_AUDIT  37
#define SYS_NANOSLEEP  121
#define SYS_UI         162

#define UI_LIST          1
#define AR_CAP_DENIED    7
#define AR_UI_READ      34

struct ui_window { unsigned id, gen; int x, y, z; unsigned w, h, focused; char title[16]; };
struct audit_entry { unsigned long ts; unsigned pid, action_type; unsigned long action_id; unsigned result, _pad; };
struct audit_cursor { unsigned long from, first; };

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

static void nap(void) {
    const long t[2] = { 0, 200000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* A test window at (at, at), 64 x 64. */
static int is(const struct ui_window *w, const char *title, int at) {
    int i = 0;
    while (title[i] && w->title[i] == title[i]) i++;
    return !title[i] && !w->title[i] && w->x == at && w->y == at &&
           w->w == 64 && w->h == 64 && w->gen > 0;
}

static void refused(const char *who) {
    struct ui_window w[16];
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_UI_R who=");
    ul_s(&u, who);
    put(&u, " r=", nsi(SYS_UI, UI_LIST, (long)w, sizeof w));
    say(&u);
}

static void lists(void) {
    struct ui_window w[16];
    int alpha = 0, beta = 0, focus = 0;
    long n = 0;
    for (int left = 300; left && !(alpha && beta && focus); left--) {
        alpha = beta = focus = 0;
        n = nsi(SYS_UI, UI_LIST, (long)w, sizeof w);
        for (long i = 0; i < n; i++) {
            if (is(&w[i], "ALPHA", 100)) alpha++;
            if (is(&w[i], "BETA", 140)) { beta++; focus += w[i].focused == 1; }
        }
        if (!(alpha && beta && focus)) nap();
    }
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_UI_L alpha=", alpha);
    put(&u, " beta=", beta);
    put(&u, " focus=", focus);
    put(&u, " . n=", n);
    say(&u);

    w[1].id = 0x5A5A5A5A;
    long all = nsi(SYS_UI, UI_LIST, (long)w, sizeof w[0]);
    int kept = w[1].id == 0x5A5A5A5A;
    ul_init(&u);
    put(&u, "PRADYOS_UI_S all=", all >= 2);
    put(&u, " kept=", kept);
    put(&u, " op=", nsi(SYS_UI, 9, (long)w, sizeof w));
    put(&u, " ptr=", nsi(SYS_UI, UI_LIST, 8, sizeof w));
    say(&u);
}

static void audit(void) {
    struct audit_cursor cur = { 0, 0 };
    struct audit_entry e[32];
    int read = 0, denied = 0;
    for (int left = 300; left && !(read && denied >= 4); left--) {
        long n;
        while ((n = nsi(SYS_READ_AUDIT, (long)e, 32, (long)&cur)) > 0) {
            for (long i = 0; i < n; i++) {
                if (e[i].result == AR_UI_READ && e[i].action_id >= 2) read = 1;
                if (e[i].result == AR_CAP_DENIED && e[i].action_id == SYS_UI) denied++;
            }
            cur.from = cur.first + (unsigned long)n;
        }
        nap();
    }
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_UI_A read=", read);
    put(&u, " refused=", denied >= 4);
    say(&u);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call agentui\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void agentui(long *sp) {
    char part = ((const char *)sp[2])[0];
    if (part == 'b') {
        lists();
        long pid = nsi(SYS_FORK, 0, 0, 0);
        if (pid == 0)
            refused("child");
        else
            nsi(SYS_WAIT4, pid, 0, 0);
    } else if (part == 'd') {
        refused("flag");
    } else if (part == 'h') {
        refused("handle");
    } else if (part == 'p') {
        refused("root");
    } else {
        audit();
    }
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
