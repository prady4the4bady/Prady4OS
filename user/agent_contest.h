/* user/agent_contest.h -- DDR-1256 P4: the kind `contest` (F#70), part of agent_base.c.
 *
 * Looks for the cheapest program that gives a number. A line is one program and its
 * descendants. The kernel runs them and says what they cost; a human decides about
 * every generation.
 */
#ifndef PRADYOS_AGENT_CONTEST_H
#define PRADYOS_AGENT_CONTEST_H

#define LINES 4                                /* in the first generation, then 2 */
#define GENERATIONS 4
#define TRIED (LINES + 2 * (GENERATIONS - 1))

struct line { char prog[sizeof g_prog]; int cost; };            /* 0: has none */
struct __attribute__((packed)) run {           /* exp_result_t, kernel/aether/experiment.h */
    unsigned long seq;
    unsigned pid;
    int status;
    long value;
    unsigned steps, code_len;
};

static unsigned char g_tried[TRIED][CODE_MAX];
static int g_tried_n[TRIED], g_ntried;

static const char *contest_check(const char *a) {
    const char *why = field(a, "PROGRAM", g_prog, sizeof g_prog);
    if (why || (why = assemble(g_prog))) return why;
    for (int i = 0; i < g_ncode; i += g_code[i] == 1 ? 9 : g_code[i] == 8 ? 2 : 1)
        if (g_code[i] == 1) {                              /* PUSH: 8 bytes, the lowest first */
            int high = g_code[i + 1] > 9;                  /* CT1: 0 */
            for (int k = 2; k < 9; k++) high |= g_code[i + k];
            if (high) return "a number is not one of 0 to 9";
        }
    for (int t = 0; t < g_ntried; t++) {
        int i = 0;
        while (i < g_ncode && g_tried_n[t] == g_ncode && g_tried[t][i] == g_code[i]) i++;
        if (i == g_ncode) return "that program has been tried";    /* CT2: 0 && */
    }
    return 0;
}

/* Run g_code. What it cost, from the kernel's record; 0 if it does not give `want`. */
static int contest_run(long want) {
    struct run r, mine = { 0, 0, 0, 0, 0, 0 };
    long v = 0, me = nsi(2 /* SYS_GETPID */, 0, 0, 0);
    if (g_ntried < TRIED) {
        memcpy(g_tried[g_ntried], g_code, (size_t)g_ncode);
        g_tried_n[g_ntried++] = g_ncode;
    }
    if (nsi(100 /* SYS_RUN_EXPERIMENT */, (long)g_code, g_ncode, (long)&v) != 0) return 0;
    nap(400);                                              /* 60 calls a second, and 16 here */
    for (int i = 0; i < 16 && nsi(101 /* SYS_EXP_RESULT */, i, (long)&r, 0) == 0; i++)
        if (r.pid == (unsigned)me && r.seq > mine.seq) mine = r;
    return mine.seq && mine.status == 0 && mine.value == want ? (int)(mine.code_len + mine.steps) : 0;
}

static void contest_sort(struct line *l, int n) {          /* the cheapest first */
    for (int i = 1; i < n; i++)
        for (int k = i; k && l[k].cost && (!l[k - 1].cost || l[k].cost < l[k - 1].cost); k--) {
            struct line x = l[k];
            l[k] = l[k - 1];
            l[k - 1] = x;
        }
}

static __attribute__((noreturn)) void role_contest(const struct model *m, int slot, const char *goal) {
    static struct line line[LINES], best;
    static char pl[512];
    char key[32];
    long want = 0;
    int gen = 0, runs = 0;
    if (!number(&goal, &want) || *goal) role_exit(2);
    t_s(&g_q, "Write a program that gives this number and is as cheap as possible.\n");
    t_s(&g_q, MACHINE);
    t_s(&g_q, "Here PUSH takes only the numbers 0 to 9. The cost of a program is its bytes plus its steps.\n"
              "Answer with exactly this line:\n"
              "PROGRAM: PUSH 6, PUSH 7, MUL, HALT\n");
    int base = g_q.n;
    for (int g = 1; g <= GENERATIONS; g++) {
        int better = 0;
        for (int i = 0; i < (g == 1 ? LINES : 2); i++) {
            struct line *l = &line[i];
            if (g > 1 && !l->cost) continue;
            if (l->cost) {
                t_s(&g_q, "The program so far is "); t_s(&g_q, l->prog);
                t_s(&g_q, " and costs "); t_d(&g_q, l->cost);
                t_s(&g_q, ". Write a cheaper one.\n");
            }
            int ok = ask_until(m, contest_check), cost = 0;
            g_q.n = base;
            g_q.p[base] = 0;
            if (!ok) continue;
            runs++;
            cost = contest_run(want);
            if (!cost || (l->cost && cost >= l->cost)) continue;       /* CT6: only !cost */
            memcpy(l->prog, g_prog, sizeof g_prog);
            l->cost = cost;
            better++;
        }
        contest_sort(line, g == 1 ? LINES : 2);
        if (!better) break;
        struct text t = { pl, 0, sizeof pl, 0 };
        t_s(&t, "generation "); t_d(&t, g); t_s(&t, " for "); t_d(&t, want);
        for (int i = 0; i < 2; i++) {
            if (!line[i].cost) continue;
            t_s(&t, "\n"); t_d(&t, line[i].cost); t_s(&t, ": "); t_s(&t, line[i].prog);
        }
        if (propose(12 /* ACTION_EVOLVE_GENOME */, pl, t.n + 1) != AE_APPROVED) break;   /* CT5 */
        best = line[0];
        gen = g;
    }
    struct text t = { g_note, 0, sizeof g_note, 0 };
    t_d(&t, want); t_s(&t, " for "); t_d(&t, best.cost); t_s(&t, ": "); t_s(&t, best.prog);
    if (gen) nsi(82 /* SYS_MEMORY_WRITE */, (long)key_n(key, "out/", 0, slot), (long)g_note, t.n);
    printf("PRADYOS_ROLE kind=contest slot=%d generations=%d cost=%d runs=%d .\n", slot, gen, best.cost, runs);
    role_exit(gen ? 0 : 1);
}
#endif
