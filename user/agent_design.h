/* user/agent_design.h -- DDR-1256 P7: the kind `design` (F#66), part of agent_base.c.
 *
 * Makes three texts out of a request: a design record, a C stub and a gate. They are
 * drafts until a human has approved exactly these bytes, and texts after that: nothing
 * in the system compiles or starts them.
 */
#ifndef PRADYOS_AGENT_DESIGN_H
#define PRADYOS_AGENT_DESIGN_H
#include "sha256.h"

#define DESIGN_ASKS 30                         /* an action expires after 60 s */

static const char *const g_dname[3] = { "DESIGN.MD", "STUB.C", "GATE.SH" };
static char g_dbuf[sizeof g_ans];              /* the answer, cut into the three */
static struct { char *p; int n; } g_dfile[3];

static int has_line(const char *s, const char *line) {
    size_t n = strlen(line);
    for (; s; s = strchr(s, '\n')) {
        if (*s == '\n') s++;
        if (!strncmp(s, line, n) && (s[n] == '\n' || !s[n])) return 1;
    }
    return 0;
}

static const char *design_check(const char *a) {
    static char why[96];
    static const char *const head[] = { "## Why", "## What changes", "## Risks", "## Test" };
    struct text w = { why, 0, sizeof why, 0 };
    char *s = g_dbuf, *body = 0;
    int cur = -1, over = 0;
    memcpy(g_dbuf, a, strlen(a) + 1);
    memset(g_dfile, 0, sizeof g_dfile);
    while (*s == '\n' || *s == ' ') s++;
    if (strncmp(s, "NOTE: ", 6)) return "it does not begin with NOTE";
    char *e = strchr(s, '\n');
    if (!e || e == s + 6 || e - s - 6 > NOTE_LEN) return "NOTE is empty or too long";
    memcpy(g_note, s + 6, (size_t)(e - s - 6));
    g_note[e - s - 6] = 0;
    for (s = e + 1; *s; s = e + 1) {
        e = strchr(s, '\n');
        if (!e) e = s + strlen(s);
        int last = !*e, file = !strncmp(s, "FILE: ", 6);
        over = e - s == 3 && !strncmp(s, "END", 3);
        if ((file || over) && cur >= 0) {
            g_dfile[cur].p = body;
            g_dfile[cur].n = (int)(s - body);
        }
        if (file) {
            char c = *e;
            *e = 0;
            for (cur = 0; cur < 3 && strcmp(s + 6, g_dname[cur]); ) cur++;
            if (cur == 3 || g_dfile[cur].p) {              /* DN1: such a file is skipped */
                t_s(&w, "FILE "); t_s(&w, s + 6);
                t_s(&w, cur == 3 ? " is not one of DESIGN.MD, STUB.C and GATE.SH" : " is there twice");
                return why;
            }
            *e = c;
            body = last ? e : e + 1;
        } else if (!over && cur < 0 && e != s) {
            return "there is text in front of the first FILE";
        }
        if (last || over) break;
    }
    if (!over) return "END is missing";
    while (*e == '\n' || *e == ' ') e++;
    if (*e) return "there is text after END";              /* a cut in GATE.SH */
    for (int i = 0; i < 3; i++)
        if (g_dfile[i].n < 2) {
            t_s(&w, "FILE "); t_s(&w, g_dname[i]); t_s(&w, " is missing or empty");
            return why;
        }
    char *d = g_dfile[0].p, c = d[g_dfile[0].n];
    const char *miss = 0;
    d[g_dfile[0].n] = 0;
    for (int i = 0; i < 4 && !miss; i++)
        if (!has_line(d, head[i])) miss = head[i];         /* DN2: 0 && */
    d[g_dfile[0].n] = c;
    if (!miss) return 0;
    t_s(&w, "DESIGN.MD has no line "); t_s(&w, miss);
    return why;
}

/* DRAFT<slot>.MD, .C, .SH; and DES<slot>-<n> with the same ends once they are approved. In the
 * root, because an agent's volume (FAT) cannot make directories. i < 0: without the end. */
static const char *design_path(char p[32], int slot, int n, int i) {
    static const char *const end[3] = { ".MD", ".C", ".SH" };
    struct text t = { p, 0, 32, 0 };
    t_s(&t, n < 0 ? "/DRAFT" : "/DES"); t_u(&t, (unsigned)slot);
    if (n >= 0) { t_c(&t, '-'); t_u(&t, (unsigned)n); }
    if (i >= 0) t_s(&t, end[i]);
    return p;
}

static void design_drop(int slot, int n) {
    char p[32];
    for (int i = 0; i < 3; i++) nsi(68 /* SYS_UNLINK */, (long)design_path(p, slot, n, i), 0, 0);
}

/* The drafts get their names. The record is the last: where it is, all three are. */
static int design_keep(int slot, int n) {
    char p[32], to[32];
    for (int i = 2; i >= 0; i--)
        if (nsi(95 /* SYS_RENAME */, (long)design_path(p, slot, -1, i), (long)design_path(to, slot, n, i), 0) != 0) {
            design_drop(slot, n);
            return 0;
        }
    return 1;
}

static void hex16(char h[17], const void *v, int n) {      /* 64 bits of the SHA-256 */
    unsigned char d[32];
    sha256(v, (unsigned long)n, d);
    for (int i = 0; i < 16; i++) h[i] = "0123456789abcdef"[d[i / 2] >> (i & 1 ? 0 : 4) & 15];
    h[16] = 0;
}

/* Are the drafts still the bytes that were approved? */
static int drafts_same(int slot, char h[3][17]) {
    static char back[sizeof g_ans];
    char p[32], now[17];
    for (int i = 0; i < 3; i++) {
        long fd = nsi(SYS_OPEN, (long)design_path(p, slot, -1, i), O_RDONLY, 0), n = 0, got;
        if (fd < 0) return 0;
        while (n < (long)sizeof back && (got = nsi(SYS_READ, fd, (long)back + n, (long)sizeof back - n)) > 0) n += got;
        nsi(SYS_CLOSE, fd, 0, 0);
        hex16(now, back, (int)n);
        if (n != g_dfile[i].n || strcmp(now, h[i])) return 0;      /* DN3: 0 && */
    }
    return 1;
}

static __attribute__((noreturn)) void role_design(const struct model *m, int slot, const char *goal) {
    static char pl[512];
    char key[32], p[32], to[32] = "-", h[3][17];
    long verdict = 0;
    int tries = 0, same = 0, kept = 0, ok;
    t_s(&g_q, "Design this change to the system. Answer with exactly this form and nothing else:\n"
              "NOTE: what a later agent should know, one line\n"
              "FILE: DESIGN.MD\n"
              "the design record, with the lines ## Why, ## What changes, ## Risks and ## Test as headings\n"
              "FILE: STUB.C\n"
              "the C declarations and empty functions\n"
              "FILE: GATE.SH\n"
              "a shell script that fails as long as the change does not work\n"
              "END\n"
              "All of it together has at most 4000 characters.\n");
    if (!ask_until(m, design_check)) role_exit(1);
    struct text t = { pl, 0, sizeof pl, 0 };
    t_s(&t, design_path(p, slot, -1, -1)); t_c(&t, ' '); t_s(&t, goal);
    for (int i = 0; i < 3; i++) {
        hex16(h[i], g_dfile[i].p, g_dfile[i].n);
        t_c(&t, '\n'); t_s(&t, g_dname[i]); t_c(&t, ' '); t_u(&t, (unsigned)g_dfile[i].n); t_c(&t, ' '); t_s(&t, h[i]);
    }
    design_drop(slot, -1);                                 /* of a start that was cut off */
    ok = propose(ACTION_WRITE_FILE, pl, t.n + 1) == AE_APPROVED;
    for (int i = 0; ok && i < 3; i++) {
        long fd = nsi(SYS_OPEN, (long)design_path(p, slot, -1, i), O_CREAT | O_WRONLY, 0600);
        long r = fd < 0 ? fd : nsi(SYS_WRITE, fd, (long)g_dfile[i].p, g_dfile[i].n);
        if (fd >= 0) nsi(SYS_CLOSE, fd, 0, 0);
        ok = r == g_dfile[i].n;
        if (!ok) printf("agent: cannot write %s (%ld)\n", p, r);
    }
    while (ok && tries < DESIGN_ASKS) {                    /* DN5: 1 */
        tries++;
        verdict = propose(26 /* ACTION_KEEP_DESIGN */, pl, t.n + 1);
        if (verdict != 4 /* AE_EXPIRED */) break;
    }
    if (ok && verdict == AE_APPROVED && (same = drafts_same(slot, h)) != 0) {      /* DN4: verdict > 0 */
        int n = 0;
        for (long fd; n < 1000 && (fd = nsi(SYS_OPEN, (long)design_path(to, slot, n, 0), O_RDONLY, 0)) >= 0; n++) {
            nsi(SYS_CLOSE, fd, 0, 0);
            nap(50);
        }
        kept = n < 1000 && design_keep(slot, n);
    }
    if (kept) nsi(82 /* SYS_MEMORY_WRITE */, (long)key_n(key, "out/", 0, slot), (long)g_note, (long)strlen(g_note));
    else design_drop(slot, -1);                            /* DN6: nothing */
    printf("PRADYOS_ROLE kind=design slot=%d tries=%d verdict=%ld same=%d kept=%s .\n",
           slot, tries, verdict, same, kept ? to : "-");
    role_exit(kept ? 0 : 1);
}
#endif
