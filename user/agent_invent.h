/* user/agent_invent.h -- DDR-1256 P2: the kind `invent` (F#69), part of agent_base.c.
 *
 * The model writes a sentence, a small program and what the program will give. The
 * KERNEL runs the program (DDR-1034) and says what it gave. Only a prediction that
 * came true becomes a claim. It is still a claim and not a fact: the model wrote the
 * sentence and the program, so the value says nothing about the sentence.
 */
#ifndef PRADYOS_AGENT_INVENT_H
#define PRADYOS_AGENT_INVENT_H

#define INVENT_RUNS 5
#define CODE_MAX    256                        /* EXP_MAX_CODE, kernel/aether/experiment.h */

static char g_claim[121], g_prog[161], g_expect[24];
static unsigned char g_code[CODE_MAX];
static int g_ncode;
static long g_want;

static const char MACHINE[] =
    "The programs are for a stack machine.\n"
    "It knows whole numbers of 64 bits, at most 32 on the stack, and does at most 4096 steps:\n"
    "PUSH n puts n on the stack. ADD, SUB, MUL take two and put the result (SUB: the lower\n"
    "minus the upper). DUP doubles the top, DROP removes it, SWAP exchanges the upper two.\n"
    "JNZ d takes the top; if it is not 0 the program goes on d bytes after the JNZ (d may be\n"
    "negative; PUSH is 9 bytes long, JNZ 2, all others 1). HALT ends, the top is the result.\n";

static char *put_long(char *end, long v) {     /* backwards from `end`; the first digit */
    unsigned long u = v < 0 ? 0ul - (unsigned long)v : (unsigned long)v;
    *--end = 0;
    do *--end = (char)('0' + u % 10); while (u /= 10);
    if (v < 0) *--end = '-';
    return end;
}

static void t_d(struct text *t, long v) {
    char b[24];
    t_s(t, put_long(b + sizeof b, v));
}

/* A whole number at *s, up to a separator; 0 if it is none or does not fit. */
static int number(const char **s, long *out) {
    const char *p = *s;
    int neg = *p == '-';
    unsigned long u = 0, max = 0x7ffffffffffffffful + (unsigned long)neg;
    p += neg;
    if (*p < '0' || *p > '9') return 0;
    for (; *p >= '0' && *p <= '9'; p++) {
        unsigned d = (unsigned)(*p - '0');
        if (u > (max - d) / 10) return 0;
        u = u * 10 + d;
    }
    *out = (long)(neg ? 0ul - u : u);
    *s = p;
    return 1;
}

/* Translate a program text into g_code; 0, or what is wrong with it. */
static const char *assemble(const char *s) {
    static const char *const op[] = { "HALT", "PUSH", "ADD", "SUB", "MUL", "DUP", "DROP", "SWAP", "JNZ" };
    static char why[64];
    g_ncode = 0;
    for (;;) {
        while (*s == ' ' || *s == ',') s++;
        if (!*s) return g_ncode ? 0 : "PROGRAM is empty";
        char w[16];
        int n = 0;
        while (alnum(*s) && n < 15) w[n++] = *s++;
        w[n] = 0;
        unsigned k = 0;
        while (k < 9 && strcmp(w, op[k])) k++;
        long v = 0;
        int size = k == 1 ? 9 : k == 8 ? 2 : 1;
        while (*s == ' ') s++;
        int bad = k == 9 || (size > 1 && !number(&s, &v)) || (k == 8 && (v < -128 || v > 127));
        while (*s == ' ') s++;
        if (bad || (*s && *s != ',')) {
            struct text t = { why, 0, sizeof why, 0 };
            t_s(&t, "PROGRAM cannot be read at "); t_s(&t, w);
            return why;
        }
        if (g_ncode + size > CODE_MAX) return "PROGRAM is too long";
        g_code[g_ncode++] = (unsigned char)k;
        for (int i = 1; i < size; i++, v >>= 8) g_code[g_ncode++] = (unsigned char)v;
    }
}

static const char *invent_check(const char *a) {
    const char *why = field(a, "CLAIM", g_claim, sizeof g_claim), *e = g_expect;
    if (why || (why = field(a, "PROGRAM", g_prog, sizeof g_prog)) ||
        (why = field(a, "EXPECT", g_expect, sizeof g_expect)) ||
        (why = field(a, "NOTE", g_note, sizeof g_note)) || (why = assemble(g_prog)))
        return why;
    return number(&e, &g_want) && !*e ? 0 : "EXPECT is not a whole number";
}

static __attribute__((noreturn)) void role_invent(const struct model *m, int slot) {
    t_s(&g_q, "You find out something by writing small programs.\n");
    t_s(&g_q, MACHINE);
    t_s(&g_q, "Answer with exactly these four lines:\n"
              "CLAIM: what you have found out, one sentence\n"
              "PROGRAM: PUSH 6, PUSH 7, MUL, HALT\n"
              "EXPECT: the number the program will give\n"
              "NOTE: what a later agent should know, one line\n");
    int runs = 0, ok = 0;
    long value = 0;
    while (!ok && runs < INVENT_RUNS && ask_until(m, invent_check)) {
        long r = nsi(100 /* SYS_RUN_EXPERIMENT */, (long)g_code, g_ncode, (long)&value);
        if (r == -1 /* no right to */) break;
        runs++;
        ok = r == 0 && value == g_want;                    /* IV1: r == 0 */
        t_s(&g_q, "Your program ");                        /* IV2: ok || (…) */
        t_s(&g_q, g_prog);
        if (r == 0) {
            t_s(&g_q, " gave "); t_d(&g_q, value);
            t_s(&g_q, ", you expected "); t_d(&g_q, g_want);
        } else {
            t_s(&g_q, r == -40 ? " was stopped after 4096 steps" :
                      r == -75 ? " put too much on the stack" : " is wrong: something was missing on the stack, a jump left it, or it has no HALT");
        }
        t_s(&g_q, ".\n");
    }
    char key[32], v[VALUE_MAX];
    struct text t = { v, 0, sizeof v, 0 };
    t_d(&t, value); t_s(&t, "; "); t_s(&t, g_prog); t_s(&t, "; "); t_s(&t, g_claim);
    if (t.over) ok = 0;
    if (ok) {                                              /* IV3: runs */
        ok = nsi(82 /* SYS_MEMORY_WRITE */, (long)key_n(key, "claim/", 0, slot), (long)v, t.n) == 0;
        nsi(82, (long)key_n(key, "out/", 0, slot), (long)g_note, (long)strlen(g_note));
    }
    printf("PRADYOS_ROLE kind=invent slot=%d runs=%d claim=%d value=%ld .\n", slot, runs, ok, value);
    role_exit(ok ? 0 : 1);
}
#endif
