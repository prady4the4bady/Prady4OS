/* user/agenttype.c — an agent types into a window (DDR-1254 P3), smoke-agent-type.
 *
 * The kernel starts it four times as user 0. Its argument is the role:
 *   w  a normal program with the window NOTE, prints the lines it gets
 *   o  the operator: sovereign, reads each action, approves it or not
 *   n  an agent that may only read the windows
 *   b  the agent under test: it may read and type
 *
 * NO WRITABLE GLOBALS (DDR-826).
 */
#include "uline.h"

#define SYS_EXIT             4
#define SYS_WRITE            6
#define SYS_GET_MODE        29
#define SYS_SUBMIT_ACTION   31
#define SYS_APPROVE_ACTION  33
#define SYS_REJECT_ACTION   34
#define SYS_READ_AUDIT      37
#define SYS_SURFACE_CREATE  48
#define SYS_SURFACE_COMMIT  50
#define SYS_SURFACE_RAISE   54
#define SYS_SURFACE_GETKEY  56
#define SYS_SURFACE_SET_TITLE 61
#define SYS_NANOSLEEP      121
#define SYS_SETRESUID      140
#define SYS_UI             162

#define UI_LIST              1
#define UI_TYPE              2
#define UI_ACTION            3
#define ACTION_UI_INPUT     22
#define AE_PENDING           1
#define AR_CAP_DENIED        7
#define AR_UI_INPUT         35
#define EAGAIN              11

struct ui_window { unsigned id, gen; int x, y, z; unsigned w, h, focused; char title[16]; };
struct ui_text { unsigned window, gen; char text[32]; };
struct ui_action { unsigned long id; unsigned type, agent, status, _pad; char data[512]; };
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

static void nap(long ms) {
    const long t[2] = { 0, ms * 1000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static int same(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static long window(const char *title, int at) {
    long id = nsi(SYS_SURFACE_CREATE, 8, 8, 0);
    nsi(SYS_SURFACE_SET_TITLE, id, (long)title, 0);
    nsi(SYS_SURFACE_COMMIT, id, at, at);
    return id;
}

/* ---- w ---- */
static void note(void) {
    char line[40];
    unsigned n = 0;
    long id = window("NOTE", 300);
    for (;;) {
        long k = nsi(SYS_SURFACE_GETKEY, id, 0, 0);
        if (k < 0) {
            nap(50);
        } else if (k == '\n') {
            uline u;
            line[n] = 0;
            n = 0;
            ul_init(&u);
            ul_s(&u, "PRADYOS_TYPE_W got=");
            ul_s(&u, line);
            say(&u);
        } else if (n < sizeof line - 1) {
            line[n++] = (char)k;
        }
    }
}

/* ---- o ---- */
static void audit(void) {
    struct audit_cursor cur = { 1, 0 };          /* from the oldest there is; 0 is the newest 16 */
    struct audit_entry e[16];
    int typed = 0, refused = 0;
    long n;
    while ((n = nsi(SYS_READ_AUDIT, (long)e, 16, (long)&cur)) > 0) {
        for (long i = 0; i < n; i++) {
            if (e[i].result == AR_UI_INPUT && (e[i].action_id & 0xffffffff) == 10) typed = 1;
            if (e[i].result == AR_CAP_DENIED && e[i].action_id == SYS_UI) refused = 1;
        }
        cur.from = cur.first + (unsigned long)n;
    }
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_TYPE_A typed=", typed);
    put(&u, " refused=", refused);
    say(&u);
}

static void operator_(void) {
    unsigned long last = 0;
    int first = 1, end = 0;
    window("SOV", 320);
    while (!end) {
        struct ui_action a;
        for (;;) {
            a.id = last + 1;
            if (end || nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) != 0)
                break;
            last = a.id;
            if (a.type != ACTION_UI_INPUT || a.status != AE_PENDING)
                continue;
            const struct ui_text *t = (const struct ui_text *)a.data;
            if (first) {
                char text[32];
                int i = 0;
                for (; i < 31 && t->text[i] >= ' '; i++) text[i] = t->text[i];
                text[i] = 0;
                uline u;
                ul_init(&u);
                ul_s(&u, "PRADYOS_TYPE_O saw=");
                ul_s(&u, text);
                put(&u, " mode=", nsi(SYS_GET_MODE, 0, 0, 0));
                say(&u);
                first = 0;
                nap(500);                       /* the agent asks meanwhile: `early` */
            }
            if (t->text[0] == 'R')
                nsi(SYS_SURFACE_RAISE, t->window, 0, 0);
            end = same(t->text, "Rlast");
            nsi(same(t->text, "no") ? SYS_REJECT_ACTION : SYS_APPROVE_ACTION, (long)last, 0, 0);
        }
        nap(50);
    }
    nap(900);
    audit();
}

/* ---- n, b ---- */
static long submit(const struct ui_window *w, unsigned gen, const char *text) {
    struct ui_text t = { w->id, gen, { 0 } };
    for (int i = 0; text[i]; i++) t.text[i] = text[i];
    return nsi(SYS_SUBMIT_ACTION, ACTION_UI_INPUT, (long)&t, sizeof t);
}

static long finish(long id) {
    long r;
    while ((r = nsi(SYS_UI, UI_TYPE, id, 0)) == -EAGAIN)
        nap(200);                               /* an agent has 60 calls a second */
    return r;
}

static struct ui_window find(const char *title) {
    struct ui_window w[16];
    for (int left = 300; left; left--) {
        long n = nsi(SYS_UI, UI_LIST, (long)w, sizeof w);
        for (long i = 0; i < n; i++)
            if (same(w[i].title, title))
                return w[i];
        nap(200);
    }
    w[0].id = 99;
    return w[0];
}

static void reader(void) {
    struct ui_window w = find("NOTE");
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_TYPE_N submit=", submit(&w, w.gen, "x"));
    say(&u);
}

static void agent(void) {
    struct ui_window w = find("NOTE"), alpha = find("ALPHA"), sov = find("SOV");
    struct ui_action a;
    uline u;

    long id = submit(&w, w.gen, "Rhi there\n");
    long early = nsi(SYS_UI, UI_TYPE, id, 0);
    long r = finish(id);
    ul_init(&u);
    put(&u, "PRADYOS_TYPE_T1 early=", early);
    put(&u, " r=", r);
    say(&u);

    long again = nsi(SYS_UI, UI_TYPE, id, 0);
    ul_init(&u);
    put(&u, "PRADYOS_TYPE_T2 again=", again);
    put(&u, " no=", finish(submit(&w, w.gen, "no")));
    say(&u);

    ul_init(&u);
    put(&u, "PRADYOS_TYPE_T3 gen=", finish(submit(&w, w.gen + 1, "g")));
    put(&u, " focus=", finish(submit(&alpha, alpha.gen, "f")));
    put(&u, " ctl=", finish(submit(&w, w.gen, "\001")));
    put(&u, " empty=", finish(submit(&w, w.gen, "")));
    say(&u);

    finish(submit(&w, w.gen, "Rend\n"));                    /* T8 */

    window("MINE", 340);
    struct ui_window mine = find("MINE");
    long one = finish(submit(&mine, mine.gen, "R2345678901234567890"));
    long two = finish(submit(&mine, mine.gen, "R2345678901234567890"));
    int kept = 0;
    nap(1100);                                  /* a new second for the 21 calls below */
    while (nsi(SYS_SURFACE_GETKEY, mine.id, 0, 0) >= 0) kept++;
    ul_init(&u);
    put(&u, "PRADYOS_TYPE_T4 first=", one);
    put(&u, " second=", two);
    put(&u, " kept=", kept);
    say(&u);

    ul_init(&u);
    put(&u, "PRADYOS_TYPE_T5 sov=", finish(submit(&sov, sov.gen, "Rs")));
    say(&u);

    a.id = 1;
    ul_init(&u);
    put(&u, "PRADYOS_TYPE_T7 show=", nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a));
    say(&u);

    nsi(SYS_SETRESUID, 1000, 1000, 1000);
    ul_init(&u);
    put(&u, "PRADYOS_TYPE_T6 other=", finish(submit(&w, w.gen, "Rlast")));
    say(&u);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call agenttype\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void agenttype(long *sp) {
    char part = ((const char *)sp[2])[0];
    if (part == 'w')      note();
    else if (part == 'o') operator_();
    else if (part == 'n') reader();
    else                  agent();
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
