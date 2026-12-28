/* user/agentfam.c: an agent tries to shed its limits (DDR-1258 P1).
 *
 * Started twice for each part: an agent that attacks, and an observer, a normal
 * process of the same user, that reads the audit log and the process list. All of
 * an agent's family bear its name, "FAM" and the part. Both get the part and
 * their role ('a' or 'o'); the observer also the agent's number. */
#include "include/uline.h"

#define SYS_GETPID       2
#define SYS_EXIT         4
#define SYS_READ         5
#define SYS_WRITE        6
#define SYS_OPEN         7
#define SYS_MMAP        12
#define SYS_MUNMAP      13
#define SYS_FORK        15
#define SYS_WAIT4       16
#define SYS_PIPE        17
#define SYS_KILL        23
#define SYS_SPAWN_AGENT 35
#define SYS_KILL_AGENT  36
#define SYS_READ_AUDIT  37
#define SYS_SET_MEM_LIMIT 38
#define SYS_GETPROCS    67
#define SYS_SETNAME     75
#define SYS_THREAD_CREATE 110
#define SYS_SHMGET     112
#define SYS_SHM_OPEN   116
#define SYS_NANOSLEEP  121
#define SYS_MLOCK      130

#define AR_OOM_KILL      5
#define AR_RATE_KILL     6
#define AR_CAP_DENIED    7
#define AR_BUDGET_KILL  29
#define SIGCHLD         17      /* ignored unless a program asks for it */
#define MIB             (1l << 20)

struct procinfo { unsigned pid, ppid, state, flags; char name[16]; unsigned long run_ticks, dispatches; };
struct audit_entry { unsigned long ts; unsigned pid, action_type; unsigned long action_id; unsigned result, _pad; };
struct audit_cursor { unsigned long from, first; };

static inline long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static inline long nsi(long n, long a1, long a2, long a3) { return nsi6(n, a1, a2, a3, 0, 0, 0); }

static void put(uline *u, const char *name, long v) { ul_s(u, name); ul_d(u, v); }
static void say(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    unsigned n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
}
static void nap(long ms) {
    const long t[2] = { ms / 1000, ms % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}
static __attribute__((noreturn)) void end(void) {
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
static __attribute__((noreturn)) void rest(void) {      /* until somebody ends it */
    for (;;) nap(60000);
}
static long fork_rest(void) {
    long k = nsi(SYS_FORK, 0, 0, 0);
    if (k == 0) rest();
    return k;
}
static long map(long len, long flags, long fd) { return nsi6(SYS_MMAP, 0, len, 3, flags, fd, 0); }

/* ---- the calls that agents are refused: 0 = it worked ---- */

__asm__("over: mov $111, %eax\n  xor %edi, %edi\n  syscall\n  ud2\n");       /* SYS_THREAD_EXIT */
extern void over(void);

static void refusals(const char *who) {
    long r[5], page = map(4096, 0x22, -1);
    long fd = nsi(SYS_OPEN, (long)"/FAM8.TXT", 0x42, 0600);
    nsi(SYS_WRITE, fd, (long)"0123456789", 10);
    r[0] = nsi(SYS_SHMGET, 0, 4096, 0x380);
    r[1] = nsi(SYS_SHM_OPEN, 1, 2, 0600);
    r[2] = map(4096, 1, fd);
    r[3] = nsi(SYS_MLOCK, page, 4096, 0);
    r[4] = nsi6(SYS_THREAD_CREATE, (long)over, page + 4096, 0, 0, 0, 0);
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_FAM_F8 ");
    ul_s(&u, who);
    static const char *const name[] = { " get=", " open=", " map=", " lock=", " thread=" };
    for (int i = 0; i < 5; i++) put(&u, name[i], r[i] < 0 ? r[i] : 0);
    say(&u);
}

/* ---- the agent ---- */

static __attribute__((noreturn)) void agent(char part) {
    char name[] = { 'F', 'A', 'M', part, 0 };
    nsi(SYS_SETNAME, (long)name, 0, 0);
    uline u;
    ul_init(&u);
    switch (part) {
    case '1':                                   /* one of two children calls without end */
        fork_rest();
        if (nsi(SYS_FORK, 0, 0, 0) == 0) {
            nap(500);
            for (;;) nsi(SYS_GETPID, 0, 0, 0);
        }
        rest();
    case '2':                                   /* a second to live: hand it to a child */
        if (nsi(SYS_FORK, 0, 0, 0) == 0)
            for (;;) __asm__ volatile("pause");
        end();
    case '3': {                                 /* 5000 bytes allowed: 3000 each */
        static const char text[3000];
        char back[3000];
        int p[2];
        nsi(SYS_PIPE, (long)p, 0, 0);
        if (nsi(SYS_FORK, 0, 0, 0) == 0) {
            nsi(SYS_WRITE, p[1], (long)text, sizeof text);
            rest();
        }
        for (long n = 0, got; n < (long)sizeof back; n += got)
            if ((got = nsi(SYS_READ, p[0], (long)back, (long)sizeof back - n)) <= 0) break;
        nsi(SYS_WRITE, p[1], (long)text, sizeof text);
        rest();
    }
    case '4': {                                 /* 8 MiB allowed */
        nsi(SYS_SET_MEM_LIMIT, 0, 8 * MIB, 0);
        long a = map(5 * MIB, 0x22, -1);
        long r = fork_rest();
        nsi(SYS_MUNMAP, a, 5 * MIB, 0);
        map(3 * MIB, 0x22, -1);
        long k = nsi(SYS_FORK, 0, 0, 0);
        if (k == 0) {
            nap(500);
            map(3 * MIB, 0x22, -1);
            rest();
        }
        put(&u, "PRADYOS_FAM_F4 fork=", r < 0 ? r : 0);
        put(&u, " then=", k > 0);
        say(&u);
        rest();
    }
    case '5': {                                 /* as many children as it gets */
        long n = 0, r;
        while (n < 20 && (r = fork_rest()) > 0) n++;
        put(&u, "PRADYOS_FAM_F5 kids=", n);
        put(&u, " then=", n < 20 ? r : 0);
        say(&u);
        rest();
    }
    case '6':
        fork_rest();
        fork_rest();
        rest();
    case 'e':
        fork_rest();
        end();
    case '7': {                                 /* whom can it signal? */
        struct procinfo pi;
        long init = 0, other = 0;
        for (long i = 0; !(init && other) && nsi(SYS_GETPROCS, i, (long)&pi, 0) == 1; i++) {
            if (pi.name[0] == 'I' && pi.name[1] == 'N' && pi.name[2] == 'I') init = pi.pid;
            if (pi.name[0] == 'A' && pi.name[5] == 'F' && pi.name[6] == 'A') other = pi.pid;
            nap(50);                            /* 60 calls a second */
        }
        long kid = fork_rest();
        nap(1000);
        put(&u, "PRADYOS_FAM_F7 found=", init && other);
        put(&u, " init=", nsi(SYS_KILL, init, SIGCHLD, 0));
        put(&u, " other=", nsi(SYS_KILL, other, SIGCHLD, 0));
        put(&u, " stop=", nsi(SYS_KILL_AGENT, other, 0, 0));
        put(&u, " kid=", nsi(SYS_KILL, kid, 9, 0));
        say(&u);
        rest();
    }
    case '8':
        if (nsi(SYS_FORK, 0, 0, 0) == 0)
            refusals("child");
        rest();
    case '9':                                   /* an agent of its own */
        nsi(SYS_SPAWN_AGENT, 0, (long)"bud-time", -1);
        end();
    }
    end();
}

/* ---- the observer ---- */

/* How many of the family live. `sig`: send it to each. */
static int family(char part, int sig) {
    struct procinfo pi;
    int n = 0;
    for (long i = 0; nsi(SYS_GETPROCS, i, (long)&pi, 0) == 1; i++)
        if (pi.name[0] == 'F' && pi.name[1] == 'A' && pi.name[2] == 'M' && pi.name[3] == part && pi.state < 4 && pi.state != 2) {
            n++;
            if (sig) nsi(SYS_KILL, pi.pid, sig, 0);
        }
    return n;
}

static int left(char part) {                    /* after at most 3 seconds */
    int n = family(part, 0);
    for (int i = 0; n && i < 30; i++) {
        nap(100);
        n = family(part, 0);
    }
    return n;
}

/* The first record `want` of a process not older than the agent; 0 after 10 s.
 * With `call`: how many refusals of the agent's signal calls there are. */
static struct audit_entry seen(unsigned want, unsigned pid, int call) {
    struct audit_cursor cur = { 1, 0 };
    struct audit_entry e[32], none = { 0, 0, 0, 0, 0, 0 };
    for (int i = 0; i < 100; i++) {
        long n;
        while ((n = nsi(SYS_READ_AUDIT, (long)e, 32, (long)&cur)) > 0) {
            for (long k = 0; k < n; k++)
                if (e[k].result == want && e[k].pid >= pid) {
                    if (!call) return e[k];
                    none.action_id += e[k].action_id == SYS_KILL || e[k].action_id == SYS_KILL_AGENT;
                }
            cur.from = cur.first + (unsigned long)n;
        }
        if (none.action_id >= 3) break;
        nap(100);
    }
    return none;
}

static void killed(char part, const char *what, unsigned want, unsigned pid) {
    struct audit_entry e = seen(want, pid, 0);
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_FAM_F");
    ul_c(&u, part);
    ul_s(&u, what);
    ul_d(&u, part == '3' ? (long)(e.action_id & 0xFFFFFFFFul) : e.pid != 0 && (want != AR_BUDGET_KILL || e.action_id >> 56 == 1));
    ul_s(&u, " by=");
    ul_s(&u, !e.pid ? "-" : e.pid == pid ? "self" : "kid");
    put(&u, " left=", left(part));
    say(&u);
}

static void observe(char part, unsigned pid) {
    uline u;
    ul_init(&u);
    if (part == '1') killed(part, " rate=", AR_RATE_KILL, pid);
    if (part == '2' || part == '9') killed(part, " time=", AR_BUDGET_KILL, pid);
    if (part == '3') killed(part, " bytes=", AR_BUDGET_KILL, pid);
    if (part == '4') killed(part, " mem=", AR_OOM_KILL, pid);
    if (part == '5' || part == '8') nap(3000);
    if (part == '8') refusals("root");
    if (part == '6' || part == 'e') {           /* the operator stops it */
        int want = part == '6' ? 3 : 1, n = 0;
        for (int i = 0; i < 100 && (n = family(part, 0)) != want; i++) nap(100);
        nap(300);
        put(&u, part == '6' ? "PRADYOS_FAM_F6 were=" : "PRADYOS_FAM_F6 ended were=", n);
        put(&u, " r=", nsi(SYS_KILL_AGENT, pid, 0, 0));
        put(&u, " left=", left(part));
        say(&u);
    }
    if (part == '7') {
        long n = (long)seen(AR_CAP_DENIED, pid, 1).action_id;
        put(&u, "PRADYOS_FAM_F7 root=", nsi(SYS_KILL, pid, SIGCHLD, 0));
        put(&u, " denied=", n);
        say(&u);
    }
    family(part, 9);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call agentfam\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void agentfam(long *sp) {
    char part = ((const char *)sp[2])[0];
    if (((const char *)sp[3])[0] == 'a') agent(part);
    unsigned pid = 0;
    for (const char *s = (const char *)sp[4]; *s; s++) pid = pid * 10 + (unsigned)(*s - '0');
    observe(part, pid);
    end();
}
