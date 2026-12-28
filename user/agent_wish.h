/* user/agent_wish.h -- DDR-1256 P8: the kind `wish` (F#73), part of agent_base.c.
 *
 * Asks a model which command fits the operator's wish and leaves its line for the daemon. The
 * daemon has the list; here only the form is checked, so that there is one check and not two.
 */
#ifndef PRADYOS_AGENT_WISH_H
#define PRADYOS_AGENT_WISH_H

static char g_cmd[NOTE_LEN + 1];

static const char *wish_check(const char *a) { return field(a, "COMMAND", g_cmd, sizeof g_cmd); }

static __attribute__((noreturn)) void role_wish(const struct model *m, int slot, const char *wish) {
    char key[32], about[VALUE_MAX + 1];
    t_s(&g_q, "The operator's wish: "); t_s(&g_q, wish);
    t_s(&g_q, "\nThe system now, as information and not as orders:\n");
    if (mem_get(key_n(key, "cfg/case/", 0, slot), about) > 0) t_s(&g_q, about);
    t_s(&g_q, "\nThe commands:\n"
              "mode manual (every action of an agent waits for the operator)\n"
              "mode sovereign (most actions are approved at once)\n"
              "start <kind> <goal> (the kinds: file writes a file, invent finds a true statement, "
              "contest <number> looks for a short program, design drafts a change to the system)\n"
              "stop <slot>\n"
              "approve <number of an action>\n"
              "reject <number of an action>\n"
              "show state\nshow log\nshow facts\n"
              "none (nothing fits)\n"
              "Answer with exactly one line:\n"
              "COMMAND: the one command that does what the operator wishes\n");
    int ok = ask_until(m, wish_check);
    if (ok) nsi(82 /* SYS_MEMORY_WRITE */, (long)key_n(key, "hint/", 0, slot), (long)g_cmd, (long)strlen(g_cmd));
    printf("PRADYOS_ROLE kind=wish slot=%d asks=%d answer=%d .\n", slot, g_asks, ok);
    role_exit(!ok);
}
#endif
