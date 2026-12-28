/* user/aether_roles.h -- DDR-1256: the daemon's side of the domain agents.
 *
 * `agent=<slot>:<kind>[@<model>]:<goal>` lines become jobs. Those of one slot run one after the
 * other. An agent's note is passed on to later agents of its kind only if it ended
 * with 0; the agent has no say in that. The notes live in /etc/aether/lineage.<kind>,
 * the last NOTES of each kind also in the shared memory.
 *
 * A claim of an inventor becomes a job `verify` on another model. If that ends with 0,
 * the claim is kept as a fact, like a note of the kind `facts`.
 */
#ifndef PRADYOS_AETHER_ROLES_H
#define PRADYOS_AETHER_ROLES_H
#include "rolecfg.h"

#define TASK_FLAG_ROLE 32u                     /* kernel/aether/aether.h */
#define TASK_FLAG_EXEC 64u
#define JOBS  16
#define KINDS 10

struct job { int slot, model; const char *kind, *goal; long pid; int state; };   /* 0 waits, 1 runs, 2 over */
struct kind { const char *name; char note[NOTES][NOTE_LEN + 1]; int n; };

static struct {
    struct model model[2];
    int nmodel, njob, nkind, nclaim, bad;
    struct job job[2 * JOBS];                  /* one more for each claim */
    char claim[JOBS][VALUE_MAX + 2];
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

/* agent=<slot>:<kind>[@<model>]:<goal>; 1 if it can be used. */
static int role_job(char *s) {
    if (g_role.njob == JOBS || s[0] < '0' || s[0] > '7' || s[1] != ':') return 0;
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
    g_role.job[g_role.njob++] = (struct job){ s[0] - '0', model, kind, goal, 0, 0 };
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
    for (unsigned c = 0; c < n && v[c]; c++)
        if ((unsigned char)v[c] < 0x20) v[c] = ' ';
    return (int)strlen(v);
}

/* Add a line of n bytes to a kind: in the shared memory and in its file. */
static int lineage_add(const char *kind, char *v, int n) {
    struct kind *k = kind_of(kind);
    char p[48];
    if (!k || !n || n > NOTE_LEN) return 0;
    lineage_keep(k, v);
    lineage_show(k);
    lineage_path(p, kind);
    long fd = nsi(SYS_OPEN, (long)p, 0x441 /* O_WRONLY|O_CREAT|O_APPEND */, 0600);
    v[n] = '\n';
    if (fd < 0 || nsi(6 /* SYS_WRITE */, fd, (long)v, n + 1) != n + 1 || nsi(126 /* SYS_FSYNC */, fd, 0, 0) != 0)
        printf("aetherd: cannot write %s\n", p);
    if (fd >= 0) nsi(SYS_CLOSE, fd, 0, 0);
    return 1;
}

/* The agent of a job has ended with 0: take over its note, or the fact it has checked. */
static int job_take(const struct job *j) {
    static char v[VALUE_MAX + 2];
    if (!strcmp(j->kind, "verify"))
        return fact_text(j->goal, v, NOTE_LEN + 1) && lineage_add("facts", v, (int)strlen(v));
    return lineage_add(j->kind, v, agent_text("out/", j->slot, v));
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
    char *c = g_role.claim[g_role.nclaim];
    if (g_role.nclaim == JOBS || !agent_text("claim/", j->slot, c)) return;
    g_role.nclaim++;
    for (int k = g_role.njob++; k > i + 1; k--) g_role.job[k] = g_role.job[k - 1];
    g_role.job[i + 1] = (struct job){ j->slot, other, "verify", c, 0, 0 };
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
            0, 0, 0, TASK_FLAG_ROLE | (runs_programs(next->kind) ? TASK_FLAG_EXEC : 0) };
        kind_of(next->kind);
        mem_put("cfg/model/", 0, slot, &g_role.model[next->model], sizeof g_role.model[0]);
        mem_put("cfg/goal/", 0, slot, next->goal, (long)strlen(next->goal));
        mem_put("out/", 0, slot, "", 1);       /* the note of the one before */
        scpy(task + 5, next->kind, 12);
        int n = (int)strlen(task);
        task[n] = ':'; task[n + 1] = (char)('0' + slot); task[n + 2] = 0;
        next->pid = nsi(SYS_SPAWN_TASK, (long)task, slot, (long)&b);
        next->state = next->pid > 0 ? 1 : 2;
        printf("aetherd: %s in slot %d is PID %ld\n", next->kind, slot, next->pid);
    }
    fflush(stdout);
}

static void roles_begin(void) {
    for (int i = 0; i < g_role.njob; i++)
        if (g_role.job[i].model >= g_role.nmodel) {
            g_role.job[i].state = 2;           /* there is no such model */
            g_role.bad++;
        }
    kind_of("facts");
    printf("PRADYOS_ROLES jobs=%d models=%d bad=%d .\n", g_role.njob, g_role.nmodel, g_role.bad);
    roles_start();
}

/* A child has ended; 1 if it was a domain agent. */
static int roles_ended(long pid, int st) {
    for (int i = 0; i < g_role.njob; i++) {
        struct job *j = &g_role.job[i];
        if (j->state != 1 || j->pid != pid) continue;
        int noted = st == 0 && job_take(j), left = 0;      /* RL2: 1 && */
        j->state = 2;
        if (st == 0 && !strcmp(j->kind, "invent")) claim_check(i);
        for (int k = 0; k < g_role.njob; k++) left += g_role.job[k].state != 2;
        printf("PRADYOS_ROLE_END kind=%s slot=%d exit=%d noted=%d left=%d .\n", j->kind, j->slot, st, noted, left);
        roles_start();
        return 1;
    }
    return 0;
}
#endif
