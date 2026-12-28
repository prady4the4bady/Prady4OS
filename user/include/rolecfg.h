/* user/include/rolecfg.h -- DDR-1256: what aether_daemon.c writes and agent_role.h reads. */
#ifndef PRADYOS_ROLECFG_H
#define PRADYOS_ROLECFG_H
#define VALUE_MAX 256                          /* MEM_MAX_VAL, kernel/aether/agentmem.h */
#define NOTE_LEN  200                          /* the longest note */
#define NOTES     4                            /* so many of each kind are kept */
#define WORLD_PARTS 4                          /* cfg/world/<n>, the picture for `world` */
#define WORLD_PART  250
struct model { unsigned char addr[16]; unsigned port; char name[64]; };   /* cfg/model/<slot> */

/* A claim is "value; program; sentence". The fact made of it, "sentence (value)": the
 * same text for the human who approves it and for the file it is kept in. 1, or 0 if it
 * is no claim or too long. */
static inline int fact_text(const char *claim, char *out, int max) {
    const char *v = claim, *s = claim;
    int n = 0;
    for (int part = 0; part < 2; part++) {
        while (*s && *s != ';') s++;
        if (s[0] != ';' || s[1] != ' ') return 0;
        s += 2;
    }
    if (!*s) return 0;
    while (*s && n < max - 1) out[n++] = *s++;
    const char *mid = " (";
    while (*mid && n < max - 1) out[n++] = *mid++;
    while (*v != ';' && n < max - 1) out[n++] = *v++;
    if (n < max - 1) out[n++] = ')';
    out[n] = 0;
    return !*s && n < max - 1;
}

/* A repair, "kind: old goal => new goal": for the human who approves it and for the file
 * it is kept in. `out` has NOTE_LEN + 1 bytes. 0 if it is too long or cannot be read back. */
static inline int heal_pair(const char *kind, const char *was, const char *goal, char *out) {
    const char *part[] = { kind, ": ", was, " => ", goal };
    int n = 0, arrows = 0;
    for (int i = 0; i < 5; i++)
        for (const char *s = part[i]; *s; s++) {
            if (n == NOTE_LEN) return 0;
            out[n++] = *s;
        }
    out[n] = 0;
    for (int i = 0; i + 1 < n; i++) arrows += out[i] == '=' && out[i + 1] == '>';
    return arrows == 1;
}
#endif
