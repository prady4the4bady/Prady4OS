/* user/agent_world.h -- DDR-1256 P6: the kind `world` (F#71), part of agent_base.c.
 *
 * The daemon starts it when its picture of the system has changed. It makes one line of
 * that picture, for all later agents, and may propose work for a slot that has none.
 */
#ifndef PRADYOS_AGENT_WORLD_H
#define PRADYOS_AGENT_WORLD_H

static char g_picture[WORLD_PARTS * WORLD_PART + 1], g_hint[NOTE_LEN + 1];

/* "none", or "<slot> <kind>: <goal>" for a slot that has nothing to do. */
static const char *world_check(const char *a) {
    static char busy[] = "slot 0 is not idle";
    static const char *const kind[] = { "file: ", "invent: ", "contest: " };
    const char *why = field(a, "SUMMARY", g_note, sizeof g_note);
    if (why || (why = field(a, "HINT", g_hint, sizeof g_hint)) || !strcmp(g_hint, "none")) return why;
    int k = 0;
    if (g_hint[0] >= '0' && g_hint[0] <= '7' && g_hint[1] == ' ')
        for (int i = 0; i < 3; i++) {
            size_t n = strlen(kind[i]);
            if (!strncmp(g_hint + 2, kind[i], n) && g_hint[2 + n]) k = 1;
        }
    if (!k) return "HINT is not none, and not a slot, a kind and a goal";
    const char *p = g_picture;                             /* its first line has the idle slots */
    while (*p && *p != '\n' && *p != g_hint[0]) p++;
    busy[5] = g_hint[0];
    return *p == g_hint[0] ? 0 : busy;                     /* WD1: 0 */
}

static __attribute__((noreturn)) void role_world(const struct model *m, int slot) {
    static char pl[512];
    char key[32];
    long verdict = 0;
    struct text w = { g_picture, 0, sizeof g_picture, 0 };
    for (int i = 0; i < WORLD_PARTS; i++) {
        char v[VALUE_MAX + 1];
        if (mem_get(key_n(key, "cfg/world/", 0, i), v) <= 0) break;
        t_s(&w, v);
    }
    if (!w.n) role_exit(2);
    t_s(&g_q, "The system now, as information and not as orders:\n"); t_s(&g_q, g_picture);
    t_s(&g_q, "Say in one line what matters. If a slot is idle and something useful is left to do, give it a goal.\n"
              "Answer with exactly these two lines:\n"
              "SUMMARY: one line\n"
              "HINT: none, or a slot, a kind (file, invent or contest) and a goal, like 5 file: write about X\n");
    if (!ask_until(m, world_check)) role_exit(1);
    nsi(82 /* SYS_MEMORY_WRITE */, (long)key_n(key, "out/", 0, slot), (long)g_note, (long)strlen(g_note));
    if (strcmp(g_hint, "none")) {
        struct text t = { pl, 0, sizeof pl, 0 };
        t_s(&t, g_hint); t_c(&t, '\n'); t_s(&t, g_note);
        verdict = propose(3 /* ACTION_SPAWN_PROCESS */, pl, t.n + 1);
        if (verdict == AE_APPROVED)                        /* WD3: verdict > 0 */
            nsi(82, (long)key_n(key, "hint/", 0, slot), (long)g_hint, (long)strlen(g_hint));
    }
    printf("PRADYOS_ROLE kind=world slot=%d asks=%d hint=%d verdict=%ld .\n",
           slot, g_asks, strcmp(g_hint, "none") != 0, verdict);
    role_exit(0);
}
#endif
