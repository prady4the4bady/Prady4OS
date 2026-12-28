/* user/agent_heal.h -- DDR-1256 P5: the kind `heal` (F#67), part of agent_base.c.
 *
 * The daemon starts it behind an agent that has failed. It sees what the daemon and the
 * kernel know about that agent, asks for a better goal, and a human decides about the trial.
 */
#ifndef PRADYOS_AGENT_HEAL_H
#define PRADYOS_AGENT_HEAL_H

static const char *g_sick_kind, *g_sick_goal;
static char g_goal[NOTE_LEN + 1], g_pair[NOTE_LEN + 1];

static const char *heal_check(const char *a) {
    const char *why = field(a, "DIAGNOSIS", g_note, sizeof g_note);
    if (why || (why = field(a, "GOAL", g_goal, sizeof g_goal))) return why;
    if (!strcmp(g_goal, g_sick_goal)) return "GOAL is the old goal";
    return heal_pair(g_sick_kind, g_sick_goal, g_goal, g_pair) ? 0 : "GOAL is too long or has => in it";
}

static __attribute__((noreturn)) void role_heal(const struct model *m, int slot, const char *goal) {
    static char about[VALUE_MAX + 1], err[VALUE_MAX + 1], pl[512];
    char key[32], *rest;
    long verdict = 0;
    if (mem_get(key_n(key, "cfg/case/", 0, slot), about) <= 0 || !(rest = strchr(about, ' '))) role_exit(2);
    *rest++ = 0;
    g_sick_kind = about;
    g_sick_goal = goal;
    t_s(&g_q, "An agent has failed. It is of the kind "); t_s(&g_q, about);
    t_s(&g_q, " and "); t_s(&g_q, rest);
    t_s(&g_q, "\nIts goal was: "); t_s(&g_q, goal);
    if (mem_get(key_n(key, "err/", 0, slot), err) > 0) {
        t_s(&g_q, "\nIts last answer was refused: "); t_s(&g_q, err);
    }
    t_s(&g_q, "\nFind out why it failed and write a better goal for it.\n"
              "Answer with exactly these two lines:\n"
              "DIAGNOSIS: why it failed, one line\n"
              "GOAL: the new goal, one line\n");
    if (ask_until(m, heal_check)) {
        struct text t = { pl, 0, sizeof pl, 0 };
        t_s(&t, g_pair); t_s(&t, "\n"); t_s(&t, g_note);
        nsi(82 /* SYS_MEMORY_WRITE */, (long)key_n(key, "out/", 0, slot), (long)g_goal, (long)strlen(g_goal));
        verdict = propose(3 /* ACTION_SPAWN_PROCESS */, pl, t.n + 1);
    }
    printf("PRADYOS_ROLE kind=heal slot=%d asks=%d verdict=%ld .\n", slot, g_asks, verdict);
    role_exit(verdict == AE_APPROVED ? 0 : 1);             /* HL3: verdict > 0 */
}
#endif
