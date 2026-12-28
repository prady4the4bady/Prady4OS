/* user/aether_roles.h -- DDR-1256: the daemon's side of the domain agents.
 *
 * `agent=<slot>:<kind>[@<model>]:<goal>` lines become jobs. Those of one slot run one after the
 * other. An agent's note is passed on to later agents of its kind only if it ended
 * with 0; the agent has no say in that. The notes live in /etc/aether/lineage.<kind>,
 * the last NOTES of each kind also in the shared memory.
 *
 * A claim of an inventor becomes a job `verify` on another model. If that ends with 0,
 * the claim is kept as a fact, like a note of the kind `facts`.
 *
 * With `heal=yes` a job that failed is followed by a job `heal`, and that one, if a human
 * agreed, by a trial with another goal. A trial that ends with 0 is kept as a note
 * of the kind `heal`: the old goal is replaced by the new one at later starts.
 *
 * `world=<slot>:<seconds>`: a picture of the system at each period, and if it is another one
 * than the last, the agent `world` makes a summary of it and may propose a job.
 * `control=<slot>`: the operator's window, aether_control.h.
 * `skills=<addr>:<port>`: where the kind `skill` gets lists of commands.
 */
#ifndef PRADYOS_AETHER_ROLES_H
#define PRADYOS_AETHER_ROLES_H
#include "rolecfg.h"
#include "sha256.h"

#define TASK_FLAG_ROLE 32u                     /* kernel/aether/aether.h */
#define TASK_FLAG_EXEC 64u
#define JOBS  16
#define KINDS 10
#define CASE_LOG 8                             /* so many entries of the audit log for a healer */

#define HINTS 16                               /* jobs that `world` may add */
#define ALL   (JOBS + HINTS)
#define TEXTS (4 * ALL)                        /* a claim, a repair, a kept repair, a hint for each */

struct job {
    int slot, model; const char *kind, *goal; long pid; int state;   /* 0 waits, 1 runs, 2 over, 3 rests */
    const char *was;                           /* a trial: the goal that failed */
    const char *of; int of_model;              /* a healer: whom it heals */
    int st;                                    /* over: the exit code */
};
struct kind { const char *name; char note[NOTES][NOTE_LEN + 1]; int n; };

static struct {
    struct model model[2], source;
    int nmodel, njob, nkind, ntext, bad, heal, nhint, period;
    unsigned long long next;                   /* when to look at the system again */
    struct job job[4 * ALL];                  /* with its healer, its trial and its verifier */
    char text[TEXTS][VALUE_MAX + 2];
    struct kind kind[KINDS];
} g_role;

static void scpy(char *d, const char *s, int max) {
    int n = 0;
    for (; s[n] && n < max - 1; n++) d[n] = s[n];
    d[n] = 0;
}

/* model=<addr>:<port>/<name>; 1 if it can be used. */
static int role_model(char *s) {
    char *name = strchr(s, '/');
    struct model *m = &g_role.model[g_role.nmodel];
    if (g_role.nmodel == 2 || !name || !name[1] || strlen(name + 1) >= sizeof m->name) return 0;
    *name++ = 0;
    if (!parse_hostport(s, m->addr, &m->port)) return 0;
    scpy(m->name, name, sizeof m->name);
    if (g_role.nmodel) {                       /* the same one twice is no second opinion */
        int i = 0;
        while (i < 16 && m->addr[i] == g_role.model[0].addr[i]) i++;
        if (i == 16 && m->port == g_role.model[0].port && !strcmp(m->name, g_role.model[0].name)) return 0;
    }
    g_role.nmodel++;
    return 1;
}

/* These two keep their slot for themselves and rest between their runs. */
static int own_kind(const char *kind) { return !strcmp(kind, "world") || !strcmp(kind, "wish"); }

static int slot_own(int slot) {
    for (int i = 0; i < g_role.njob; i++)
        if (g_role.job[i].slot == slot && own_kind(g_role.job[i].kind)) return 1;
    return 0;
}

/* <slot>:<kind>[@<model>]:<goal>, from an agent= line or a hint; 1 if it can be used. */
static int role_job(char *s) {
    if (g_role.njob >= 4 * ALL - 4 || s[0] < '0' || s[0] > '7' || s[1] != ':') return 0;
    char *kind = s + 2, *goal = kind;
    int model = 0;
    while (*goal >= 'a' && *goal <= 'z') goal++;
    if (goal == kind || goal - kind > 10) return 0;
    if (*goal == '@' && (goal[1] == '0' || goal[1] == '1')) {
        model = goal[1] - '0';
        *goal = 0;
        goal += 2;
    }
    if (*goal != ':' || !goal[1] || strlen(goal + 1) >= VALUE_MAX) return 0;
    *goal++ = 0;
    if (!strcmp(kind, "heal") || own_kind(kind)) return 0;     /* only the daemon starts these */
    g_role.job[g_role.njob++] = (struct job){ s[0] - '0', model, kind, goal, 0, 0, 0, 0, 0, 0 };
    return 1;
}

/* world=<slot>:<seconds>; 1 if it can be used. */
static int role_source(const char *s) {
    return !g_role.source.port && parse_hostport(s, g_role.source.addr, &g_role.source.port);
}

static int role_world(const char *s) {
    int sec = 0, i = 2;
    if (g_role.period || s[0] < '0' || s[0] > '7' || s[1] != ':') return 0;
    while (s[i] >= '0' && s[i] <= '9' && sec < 10000) sec = sec * 10 + s[i++] - '0';
    if (s[i] || sec < 10 || sec > 3600) return 0;
    g_role.period = sec;
    g_role.job[g_role.njob++] = (struct job){ s[0] - '0', 0, "world", "-", 0, 3, 0, 0, 0, 0 };
    return 1;
}

static long mem_put(const char *head, const char *kind, int n, const void *v, long len) {
    char k[32];
    int i = 0;
    while (*head) k[i++] = *head++;
    if (kind) {
        while (*kind) k[i++] = *kind++;
        k[i++] = '/';
    }
    k[i++] = (char)('0' + n);
    k[i] = 0;
    return nsi(82 /* SYS_MEMORY_WRITE */, (long)k, (long)v, len);
}

static void lineage_path(char p[48], const char *kind) {
    scpy(p, "/etc/aether/lineage.", 48);
    scpy(p + strlen(p), kind, 16);
}

/* Keep a note as the newest of its kind. */
static void lineage_keep(struct kind *k, const char *note) {
    if (k->n == NOTES) {
        for (int i = 1; i < NOTES; i++) memcpy(k->note[i - 1], k->note[i], NOTE_LEN + 1);
        k->n--;
    }
    scpy(k->note[k->n++], note, NOTE_LEN + 1);
}

static void lineage_show(const struct kind *k) {
    for (int i = 0; i < k->n; i++)
        mem_put("lin/", k->name, i, k->note[i], (long)strlen(k->note[i]));
}

static struct kind *kind_of(const char *name) {
    for (int i = 0; i < g_role.nkind; i++)
        if (!strcmp(g_role.kind[i].name, name)) return &g_role.kind[i];
    if (g_role.nkind == KINDS) return 0;
    struct kind *k = &g_role.kind[g_role.nkind++];
    k->name = name;
    /* The notes of earlier starts: the last lines of the file. RL6: return k; */
    static char tail[(NOTE_LEN + 1) * NOTES + 1];
    char p[48];
    lineage_path(p, name);
    long fd = nsi(SYS_OPEN, (long)p, 0, 0);
    if (fd < 0) return k;
    long max = (long)sizeof tail - 1, end = nsi(10 /* SYS_LSEEK */, fd, 0, 2), from = end > max ? end - max : 0;
    nsi(10, fd, from, 0);
    long n = 0, got;
    while (n < max && (got = nsi(SYS_READ, fd, (long)&tail[n], max - n)) > 0) n += got;
    nsi(SYS_CLOSE, fd, 0, 0);
    tail[n] = 0;
    char *s = tail;
    if (from) {                                /* perhaps in the middle of a line */
        while (*s && *s != '\n') s++;
        if (*s) s++;
    }
    while (*s) {
        char *e = strchr(s, '\n');
        if (!e) break;                         /* cut off while it was written */
        *e = 0;
        if (*s) lineage_keep(k, s);
        s = e + 1;
    }
    lineage_show(k);
    return k;
}

/* What an agent left under a key, as one line; its length. */
static int agent_text(const char *head, int slot, char v[VALUE_MAX + 2]) {
    char key[16];
    unsigned n = 0;
    scpy(key, head, sizeof key - 1);
    int i = (int)strlen(key);
    key[i] = (char)('0' + slot);
    key[i + 1] = 0;
    if (nsi(83 /* SYS_MEMORY_READ */, (long)key, (long)v, (long)&n) != 0 || n > VALUE_MAX) n = 0;
    v[n] = 0;
    clean(v);                                  /* HM7: delete */
    for (char *c = v; (c = strchr(c, '\n')) != 0; ) *c = ' ';
    return (int)strlen(v);
}

/* Add a line of n bytes to a kind: in the shared memory and in its file. A summary of
 * `world` has no file: it is old after a restart. */
static int lineage_add(const char *kind, char *v, int n) {
    struct kind *k = kind_of(kind);
    char p[48];
    if (!k || !n || n > NOTE_LEN) return 0;
    lineage_keep(k, v);
    lineage_show(k);
    if (!strcmp(kind, "world")) return 1;
    lineage_path(p, kind);
    long fd = nsi(SYS_OPEN, (long)p, 0x441 /* O_WRONLY|O_CREAT|O_APPEND */, 0600);
    v[n] = '\n';
    if (fd < 0 || nsi(6 /* SYS_WRITE */, fd, (long)v, n + 1) != n + 1 || nsi(126 /* SYS_FSYNC */, fd, 0, 0) != 0)
        printf("aetherd: cannot write %s\n", p);
    if (fd >= 0) nsi(SYS_CLOSE, fd, 0, 0);
    return 1;
}

/* ---- DDR-1258 4.3: what a human has approved for a process, from the kernel. That the
 * process says so counts for nothing: its program may not be ours any more. ---------- */
static struct { unsigned long id; unsigned type, agent, status, pad; char data[512]; } g_given;

static int given(long pid, unsigned type) {
    g_given.type = type;
    g_given.agent = (unsigned)pid;
    if (nsi(162 /* SYS_UI */, 4 /* UI_GIVEN */, (long)&g_given, sizeof g_given) != 0) return 0;
    g_given.data[511] = 0;
    return !clean(g_given.data);               /* what the human saw is what is used. HM8: 1 | */
}

#define AGENTVOL 0x1000000     /* O_AGENTVOL: the agents' volume, not ours */

/* A new file on the agents' volume. It must not be there yet: whoever has it open could
 * change it afterwards. */
static int fat_new(const char *path, const char *b, long n) {
    long fd = nsi(SYS_OPEN, (long)path, AGENTVOL | 0xC1 /* O_WRONLY|O_CREAT|O_EXCL */, 0600);
    if (fd < 0) return 0;
    int ok = nsi(6 /* SYS_WRITE */, fd, (long)b, n) == n && nsi(126 /* SYS_FSYNC */, fd, 0, 0) == 0;
    nsi(SYS_CLOSE, fd, 0, 0);
    if (!ok) nsi(68 /* SYS_UNLINK */, (long)path, AGENTVOL, 0);
    return ok;
}

static void add_n(char *d, int v, int max) {
    char num[12], *p = num + sizeof num - 1;
    *p = 0;
    do *--p = (char)('0' + v % 10); while (v /= 10);
    scpy(d + strlen(d), p, max - (int)strlen(d));
}

/* /DRAFT<slot>, or /DES<slot>-<n>, with the end of file i. */
static const char *design_name(char p[32], int slot, int n, int i) {
    static const char *const end[3] = { ".MD", ".C", ".SH" };
    scpy(p, n < 0 ? "/DRAFT" : "/DES", 32);
    add_n(p, slot, 32);
    if (n >= 0) { scpy(p + strlen(p), "-", 2); add_n(p, n, 32); }
    scpy(p + strlen(p), end[i], 5);
    return p;
}

static void drafts_drop(int slot) {
    char p[32];
    for (int i = 0; i < 3; i++) nsi(68 /* SYS_UNLINK */, (long)design_name(p, slot, -1, i), AGENTVOL, 0);      /* LI11: i < 0 */
}

/* The record says "/DRAFT<slot> goal", and for each file "name length hash". The drafts are
 * read once, and what was compared is what is written. The record DES*.MD is the last:
 * where it is, all three are. */
static int design_take(const struct job *j) {
    static const char *const name[3] = { "DESIGN.MD ", "STUB.C ", "GATE.SH " };
    static char b[3][4098];
    char p[32], h[17];
    long len[3];
    if (!given(j->pid, 26 /* ACTION_KEEP_DESIGN */)) return 0;
    const char *s = strchr(g_given.data, '\n');
    for (int i = 0; i < 3; i++) {
        unsigned char d[32];
        long want = 0, n = 0, got;
        if (!s || strncmp(++s, name[i], strlen(name[i]))) return 0;
        for (s += strlen(name[i]); *s >= '0' && *s <= '9' && want < 5000; s++) want = want * 10 + *s - '0';
        long fd = nsi(SYS_OPEN, (long)design_name(p, j->slot, -1, i), AGENTVOL, 0);
        if (fd < 0) return 0;
        while (n < 4097 && (got = nsi(SYS_READ, fd, (long)&b[i][n], 4097 - n)) > 0) n += got;
        nsi(SYS_CLOSE, fd, 0, 0);
        b[i][n] = 0;
        sha256(b[i], (unsigned long)n, d);
        for (int k = 0; k < 16; k++) h[k] = "0123456789abcdef"[d[k / 2] >> (k & 1 ? 0 : 4) & 15];
        h[16] = 0;
        if (n != want || *s != ' ' || strncmp(s + 1, h, 16)) return 0;      /* LI5: 0 && */
        if ((long)strlen(b[i]) != n || clean(b[i])) return 0;                    /* HM9: 0 && */
        len[i] = n;
        s = strchr(s, '\n');
    }
    for (int n = 0; n < 1000; n++) {
        int i = 2;
        while (i >= 0 && fat_new(design_name(p, j->slot, n, i), b[i], len[i])) i--;
        if (i < 0) {
            printf("PRADYOS_ROLE_KEPT %s .\n", design_name(p, j->slot, n, 0));
            return 1;
        }
        while (++i < 3) nsi(68, (long)design_name(p, j->slot, n, i), AGENTVOL, 0);
    }
    return 0;
}

/* The record says "name", "says: text", and then all of the skill. */
static int skill_take(const struct job *j) {
    char p[32] = "/";
    int n = 0;
    if (!given(j->pid, 27 /* ACTION_KEEP_SKILL */)) return 0;      /* LI9: return 1 */
    const char *s = g_given.data;
    for (; (*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '-'; s++)
        if (n++ < 15) p[n] = *s;
    if (n < 1 || n > 15 || *s != '\n' || !(s = strchr(s + 1, '\n'))) return 0;
    scpy(p + 1 + n, ".SKL", 5);
    if (!fat_new(p, s + 1, (long)strlen(s + 1))) return 0;
    printf("PRADYOS_ROLE_KEPT %s .\n", p);
    return 1;
}

/* The record of a healer says "kind: old goal => new goal" in its first line: the new goal. */
static char *heal_goal(const struct job *h) {
    char *s = g_given.data, *e = strchr(s, '\n');
    const char *part[] = { h->of, ": ", h->goal, " => " };
    if (e) *e = 0;
    for (int i = 0; i < 4; i++) {
        if (strncmp(s, part[i], strlen(part[i]))) return 0;
        s += strlen(part[i]);
    }
    return *s ? s : 0;
}

/* The agent of a job has ended with 0. Has a human approved what that stands for? */
static int job_proven(const struct job *j) {
    static char v[NOTE_LEN + 1];
    if (!strcmp(j->kind, "verify"))                            /* LI1: return 1 */
        return given(j->pid, 25 /* ACTION_KEEP_FACT */) && fact_text(j->goal, v, sizeof v) && !strcmp(v, g_given.data);
    if (!strcmp(j->kind, "heal")) return given(j->pid, 3 /* ACTION_SPAWN_PROCESS */) && heal_goal(j);      /* LI2 */
    if (!strcmp(j->kind, "design")) return design_take(j);
    if (!strcmp(j->kind, "skill")) return skill_take(j);
    return 1;
}

/* The agent of a job has ended well: take over its note, or the fact it has checked. */
static int job_take(const struct job *j) {
    static char v[VALUE_MAX + 2];
    if (!strcmp(j->kind, "verify"))
        return fact_text(j->goal, v, NOTE_LEN + 1) && lineage_add("facts", v, (int)strlen(v));
    if (!strcmp(j->kind, "heal") || !strcmp(j->kind, "wish")) return 0;
    return lineage_add(j->kind, v, agent_text("out/", j->slot, v));
}

/* Put a job directly behind job i. */
static void job_behind(int i, struct job j) {
    for (int k = g_role.njob++; k > i + 1; k--) g_role.job[k] = g_role.job[k - 1];
    g_role.job[i + 1] = j;
}

static void add(char *d, const char *s, int max) { scpy(d + strlen(d), s, max - (int)strlen(d)); }

/* The kernel's audit log. */
struct step { unsigned pid, result; };

static const char *step_name(unsigned r) {
    static const char *const word[38] = {       /* AR_*, kernel/aether/aether.h */
        [1] = "asked for an action", [2] = "action approved", [3] = "action refused", [4] = "action expired",
        [5] = "out of memory", [6] = "too many calls", [7] = "not allowed", [10] = "connected",
        [11] = "blocked by privacy mode", [21] = "wrote memory", [22] = "read memory", [23] = "stopped",
        [24] = "went on", [28] = "mode changed", [29] = "budget used up", [30] = "rolled back", [31] = "blocked by policy",
        [33] = "blocked by firewall",
    };
    return r < 38 && word[r] ? word[r] : "other";
}

/* The last `cap` entries of a process, oldest first; pid -1: of all, without the traffic of the
 * shared memory, which would hide everything else. */
static int log_tail(long pid, struct step *out, int cap) {
    static struct { unsigned long ts; unsigned pid, type; unsigned long id; unsigned result, pad; } e[64];
    struct { unsigned long from, first; } cur = { 1, 0 };
    int n = 0;
    long got;
    while ((got = nsi(37 /* SYS_READ_AUDIT */, (long)e, 64, (long)&cur)) > 0) {
        for (long i = 0; i < got; i++) {
            if (pid < 0 ? e[i].result == 21 || e[i].result == 22 : e[i].pid != (unsigned)pid) continue;     /* HL2: 0 && */
            if (n == cap) memmove(out, out + 1, (size_t)--n * sizeof *out);
            out[n++] = (struct step){ e[i].pid, e[i].result };
        }
        cur.from = cur.first + (unsigned long)got;
    }
    return n;
}

/* Job i has failed: a healer comes next, on the other model if there is one. */
static void heal_start(int i, int st) {
    static char about[VALUE_MAX];
    const struct job j = g_role.job[i];
    if (!g_role.heal || j.was || !strcmp(j.kind, "heal") || !strcmp(j.kind, "verify") ||
        own_kind(j.kind)) return;   /* HL5, HL7 */
    char num[12], *p = num + sizeof num - 1;
    unsigned u = (unsigned)st;
    *p = 0;
    do *--p = (char)('0' + u % 10); while (u /= 10);
    scpy(about, j.kind, sizeof about);
    add(about, " ended with exit code ", sizeof about);
    add(about, p, sizeof about);
    add(about, ". Its last steps in the kernel's log: ", sizeof about);
    struct step last[CASE_LOG];
    int steps = log_tail(j.pid, last, CASE_LOG);
    for (int k = 0; k < steps; k++) {
        if (k) add(about, ", ", sizeof about);
        add(about, step_name(last[k].result), sizeof about);
    }
    mem_put("cfg/case/", 0, j.slot, about, (long)strlen(about));
    int other = g_role.nmodel == 2 ? !j.model : j.model;
    job_behind(i, (struct job){ j.slot, other, "heal", j.goal, 0, 0, 0, j.kind, j.model, 0 });
}

/* Job i was a healer, and a human agreed: the trial comes next. */
static void trial_start(int i) {
    const struct job h = g_role.job[i];
    char *t = g_role.text[g_role.ntext], *goal = heal_goal(&h);       /* LI2: agent_text("out/") */
    if (g_role.ntext == TEXTS || !goal) return;
    scpy(t, goal, VALUE_MAX);
    g_role.ntext++;
    job_behind(i, (struct job){ h.slot, h.of_model, h.of, t, 0, 0, h.goal, 0, 0, 0 });
}

/* A trial is over: keep the repair, or go back to the old goal. */
static void trial_ended(const struct job *j, int st) {
    static char v[NOTE_LEN + 2];
    int keep = st == 0 && heal_pair(j->kind, j->was, j->goal, v) &&                /* HL4: 1 */
               lineage_add("heal", v, (int)strlen(v));
    printf("PRADYOS_ROLE_HEAL slot=%d %s .\n", j->slot, keep ? "kept" : "taken back");
}

/* Was the goal of job j repaired at an earlier start? */
static void heal_known(struct job *j) {
    const struct kind *k = kind_of("heal");
    size_t a = strlen(j->kind), b = strlen(j->goal);
    for (int i = k ? k->n - 1 : -1; i >= 0; i--) {             /* the newest first. HL6: -1 */
        const char *s = k->note[i];
        if (strncmp(s, j->kind, a) || strncmp(s + a, ": ", 2) || strncmp(s + a + 2, j->goal, b) ||
            strncmp(s + a + 2 + b, " => ", 4) || g_role.ntext == TEXTS)
            continue;
        scpy(g_role.text[g_role.ntext], s + a + b + 6, VALUE_MAX);
        j->goal = g_role.text[g_role.ntext++];
        printf("PRADYOS_ROLE_HEAL slot=%d used .\n", j->slot);
        return;
    }
}

/* Job i was an inventor and has left a claim: the next job of its slot is a verifier,
 * on the other model. */
static void claim_check(int i) {
    const struct job *j = &g_role.job[i];
    int other = !j->model;                     /* VF2: j->model */
    if (other >= g_role.nmodel) {              /* VF6: other = j->model */
        printf("PRADYOS_ROLE_UNCHECKED slot=%d: there is no second model .\n", j->slot);
        return;
    }
    char *c = g_role.text[g_role.ntext];
    if (g_role.ntext == TEXTS || !agent_text("claim/", j->slot, c)) return;
    g_role.ntext++;
    job_behind(i, (struct job){ j->slot, other, "verify", c, 0, 0, 0, 0, 0, 0 });
}

static int runs_programs(const char *kind) {
    return !strcmp(kind, "invent") || !strcmp(kind, "verify") || !strcmp(kind, "contest");
}

/* Start the next job of every slot in which none runs. */
static void roles_start(void) {
    for (int slot = 0; slot < 8; slot++) {
        struct job *next = 0;
        for (int i = g_role.njob - 1; i >= 0; i--) {
            if (g_role.job[i].slot != slot) continue;
            if (g_role.job[i].state == 1) { next = 0; break; }
            if (g_role.job[i].state == 0) next = &g_role.job[i];
        }
        if (!next) continue;
        char task[32] = "role:";
        const struct { unsigned long ticks, bytes; unsigned actions, flags; } b = {
            0, 0, 0, TASK_FLAG_ROLE | (runs_programs(next->kind) ? TASK_FLAG_EXEC : 0) |
                     (!strcmp(next->kind, "skill") ? TASK_FLAG_SHELL : 0) };
        kind_of(next->kind);
        mem_put("cfg/model/", 0, slot, &g_role.model[next->model], sizeof g_role.model[0]);
        mem_put("cfg/goal/", 0, slot, next->goal, (long)strlen(next->goal));
        mem_put("out/", 0, slot, "", 1);       /* the note of the one before */
        if (!next->of) mem_put("err/", 0, slot, "", 1);
        mem_put("hint/", 0, slot, "", 1);
        scpy(task + 5, next->kind, 12);
        int n = (int)strlen(task);
        task[n] = ':'; task[n + 1] = (char)('0' + slot); task[n + 2] = 0;
        next->pid = nsi(SYS_SPAWN_TASK, (long)task, slot, (long)&b);
        next->state = next->pid > 0 ? 1 : 2;
        printf("aetherd: %s in slot %d is PID %ld\n", next->kind, slot, next->pid);
    }
    fflush(stdout);
}

static struct job *world_job(void) {
    for (int i = 0; i < g_role.njob; i++)
        if (!strcmp(g_role.job[i].kind, "world")) return &g_role.job[i];
    return 0;
}

/* The picture: which slots are idle, what each one did last, the windows, the facts. */
static void world_picture(char *d, int max) {
    static struct { unsigned id, w, h; int x, y, z; unsigned focused; char title[16]; unsigned gen; } win[16];
    char line[96], num[] = "0";
    int nfact = 0;
    scpy(d, "idle slots:", max);
    for (int pass = 0; pass < 2; pass++) {
        for (int slot = 0; slot < 8; slot++) {
            const struct job *last = 0;
            for (int i = 0; i < g_role.njob; i++)
                if (g_role.job[i].slot == slot && g_role.job[i].state && (!last || last->state != 1)) last = &g_role.job[i];
            num[0] = (char)('0' + slot);
            if (slot_own(slot)) continue;
            if (!pass) {
                if (!last || last->state != 1) { add(d, " ", max); add(d, num, max); }
            } else if (last) {
                add(d, "slot ", max); add(d, num, max); add(d, ": ", max); add(d, last->kind, max);
                scpy(line, last->goal, 81);
                add(d, ", goal: ", max); add(d, line, max);
                add(d, last->state == 1 ? ", working\n" : last->st ? ", failed\n" : ", ended well\n", max);     /* WD5 */
            }
        }
        if (!pass) add(d, "\n", max);
    }
    long n = nsi(51 /* SYS_SURFACE_POLL */, (long)win, 16, 0);
    add(d, "windows:", max);
    for (unsigned id = 0; id < 16; id++)       /* by number, so that a click is no change. WD4: 0 */
        for (long i = 0; i < n; i++)
            if (win[i].id == id) { scpy(line, win[i].title, 17); add(d, " ", max); add(d, line, max); }
    for (int i = 0; i < g_role.nkind; i++)
        if (!strcmp(g_role.kind[i].name, "facts")) nfact = g_role.kind[i].n;
    num[0] = (char)('0' + nfact);              /* at most NOTES */
    add(d, "\nnew facts: ", max); add(d, num, max); add(d, "\n", max);
}

/* Is it time, and has something changed? Then ask the agent `world`. */
static void world_look(void) {
    static char now[WORLD_PARTS * WORLD_PART + 1], was[sizeof now];
    static int same;
    if (!g_role.period || *(volatile unsigned long long *)0x00007FFFFFF00000ull < g_role.next) return;
    g_role.next = *(volatile unsigned long long *)0x00007FFFFFF00000ull + (unsigned long long)g_role.period * 1000000000ull;
    struct job *j = world_job();
    if (!j || j->state != 3) return;           /* it still runs, or there is no model */
    world_picture(now, sizeof now);
    if (!strcmp(now, was)) {                   /* WD2: 0 && */
        if (!same++) printf("PRADYOS_WORLD same .\n");
        fflush(stdout);
        return;
    }
    same = 0;
    scpy(was, now, sizeof was);
    for (int i = 0, n = (int)strlen(now); i < WORLD_PARTS; i++) {
        int from = i * WORLD_PART, len = n - from > WORLD_PART ? WORLD_PART : n - from;
        mem_put("cfg/world/", 0, i, len > 0 ? &now[from] : "", len > 0 ? len : 1);
    }
    j->state = 0;
    roles_start();
}

/* The agent `world` has ended with 0: a hint that a human approved becomes a job. */
static void hint_take(long pid) {
    char *t = g_role.text[g_role.ntext];
    if (g_role.ntext == TEXTS || !given(pid, 3 /* ACTION_SPAWN_PROCESS */)) return;      /* LI3: agent_text("hint/") */
    scpy(t, g_given.data, VALUE_MAX);
    if (strchr(t, '\n')) *strchr(t, '\n') = 0;
    if (t[1] != ' ') return;
    t[1] = ':';                                /* "0 file: goal" -> "0:file:goal" */
    char *c = strchr(t + 2, ':');
    if (!c || c[1] != ' ' || g_role.nhint == HINTS) return;
    for (c++; (c[0] = c[1]) != 0; c++) ;
    if (!role_job(t)) return;
    g_role.ntext++;
    g_role.nhint++;
}

static void roles_begin(void) {
    for (int i = 0; i < g_role.njob; i++)
        for (int k = 0; k < g_role.njob; k++)
            if (k != i && own_kind(g_role.job[k].kind) && g_role.job[k].slot == g_role.job[i].slot && g_role.job[k].state != 2) {
                g_role.job[k].state = 2;       /* the slot is not its own */
                g_role.bad++;
            }
    g_role.next = *(volatile unsigned long long *)0x00007FFFFFF00000ull + (unsigned long long)g_role.period * 1000000000ull;
    for (int i = 0; i < g_role.njob; i++)
        if (g_role.job[i].model >= g_role.nmodel) {
            g_role.job[i].state = 2;           /* there is no such model */
            g_role.bad++;
        }
    kind_of("facts");
    if (g_role.source.port) nsi(82 /* SYS_MEMORY_WRITE */, (long)"cfg/source", (long)&g_role.source, sizeof g_role.source);
    for (int i = 0; i < g_role.njob; i++) heal_known(&g_role.job[i]);
    printf("PRADYOS_ROLES jobs=%d models=%d bad=%d .\n", g_role.njob, g_role.nmodel, g_role.bad);
    roles_start();
}

static void wish_ended(int slot, int st);      /* aether_control.h */

/* A child has ended; 1 if it was a domain agent. */
static int roles_ended(long pid, int st) {
    for (int i = 0; i < g_role.njob; i++) {
        struct job *j = &g_role.job[i];
        if (j->state != 1 || j->pid != pid) continue;
        int end = st;
        if (st == 0 && !job_proven(j)) {
            printf("PRADYOS_ROLE_UNPROVEN kind=%s slot=%d .\n", j->kind, j->slot);
            st = 1;
        }
        int noted = st == 0 && job_take(j), left = 0;      /* RL2: 1 && */
        if (!strcmp(j->kind, "design")) drafts_drop(j->slot);
        j->state = own_kind(j->kind) ? 3 : 2;
        j->st = st;
        if (j->was) trial_ended(j, st);
        if (st == 0 && !strcmp(j->kind, "invent")) claim_check(i);
        if (st == 0 && !strcmp(j->kind, "heal")) trial_start(i);
        if (st == 0 && !strcmp(j->kind, "world")) hint_take(pid);
        if (!strcmp(j->kind, "wish")) wish_ended(j->slot, st);
        if (st != 0 && st != 2) heal_start(i, st);
        for (int k = 0; k < g_role.njob; k++) left += g_role.job[k].state < 2;
        j = &g_role.job[i];
        printf("PRADYOS_ROLE_END kind=%s slot=%d exit=%d noted=%d left=%d .\n", j->kind, j->slot, end, noted, left);
        roles_start();
        return 1;
    }
    return 0;
}
#endif
