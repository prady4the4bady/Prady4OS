/* user/aether_control.h -- DDR-1256 P8: the control window (F#73), part of the daemon.
 *
 * `control=<slot>` opens a window. The operator types a wish, an agent of the kind `wish`
 * puts it to a model and leaves one line of text. That line is looked up in the list
 * below; the window says what would be done, in this file's words and not in the
 * model's, and it is done after `y` only.
 */
#ifndef PRADYOS_AETHER_CONTROL_H
#define PRADYOS_AETHER_CONTROL_H
#include "textwin.h"

#define CTL_YES_NS 60000000000ull

enum ctl_cmd { CTL_NONE, CTL_MODE, CTL_START, CTL_STOP, CTL_APPROVE, CTL_REJECT, CTL_STATE, CTL_LOG, CTL_FACTS };

struct ctl_action { unsigned long id; unsigned type, agent, status, pad; unsigned char data[512]; };

static struct {
    enum { CTL_OFF, CTL_TYPES, CTL_ASKS, CTL_WAITS } st;
    long win;
    char wish[NOTE_LEN + 1];
    int n;
    unsigned long long until;
    enum ctl_cmd cmd;                          /* what `y` would do */
    unsigned long arg;                         /* a mode, a slot, or an action */
    char job[VALUE_MAX + 2];
} g_ctl;

static unsigned long long ctl_now(void) { return *(volatile unsigned long long *)0x00007FFFFFF00000ull; }

static void ctl_show(void) {
    tw_redraw();
    nsi(61 /* SYS_SURFACE_SET_TITLE */, g_ctl.win, (long)(g_ctl.st == CTL_ASKS ? "CONTROL: asking" : "CONTROL"), 0);
    nsi(50 /* SYS_SURFACE_COMMIT */, g_ctl.win, 300, 200);
}

/* A line in the window, and on the console for whoever reads the log. */
static void ctl_say(const char *s) {
    printf("PRADYOS_CONTROL %s .\n", s);
    fflush(stdout);
    for (; *s; s++) tw_put(*s);
    tw_put('\n');
}

static void ctl_prompt(void) {
    g_ctl.st = CTL_TYPES;
    g_ctl.n = 0;
    g_ctl.wish[0] = 0;
    tw_put('>'); tw_put(' ');
    ctl_show();
}

static struct job *slot_runs(int slot) {
    for (int i = 0; i < g_role.njob; i++)
        if (g_role.job[i].slot == slot && g_role.job[i].state < 2) return &g_role.job[i];
    return 0;
}

static struct job *wish_job(void) {
    for (int i = 0; i < g_role.njob; i++)
        if (!strcmp(g_role.job[i].kind, "wish")) return &g_role.job[i];
    return 0;
}

static void add_u(char *d, unsigned long v, int max) {
    char num[24], *p = num + sizeof num - 1;
    *p = 0;
    do *--p = (char)('0' + v % 10); while (v /= 10);
    add(d, p, max);
}

static const char *act_name(unsigned type) {   /* ACTION_*, kernel/aether/aether.h */
    static const char *const name[28] = {
        [1] = "write a file", [2] = "print", [3] = "start work", [5] = "read a file", [6] = "delete a file",
        [7] = "send a message", [8] = "read memory", [9] = "change an agent's code", [10] = "propose an idea",
        [11] = "run a program", [12] = "go on with a contest", [13] = "use the network", [22] = "type into a window",
        [23] = "open a shell", [24] = "tune the system", [25] = "keep a fact", [26] = "keep a design",
        [27] = "keep a skill",
    };
    return type < 28 && name[type] ? name[type] : "another action";
}

/* What the model may know: idle slots and waiting actions, without the actions' content. */
static void wish_about(char *d, int max) {
    static struct ctl_action a;
    scpy(d, "idle slots:", max);
    for (int i = 0; i < 8; i++)
        if (!slot_own(i) && !slot_runs(i)) { add(d, " ", max); add_u(d, (unsigned long)i, max); }
    add(d, "\nactions that wait:", max);
    int n = 0;
    for (a.id = 1; n < 4 && nsi(162 /* SYS_UI */, 3 /* UI_ACTION */, (long)&a, sizeof a) == 0; a.id++) {
        if (a.status != 1 /* AE_PENDING */) continue;
        add(d, n++ ? ", " : " ", max);
        add_u(d, a.id, max); add(d, " (", max); add(d, act_name(a.type), max);
        add(d, ", PID ", max); add_u(d, a.agent, max); add(d, ")", max);           /* OC6: and the content */
    }
    if (!n) add(d, " none", max);
}

/* The operator has pressed Enter. */
static void wish_ask(void) {
    static char about[VALUE_MAX];
    struct job *j = wish_job();
    tw_put('\n');
    if (!j || j->state != 3) {
        ctl_say("There is no model in the config.");
        ctl_prompt();
        return;
    }
    wish_about(about, sizeof about);
    mem_put("cfg/case/", 0, j->slot, about, (long)strlen(about));
    g_ctl.st = CTL_ASKS;
    ctl_show();
    j->state = 0;
    roles_start();
}

static int is(const char *t, const char *word) { return !strcmp(t, word); }     /* OC3: strncmp */

static int number(const char *s, unsigned long *v) {       /* digits only */
    int n = 0;
    for (*v = 0; s[n] >= '0' && s[n] <= '9' && n < 18; n++) *v = *v * 10 + (unsigned long)(s[n] - '0');
    return n && !s[n];
}

/* Look the model's line up in the list; say what it means. 0: it is not on it. */
static int ctl_plan(char *t) {
    static const char *const kind[] = { "file ", "invent ", "contest ", "design " };
    static char say[VALUE_MAX + 64];
    static struct ctl_action a;
    unsigned long v;
    g_ctl.cmd = CTL_NONE;
    if (is(t, "none")) { ctl_say("Nothing on my list fits that wish."); return 1; }
    if (is(t, "mode manual") || is(t, "mode sovereign")) {
        g_ctl.cmd = CTL_MODE;
        g_ctl.arg = t[5] == 's';
        ctl_say(g_ctl.arg ? "Sovereign mode: most actions of agents are approved without you."
                          : "Manual mode: every action of an agent waits for you.");
    } else if (!strncmp(t, "start ", 6)) {
        int k = 0, slot = 0;
        for (int i = 0; i < 4; i++) k |= !strncmp(t + 6, kind[i], strlen(kind[i]));        /* OC4: 1 | */
        char *g = strchr(t + 6, ' ');
        while (slot < 8 && (slot_own(slot) || slot_runs(slot))) slot++;
        if (!k || !g || !g[1]) return 0;
        if (slot == 8) { ctl_say("No slot is idle."); return 1; }
        *g++ = 0;
        scpy(g_ctl.job, "0:", sizeof g_ctl.job);
        g_ctl.job[0] = (char)('0' + slot);
        add(g_ctl.job, t + 6, sizeof g_ctl.job); add(g_ctl.job, ":", sizeof g_ctl.job); add(g_ctl.job, g, sizeof g_ctl.job);
        scpy(say, "Start an agent of the kind ", sizeof say);
        add(say, t + 6, sizeof say); add(say, " with the goal: ", sizeof say); add(say, g, sizeof say);
        ctl_say(say);
        g_ctl.cmd = CTL_START;
    } else if (!strncmp(t, "stop ", 5) && number(t + 5, &v) && v < 8) {
        const struct job *j = slot_runs((int)v);
        if (!j || j->state != 1 || slot_own((int)v)) { ctl_say("No agent runs in that slot."); return 1; }
        g_ctl.arg = (unsigned long)j->pid;
        scpy(say, "Stop the agent ", sizeof say); add(say, j->kind, sizeof say); add(say, " in slot ", sizeof say);
        add_u(say, v, sizeof say); add(say, " with the goal: ", sizeof say); add(say, j->goal, sizeof say);
        ctl_say(say);
        g_ctl.cmd = CTL_STOP;
    } else if ((!strncmp(t, "approve ", 8) && number(t + 8, &v)) || (!strncmp(t, "reject ", 7) && number(t + 7, &v))) {
        a.id = v;
        if (nsi(162, 3, (long)&a, sizeof a) != 0 || a.id != v || a.status != 1) {
            ctl_say("No action with that number waits.");
            return 1;
        }
        g_ctl.cmd = t[0] == 'a' ? CTL_APPROVE : CTL_REJECT;
        g_ctl.arg = v;
        scpy(say, t[0] == 'a' ? "Approve action " : "Reject action ", sizeof say); add_u(say, v, sizeof say);
        add(say, " of PID ", sizeof say); add_u(say, a.agent, sizeof say); add(say, ": ", sizeof say);
        add(say, act_name(a.type), sizeof say);
        ctl_say(say);
        /* All of the content, to its last byte that is not 0. */
        int n = sizeof a.data;
        char part[COLS + 1];
        while (n && !a.data[n - 1]) n--;
        for (int i = 0; i < n; i += COLS) {                /* OC5: the model's line */
            int k = 0;
            for (; k < COLS && i + k < n; k++) {
                unsigned char c = a.data[i + k];
                part[k] = c >= 0x20 && c < 0x7f ? (char)c : '|';
            }
            part[k] = 0;
            ctl_say(part);
        }
    } else if (is(t, "show state")) {
        g_ctl.cmd = CTL_STATE;
        ctl_say("Show the state of the system.");
    } else if (is(t, "show log")) {
        g_ctl.cmd = CTL_LOG;
        ctl_say("Show the end of the kernel's log.");
    } else if (is(t, "show facts")) {
        g_ctl.cmd = CTL_FACTS;
        ctl_say("Show the approved facts.");
    } else {
        return 0;
    }
    return 1;
}

static void ctl_lines(char *s) {
    while (*s) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        if (*s) ctl_say(s);
        if (!e) break;
        s = e + 1;
    }
}

static void ctl_do(void) {
    static char pic[WORLD_PARTS * WORLD_PART + 1];
    long r = 0;
    int n;
    struct step last[ROWS - 2];
    const struct kind *k;
    switch (g_ctl.cmd) {
    case CTL_MODE:    r = nsi(SYS_SET_MODE, (long)g_ctl.arg, 0, 0); break;
    case CTL_STOP:    r = nsi(36 /* SYS_KILL_AGENT */, (long)g_ctl.arg, 0, 0); break;
    case CTL_APPROVE: r = nsi(33 /* SYS_APPROVE_ACTION */, (long)g_ctl.arg, 0, 0); break;
    case CTL_REJECT:  r = nsi(34 /* SYS_REJECT_ACTION */, (long)g_ctl.arg, 0, 0); break;
    case CTL_START:
        r = -1;
        if (g_role.ntext < TEXTS) {
            char *t = g_role.text[g_role.ntext];
            scpy(t, g_ctl.job, VALUE_MAX + 2);
            if (role_job(t)) { g_role.ntext++; r = 0; roles_start(); }
        }
        break;
    case CTL_STATE:
        world_picture(pic, sizeof pic);
        ctl_lines(pic);
        k = kind_of("world");
        if (k && k->n) ctl_say(k->note[k->n - 1]);
        return;
    case CTL_LOG:
        n = log_tail(-1, last, ROWS - 2);
        for (int i = 0; i < n; i++) {
            scpy(pic, "PID ", sizeof pic); add_u(pic, last[i].pid, sizeof pic);
            add(pic, ": ", sizeof pic); add(pic, step_name(last[i].result), sizeof pic);
            ctl_say(pic);
        }
        return;
    case CTL_FACTS:
        k = kind_of("facts");
        for (int i = 0; k && i < k->n; i++) ctl_say(k->note[i]);
        if (!k || !k->n) ctl_say("There are none.");
        return;
    case CTL_NONE: return;
    }
    ctl_say(r < 0 ? "That did not work." : "Done.");
}

/* The agent `wish` has ended. */
static void wish_ended(int slot, int st) {
    static char t[VALUE_MAX + 2];
    if (st != 0 || !agent_text("hint/", slot, t)) {
        ctl_say("There was no usable answer.");
        ctl_prompt();
        return;
    }
    if (!ctl_plan(t)) ctl_say("The model's answer is not on my list.");
    if (g_ctl.cmd == CTL_NONE) {
        ctl_prompt();
        return;
    }
    ctl_say("Do it? y or n");
    g_ctl.st = CTL_WAITS;                      /* OC1: ctl_do(); ctl_prompt(); */
    g_ctl.until = ctl_now() + CTL_YES_NS;
    ctl_show();
}

/* The keys since the last look. */
static void control_look(void) {
    long c;
    int typed = 0;
    if (g_ctl.st == CTL_OFF) return;
    while ((c = nsi(56 /* SYS_SURFACE_GETKEY */, g_ctl.win, 0, 0)) >= 0) {
        if (g_ctl.st == CTL_WAITS) {
            tw_put(c >= 0x20 && c < 0x7f ? (char)c : ' ');
            tw_put('\n');
            if (c == 'y') ctl_do();                        /* OC2: 1 || */
            else ctl_say("Not done.");
            ctl_prompt();
        } else if (g_ctl.st == CTL_TYPES) {
            typed = 1;
            if (c == '\n' || c == '\r') {
                if (g_ctl.n) { wish_ask(); typed = 0; }
            } else if (c == '\b' || c == 0x7f) {
                if (g_ctl.n) { g_ctl.wish[--g_ctl.n] = 0; tw_put('\b'); }
            } else if (c >= 0x20 && c < 0x7f && g_ctl.n < NOTE_LEN) {
                g_ctl.wish[g_ctl.n++] = (char)c;
                g_ctl.wish[g_ctl.n] = 0;
                tw_put((char)c);
            }
        }
    }
    if (typed) ctl_show();
    if (g_ctl.st == CTL_WAITS && ctl_now() > g_ctl.until) {
        ctl_say("Not done: nobody answered.");
        ctl_prompt();
    }
}

/* control=<slot>; 1 if it can be used. */
static int role_control(const char *s) {
    if (wish_job() || s[0] < '0' || s[0] > '7' || s[1]) return 0;
    g_role.job[g_role.njob++] = (struct job){ s[0] - '0', 0, "wish", g_ctl.wish, 0, 3, 0, 0, 0, 0 };
    return 1;
}

static void control_start(void) {
    if (!wish_job()) return;
    g_ctl.win = nsi(48 /* SYS_SURFACE_CREATE */, TW_W, TW_H, 0);
    long va = g_ctl.win < 0 ? -1 : nsi(49 /* SYS_SURFACE_MAP */, g_ctl.win, 0, 0);
    if (va < 0) {
        printf("aetherd: no control window (%ld, %ld)\n", g_ctl.win, va);
        return;
    }
    tw_open((unsigned char *)va);
    ctl_say("What shall I do?");
    ctl_prompt();
    nsi(54 /* SYS_SURFACE_RAISE */, g_ctl.win, 0, 0);
}
#endif
