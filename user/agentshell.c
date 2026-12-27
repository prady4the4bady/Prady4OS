/* user/agentshell.c -- a shell in a sandbox (DDR-1254 P4), for smoke-agent-shell.
 * The kernel starts it three times; its argument says which one it is:
 *
 *   o  the operator (sovereign): looks at each proposed shell, rejects "no",
 *      approves the rest, puts /BOX.ELF into the sandbox "box1", counts what
 *      is left when the agent has ended (B7), and reads the audit log (B8)
 *   n  an agent without the right (B8)
 *   b  the agent under test (B1 to B7)
 *
 * NO WRITABLE GLOBALS (DDR-826). An agent has 60 calls a second, so it waits
 * with long naps, and lets a read wait in the kernel.
 */
#include "uline.h"

#define SYS_EXIT            4
#define SYS_READ            5
#define SYS_WRITE           6
#define SYS_OPEN            7
#define SYS_CLOSE           8
#define SYS_GETPID          2
#define SYS_EXECVE          14
#define SYS_FORK            15
#define SYS_WAIT4           16
#define SYS_PIPE            17
#define SYS_SUBMIT_ACTION   31
#define SYS_APPROVE_ACTION  33
#define SYS_REJECT_ACTION   34
#define SYS_READ_AUDIT      37
#define SYS_GETDENTS        66
#define SYS_GETPROCS        67
#define SYS_RENAME          95
#define SYS_NANOSLEEP       121
#define SYS_UI              162
#define SYS_SHELL           163

#define UI_ACTION     3
#define ACTION_SHELL  23
#define AE_PENDING    1
#define AR_SHELL      36
#define EAGAIN        11
#define ENODEV        19

struct ui_action { unsigned long id; unsigned type, agent, status, _pad; char data[512]; };
struct audit_entry { unsigned long ts; unsigned pid, action_type; unsigned long action_id; unsigned result, _pad; };
struct audit_cursor { unsigned long from, first; };
struct procinfo { unsigned pid, ppid, state, flags; char name[16]; unsigned long run_ticks, dispatches; };

static inline long nsi(long n, long a1, long a2, long a3) {
    register long r10 __asm__("r10") = 0;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

static void put(uline *u, const char *name, long v) { ul_s(u, name); ul_d(u, v); }

static unsigned len(const char *s) {
    unsigned n = 0;
    while (s[n]) n++;
    return n;
}

static void say(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    nsi(SYS_WRITE, 1, (long)l, len(l));
}

static void nap(long ms) {
    const long t[2] = { ms / 1000, ms % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static int same(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static const char *find(const char *s, const char *what) {
    for (; *s; s++) {
        unsigned i = 0;
        while (what[i] && s[i] == what[i]) i++;
        if (!what[i]) return s;
    }
    return 0;
}
static int has(const char *s, const char *what) { return find(s, what) != 0; }

/* ---- o ---- */
static int copy_box(void) {
    char b[4096];
    long n;
    /* The shell's first file. Before it, a create here would make the directory. */
    if (nsi(SYS_GETDENTS, (long)"/sfs/sandbox/box1", 0, (long)b) <= 0)
        return 0;
    long to = nsi(SYS_OPEN, (long)"/sfs/sandbox/box1/BOX.TMP", 0x41, 0755);
    long from = nsi(SYS_OPEN, (long)"/BOX.ELF", 0, 0);
    while ((n = nsi(SYS_READ, from, (long)b, sizeof b)) > 0)
        nsi(SYS_WRITE, to, (long)b, n);
    nsi(SYS_CLOSE, from, 0, 0);
    nsi(SYS_CLOSE, to, 0, 0);
    nsi(SYS_RENAME, (long)"/sfs/sandbox/box1/BOX.TMP", (long)"/sfs/sandbox/box1/BOX.ELF", 0);
    return 1;
}

/* How many processes of the sandbox there are, and whether the agent runs. */
static long box_procs(unsigned agent, int *runs) {
    struct procinfo p;
    long n = 0;
    *runs = 0;
    for (long i = 0; nsi(SYS_GETPROCS, i, (long)&p, 0) > 0; i++) {
        if (p.state == 2 || p.state == 4)       /* done, or a zombie */
            continue;
        n += has(p.name, "BOXSH");
        *runs |= p.pid == agent;
    }
    return n;
}

static void operator_(void) {
    unsigned long last = 0;
    unsigned agent = 0;
    int runs = 1, copied = 0;
    long most = 0, left = 0;
    while (runs) {
        struct ui_action a;
        for (;;) {
            a.id = last + 1;
            if (nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) != 0)
                break;
            last = a.id;
            if (a.type != ACTION_SHELL || a.status != AE_PENDING)
                continue;
            int first = !agent;
            agent = a.agent;
            if (first)
                nap(500);                       /* the agent asks meanwhile: `early` */
            nsi(same(a.data, "no") ? SYS_REJECT_ACTION : SYS_APPROVE_ACTION, (long)last, 0, 0);
        }
        nap(50);
        if (agent && !copied)
            copied = copy_box();
        if (agent) {
            left = box_procs(agent, &runs);
            if (left > most)
                most = left;
        }
    }
    nap(1000);
    left = box_procs(agent, &runs);
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_SHELL_B7 left=", most >= 2 ? left : -1);
    put(&u, " . most=", most);
    say(&u);

    struct audit_cursor cur = { 1, 0 };         /* from the oldest there is */
    struct audit_entry e[16];
    long n, started = 0;
    while ((n = nsi(SYS_READ_AUDIT, (long)e, 16, (long)&cur)) > 0) {
        for (long i = 0; i < n; i++)
            started += e[i].result == AR_SHELL && e[i].pid == agent;
        cur.from = cur.first + (unsigned long)n;
    }
    ul_init(&u);
    put(&u, "PRADYOS_SHELL_B8 started=", started);
    say(&u);
}

/* ---- n, b ---- */
static long submit(const char *name) { return nsi(SYS_SUBMIT_ACTION, ACTION_SHELL, (long)name, len(name)); }

static long shell(long id, const int *in, const int *out) {
    long r;
    while ((r = nsi(SYS_SHELL, id, in[0], out[1])) == -EAGAIN)
        nap(200);
    return r;
}

static void tell(int fd, const char *cmd) { nsi(SYS_WRITE, fd, (long)cmd, len(cmd)); }

/* What the shell says, until `end` is in it: into b, at most n - 1 characters.
 * The results of BOX.ELF go to the console. */
static void hear(int fd, char *b, unsigned n, const char *end) {
    unsigned k = 0;
    long r = 1;
    b[0] = 0;
    while (r > 0 && k < n - 1 && !has(b, end)) {
        r = nsi(SYS_READ, fd, (long)(b + k), n - 1 - k);
        k += r > 0 ? (unsigned)r : 0;
        b[k] = 0;
    }
    const char *l = find(b, "PRADYOS_BOX_B"), *e = l ? find(l, "\n") : 0;
    if (e)
        nsi(SYS_WRITE, 1, (long)l, e + 1 - l);
}

static void agent(void) {
    static const char *const av[] = { "/BOX.ELF", 0 };
    int in[2], out[2];
    char b[1024];
    uline u;
    nsi(SYS_PIPE, (long)in, 0, 0);
    nsi(SYS_PIPE, (long)out, 0, 0);

    while (nsi(SYS_SHELL, 1l << 40, in[0], out[1]) == -ENODEV)
        nap(200);                               /* no volume yet, this early */
    long id = submit("box1");
    long early = nsi(SYS_SHELL, id, in[0], out[1]);
    long fd = nsi(SYS_SHELL, id, in[0], 1);
    long pid = shell(id, in, out);
    long again = nsi(SYS_SHELL, id, in[0], out[1]);
    long two = shell(submit("box2"), in, out);
    long no = shell(submit("no"), in, out);
    long name = shell(submit("../box3"), in, out);
    ul_init(&u);
    put(&u, "PRADYOS_SHELL_B1 early=", early);
    put(&u, " no=", no);
    put(&u, " name=", name);
    put(&u, " fd=", fd);
    put(&u, " start=", pid > 0);
    put(&u, " again=", again);
    put(&u, " two=", two);
    say(&u);

    tell(in[1], "touch /zebra7\necho Q1\n");
    hear(out[0], b, sizeof b, "Q1");
    tell(in[1], "ls /\necho Q2\n");
    hear(out[0], b, sizeof b, "Q2");
    ul_init(&u);
    put(&u, "PRADYOS_SHELL_B2 ls=", has(b, "zebra7"));
    say(&u);

    int inside = 0;
    for (int i = 0; i < 50 && !inside; i++) {   /* the operator still copies it */
        nap(300);
        tell(in[1], "run /BOX.ELF\necho Q3\n");
        hear(out[0], b, sizeof b, "Q3");
        inside = has(b, "PRADYOS_BOX_IN");
    }
    if (!inside)
        nsi(SYS_WRITE, 1, (long)b, len(b));     /* why not */
    int st = 0;
    long kid = nsi(SYS_FORK, 0, 0, 0);
    if (kid == 0)
        nsi(SYS_EXIT, -nsi(SYS_EXECVE, (long)av[0], (long)av, 0), 0, 0);
    while (nsi(SYS_WAIT4, kid, (long)&st, 0) == -EAGAIN)
        nap(200);
    long self = nsi(SYS_EXECVE, (long)av[0], (long)av, 0);
    ul_init(&u);
    put(&u, "PRADYOS_SHELL_B3 in=", inside);
    put(&u, " self=", self);
    put(&u, " child=", -(long)st);
    say(&u);

    nap(1000);
    ul_init(&u);                                /* a command line with our number */
    put(&u, "run /BOX.ELF t ", nsi(SYS_GETPID, 0, 0, 0));
    ul_s(&u, "\necho Q4\n");
    tell(in[1], ul_end(&u));
    hear(out[0], b, sizeof b, "Q4");
    tell(in[1], "run /BOX.ELF c\necho Q5\n");
    hear(out[0], b, sizeof b, "Q5");
    tell(in[1], "run /BOX.ELF m\necho Q6\n");
    hear(out[0], b, sizeof b, "Q6");
    tell(in[1], "run /BOX.ELF s\n");
    hear(out[0], b, sizeof b, "PRADYOS_BOX_SPIN");
    nap(500);                                   /* and end, while it runs on */
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call agentshell\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void agentshell(long *sp) {
    char part = ((const char *)sp[2])[0];
    if (part == 'o') {
        operator_();
    } else if (part == 'n') {
        uline u;
        ul_init(&u);
        put(&u, "PRADYOS_SHELL_N submit=", submit("box1"));
        say(&u);
    } else {
        agent();
    }
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
