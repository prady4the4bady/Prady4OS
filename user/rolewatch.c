/* user/rolewatch.c -- DDR-1256: looks at what the domain agents have really done, for
 * their gates. Sovereign, started by the kernel with QEMU_PROBES=rolewatch.
 *
 * Part i (smoke-agent-invent): the kernel's own list of program runs, one line per
 * agent, and the claims the agents left in the shared memory. The agents have no say
 * in the first.
 *
 * Part v (smoke-agent-verify): is the human. Approves every fact but the one with the
 * word "seventy", and says which facts were kept.
 *
 * Part c (smoke-agent-contest): the human again. Approves two generations and refuses
 * the third.
 *
 * Part h (smoke-agent-heal): the human again. Approves two repairs and refuses the third.
 * Part w (smoke-agent-world): approves the first hint and refuses the second.
 * Part d (smoke-agent-design): lets the first proposal expire, approves the second, changes
 * a draft and approves the third, refuses the fourth; looks at the files after each.
 *
 * Part s (smoke-agent-skill): allows every trial, keeps the first skill and refuses the second.
 * Part l (smoke-agent-word): agrees to everything but the fact with "says no".
 * Part u (smoke-agent-control): types into the control window, as the operator would.
 *
 * NO WRITABLE GLOBALS (DDR-826).
 */
#include "uline.h"
#include "sha256.h"

#define SYS_EXIT        4
#define SYS_READ        5
#define SYS_WRITE       6
#define SYS_OPEN        7
#define SYS_CLOSE       8
#define SYS_GET_MODE    29
#define SYS_APPROVE_ACTION 33
#define SYS_REJECT_ACTION  34
#define SYS_SURFACE_POLL 51
#define SYS_SURFACE_SENDKEY 55
#define SYS_MEMORY_READ 83
#define SYS_EXP_RESULT  101
#define SYS_NANOSLEEP   121
#define SYS_UI          162
#define UI_ACTION       3
#define ACTION_SPAWN_PROCESS 3
#define ACTION_EVOLVE_GENOME 12
#define ACTION_KEEP_FACT 25
#define ACTION_KEEP_DESIGN 26
#define ACTION_KEEP_SKILL 27
#define ACTION_SHELL 23
#define AE_PENDING      1

#define RING 16                                /* EXP_RESULTS_N, kernel/aether/experiment.h */

struct __attribute__((packed)) run {
    unsigned long seq;
    unsigned pid;
    int status;
    long value;
    unsigned steps, code_len;
};

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}

static void say(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    unsigned n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
}

static int has(const char *s, const char *word) {
    for (; *s; s++) {
        int i = 0;
        while (word[i] && s[i] == word[i]) i++;
        if (!word[i]) return 1;
    }
    return 0;
}

static long note(const char *kind, int n, char *v) {     /* lin/<kind>/<n> */
    char key[24] = "lin/";
    unsigned len = 0, i = 4;
    while (*kind) key[i++] = *kind++;
    key[i++] = '/';
    key[i++] = (char)('0' + n);
    key[i] = 0;
    long r = nsi(SYS_MEMORY_READ, (long)key, (long)v, (long)&len);
    v[r == 0 ? len : 0] = 0;
    return r;
}

static void human(void) {
    struct { unsigned long id; unsigned type, agent, status, pad; char data[512]; } a;
    char v[257];
    const long nap[2] = { 0, 200000000 };
    unsigned long last = 0;
    int asked = 0, n = 0;
    for (int t = 0, end = 0; t < 800 && !(end && n >= 3); t++) {
        a.id = last + 1;
        while (nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) == 0) {
            last = a.id++;
            if (a.type != ACTION_KEEP_FACT || a.status != AE_PENDING) continue;
            a.data[511] = 0;
            asked++;
            nsi(has(a.data, "seventy") ? SYS_REJECT_ACTION : SYS_APPROVE_ACTION, (long)last, 0, 0);
        }
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
        for (n = end = 0; n < 4 && note("facts", n, v) == 0; n++) end |= has(v, "the last one");
    }
    uline u;
    for (int i = 0; i < n; i++) {
        note("facts", i, v);
        ul_init(&u);
        ul_s(&u, "PRADYOS_VERIFY fact "); ul_s(&u, v);
        say(&u);
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_VERIFY asked="); ul_d(&u, asked);
    ul_s(&u, " facts="); ul_d(&u, n);
    say(&u);
}

static long claim(int slot, char *v) {
    char key[8] = { 'c', 'l', 'a', 'i', 'm', '/', (char)('0' + slot), 0 };
    unsigned n = 0;
    long r = nsi(SYS_MEMORY_READ, (long)key, (long)v, (long)&n);
    v[r == 0 ? n : 0] = 0;
    return r;
}

static void runs_of(const char *head, const struct run *r, int n, unsigned pid) {
    uline u;
    ul_init(&u);
    ul_s(&u, head);
    for (int k = 0; k < n; k++) {
        if (r[k].pid != pid) continue;
        ul_c(&u, ' ');
        if (r[k].status) { ul_c(&u, 'e'); ul_d(&u, r[k].status); }
        else ul_d(&u, r[k].value);
    }
    say(&u);
}

struct human { unsigned long last; unsigned pid; int asked; };

/* Show each new action of a type, approve the first `yes` and refuse the others. */
static void decide(struct human *h, unsigned type, const char *head, int yes) {
    struct { unsigned long id; unsigned type, agent, status, pad; char data[512]; } a;
    uline u;
    a.id = h->last + 1;
    while (nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) == 0) {
        h->last = a.id++;
        if (a.type != type || a.status != AE_PENDING) continue;
        a.data[511] = 0;
        for (char *p = a.data; *p; p++) if (*p == '\n') *p = '|';
        h->pid = a.agent;
        ul_init(&u);
        ul_s(&u, head); ul_s(&u, a.data);
        say(&u);
        nsi(++h->asked <= yes ? SYS_APPROVE_ACTION : SYS_REJECT_ACTION, (long)h->last, 0, 0);
    }
}

static void heal(void) {
    char v[257];
    const long nap[2] = { 0, 200000000 };
    struct human h = { 0, 0, 0 };
    uline u;
    for (int t = 0; t < 800 && h.asked < 3; t++) {
        decide(&h, ACTION_SPAWN_PROCESS, "PRADYOS_HEAL ", 2);
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_HEAL kept "); ul_d(&u, note("heal", 0, v)); ul_c(&u, ' '); ul_s(&u, v);
    ul_c(&u, ' '); ul_d(&u, note("heal", 1, v));
    say(&u);
}

static void world(void) {
    const long nap[2] = { 0, 200000000 };
    struct human h = { 0, 0, 0 };
    for (int t = 0; t < 800 && h.asked < 2; t++) {
        decide(&h, ACTION_SPAWN_PROCESS, "PRADYOS_HINT ", 1);
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    }
}

static const char *const g_file[3] = { "DESIGN.MD", "STUB.C", "GATE.SH" };

/* Open <dir><n>[/<file>]; the handle or the error. */
static long open_in(const char *name, int i, int flags) {      /* <name>.MD, .C or .SH */
    static const char *const end[3] = { ".MD", ".C", ".SH" };
    char p[40];
    int n = 0;
    while (*name) p[n++] = *name++;
    for (const char *e = end[i]; *e; ) p[n++] = *e++;
    p[n] = 0;
    return nsi(SYS_OPEN, (long)p, flags, 0600);
}

static int there(const char *name) {               /* so many of the three files */
    int k = 0;
    for (int i = 0; i < 3; i++) {
        long fd = open_in(name, i, 0);
        if (fd >= 0) { k++; nsi(SYS_CLOSE, fd, 0, 0); }
    }
    return k;
}

static long get(long fd, char *b, long max) {
    long n = 0, r;
    while (n < max && (r = nsi(SYS_READ, fd, (long)b + n, max - n)) > 0) n += r;
    nsi(SYS_CLOSE, fd, 0, 0);
    return n;
}

static void design(void) {
    struct { unsigned long id; unsigned type, agent, status, pad; char data[512]; } a;
    const long nap[2] = { 0, 50000000 };
    char b[4097];
    unsigned char h[32];
    unsigned long last = 0;
    int asked = 0;
    uline u;
    for (int t = 0; t < 4000 && asked < 4; t++) {
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
        a.id = last + 1;
        if (nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) != 0) continue;
        last = a.id;
        if (a.type != ACTION_KEEP_DESIGN || a.status != AE_PENDING) continue;
        a.data[511] = 0;
        for (char *p = a.data; *p; p++) if (*p == '\n') *p = '|';
        ul_init(&u);
        ul_s(&u, "PRADYOS_DESIGN asks "); ul_s(&u, a.data);
        say(&u);
        if (++asked == 1) continue;                        /* nobody decides */
        if (asked == 3) {
            long fd = open_in("/DRAFT0", 1, 0), n = get(fd, b, sizeof b);
            b[0] ^= 1;
            fd = open_in("/DRAFT0", 1, 0x201 /* O_WRONLY | O_TRUNC */);
            nsi(SYS_WRITE, fd, (long)b, n);
            nsi(SYS_CLOSE, fd, 0, 0);
        }
        nsi(asked < 4 ? SYS_APPROVE_ACTION : SYS_REJECT_ACTION, (long)last, 0, 0);
        for (int k = 0; k < 100 && there("/DRAFT0"); k++) nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
        ul_init(&u);
        ul_s(&u, "PRADYOS_DESIGN after "); ul_d(&u, asked);
        ul_s(&u, " drafts="); ul_d(&u, there("/DRAFT0"));
        ul_s(&u, " designs="); ul_d(&u, there("/DES0-0"));
        ul_c(&u, ' '); ul_d(&u, there("/DES0-1"));
        say(&u);
    }
    ul_init(&u);
    ul_s(&u, "PRADYOS_DESIGN kept");
    for (int i = 0; i < 3; i++) {
        long fd = open_in("/DES0-0", i, 0), n = fd < 0 ? 0 : get(fd, b, sizeof b);
        sha256(b, (unsigned long)n, h);
        ul_c(&u, '|'); ul_s(&u, g_file[i]); ul_c(&u, ' '); ul_d(&u, n); ul_c(&u, ' ');
        for (int k = 0; k < 16; k++) ul_c(&u, "0123456789abcdef"[h[k / 2] >> (k & 1 ? 0 : 4) & 15]);
    }
    say(&u);
}

/* The control window's number and how often it was drawn; -1 if it is not there or waits for the model. */
static long control_window(unsigned *gen) {
    struct { unsigned id, w, h; int x, y, z; unsigned focused; char title[16]; unsigned gen; } w[16];
    long n = nsi(SYS_SURFACE_POLL, (long)w, 16, 0);
    for (long i = 0; i < n; i++)
        if (has(w[i].title, "CONTROL") && !has(w[i].title, ":")) { *gen = w[i].gen; return w[i].id; }
    return -1;
}

static int mode_is(void) { return (int)nsi(SYS_GET_MODE, 0, 0, 0); }

/* Wait until the window has been drawn and is then still for a second. */
static void quiet(void) {
    const long nap[2] = { 0, 100000000 };
    unsigned was = 0, now = 0;
    for (int t = 0, still = 0; t < 600 && still < 10; t++) {
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
        if (control_window(&now) < 0) { still = 0; continue; }
        still = now == was && now ? still + 1 : 0;
        was = now;
    }
}

static void type(const char *s) {
    const long nap[2] = { 0, 20000000 };
    unsigned gen;
    long id = control_window(&gen);
    for (; *s; s++) {
        nsi(SYS_SURFACE_SENDKEY, id, (long)*s, 0);
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    }
}

/* Until the agent that was started has asked to write. */
static void waiting(void) {
    struct { unsigned long id; unsigned type, agent, status, pad; char data[512]; } a;
    const long nap[2] = { 0, 100000000 };
    for (int t = 0; t < 600; t++) {
        for (a.id = 1; nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) == 0; a.id++)
            if (a.status == AE_PENDING) return;
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    }
}

static void operator_(void) {
    /* A wish, and the key after the question (0: none is asked). */
    static const struct { const char *wish; char key; } w[] = {
        { "please ask me before anything happens\n", 'y' },
        { "go back to the fast way\n", 'x' },
        { "two things at once\n", 0 },
        { "heal something\n", 0 },
        { "remove everything\n", 0 },
        { "write me a note about rain\n", 'y' },
        { "yes, it may write that\n", 'y' },
        { "what happened\n", 'y' },
    };
    uline u;
    quiet();
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) {
        int before = mode_is();
        type(w[i].wish);
        quiet();
        int asked = mode_is();
        char k[2] = { w[i].key, 0 };
        if (k[0]) { type(k); quiet(); }
        if (i == 5) waiting();
        ul_init(&u);
        ul_s(&u, "PRADYOS_OPERATOR "); ul_d(&u, (int)i + 1);
        ul_s(&u, " mode="); ul_d(&u, before); ul_d(&u, asked); ul_d(&u, mode_is());
        say(&u);
    }
}

static void skill(void) {
    struct { unsigned long id; unsigned type, agent, status, pad; char data[512]; } a;
    const long nap[2] = { 0, 50000000 };
    char b[513];
    unsigned long last = 0;
    int trials = 0, asked = 0;
    uline u;
    for (int t = 0; t < 3000 && asked < 2; t++) {
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
        a.id = last + 1;
        if (nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) != 0) continue;
        last = a.id;
        if (a.status != AE_PENDING) continue;
        if (a.type == ACTION_SHELL) {
            trials++;
            nsi(SYS_APPROVE_ACTION, (long)last, 0, 0);
        }
        if (a.type != ACTION_KEEP_SKILL) continue;
        a.data[511] = 0;
        for (char *p = a.data; *p; p++) if (*p == '\n') *p = '|';
        ul_init(&u);
        ul_s(&u, "PRADYOS_SKILL asks "); ul_s(&u, a.data);
        say(&u);
        nsi(++asked == 1 ? SYS_APPROVE_ACTION : SYS_REJECT_ACTION, (long)last, 0, 0);
    }
    for (int k = 0; k < 40; k++) nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    long fd = nsi(SYS_OPEN, (long)"/hello.SKL", 0, 0), n = fd < 0 ? 0 : get(fd, b, sizeof b - 1);
    long no = nsi(SYS_OPEN, (long)"/files.SKL", 0, 0);
    b[n > 0 ? n : 0] = 0;
    for (char *p = b; *p; p++) if (*p == '\n') *p = '|';
    ul_init(&u);
    ul_s(&u, "PRADYOS_SKILL end trials="); ul_d(&u, trials);
    ul_s(&u, " refused="); ul_d(&u, no >= 0);
    ul_s(&u, " hello="); ul_s(&u, b);
    say(&u);
}

static void word(void) {
    struct { unsigned long id; unsigned type, agent, status, pad; char data[512]; } a;
    const long nap[2] = { 0, 100000000 };
    a.id = 1;
    for (int t = 0; t < 1500; t++, nsi(SYS_NANOSLEEP, (long)nap, 0, 0))
        while (nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) == 0) {
            a.data[511] = 0;
            if (a.status == AE_PENDING)
                nsi(has(a.data, "says no") ? SYS_REJECT_ACTION : SYS_APPROVE_ACTION, (long)a.id, 0, 0);
            a.id++;
        }
}

static void contest(void) {
    struct run r[RING];
    char v[257];
    const long nap[2] = { 0, 200000000 };
    struct human h = { 0, 0, 0 };
    int n = 0;
    uline u;
    for (int t = 0; t < 800 && !(h.asked >= 3 && note("contest", 0, v) == 0); t++) {
        decide(&h, ACTION_EVOLVE_GENOME, "PRADYOS_CONTEST ", 2);
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    }
    while (n < RING && nsi(SYS_EXP_RESULT, n, (long)&r[n], 0) == 0) n++;
    runs_of("PRADYOS_CONTEST runs", r, n, h.pid);
    ul_init(&u);
    ul_s(&u, "PRADYOS_CONTEST kept "); ul_d(&u, note("contest", 0, v)); ul_c(&u, ' '); ul_s(&u, v);
    say(&u);
}

static void invent(void) {
    struct run r[RING];
    char v[257];
    const long nap[2] = { 0, 200000000 };
    int n = 0;
    /* Until the three claims are there and one agent has had its five runs. */
    for (int t = 0; t < 500; t++) {
        int five = 0;
        for (n = 0; n < RING && nsi(SYS_EXP_RESULT, n, (long)&r[n], 0) == 0; n++) {
            int k = 0;
            for (int i = 0; i <= n; i++) k += r[i].pid == r[n].pid;
            five |= k == 5;
        }
        if (five && claim(0, v) == 0 && claim(1, v) == 0 && claim(3, v) == 0) break;
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    }
    for (int i = 0; i < n; i++) {
        int first = 1;
        for (int k = 0; k < i; k++) first &= r[k].pid != r[i].pid;
        if (!first) continue;
        runs_of("PRADYOS_INVENT runs", r, n, r[i].pid);
    }
    for (int s = 0; s < 4; s++) {
        uline u; ul_init(&u);
        ul_s(&u, "PRADYOS_INVENT claim"); ul_d(&u, s);
        ul_s(&u, " r="); ul_d(&u, claim(s, v)); ul_c(&u, ' ');
        ul_s(&u, v);
        say(&u);
    }
}

__attribute__((noreturn, force_align_arg_pointer, used)) void xmain(long *sp) {
    const char *part = sp[0] > 1 ? (const char *)sp[2] : "";
    if (part[0] == 'i') invent();
    if (part[0] == 'v') human();
    if (part[0] == 'c') contest();
    if (part[0] == 'h') heal();
    if (part[0] == 'w') world();
    if (part[0] == 'd') design();
    if (part[0] == 'u') operator_();
    if (part[0] == 's') skill();
    if (part[0] == 'l') word();
    for (;;) nsi(SYS_EXIT, 0, 0, 0);
}

__asm__(".globl _start\n_start:\n\tmov %rsp, %rdi\n\tand $-16, %rsp\n\tcall xmain\n\tud2\n");
