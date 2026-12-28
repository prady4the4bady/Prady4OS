/* user/include/rolecfg.h -- DDR-1256: what aether_daemon.c writes and agent_role.h reads. */
#ifndef PRADYOS_ROLECFG_H
#define PRADYOS_ROLECFG_H
#define VALUE_MAX 256                          /* MEM_MAX_VAL, kernel/aether/agentmem.h */
#define NOTE_LEN  200                          /* the longest note */
#define NOTES     4                            /* so many of each kind are kept */
#define WORLD_PARTS 4                          /* cfg/world/<n>, the picture for `world` */
#define WORLD_PART  250
struct model { unsigned char addr[16]; unsigned port; char name[64]; };   /* cfg/model/<slot> */

/* Text from outside (DDR-1258 5.2). Controls below 0x20 other than a newline become a space;
 * DEL, the C1 controls, characters that are invisible or turn the writing direction, and
 * bytes that are no correct UTF-8 become '?'. All else stays. How many were changed. */
static inline int clean(char *text) {
    unsigned char *r = (unsigned char *)text, *w = r;
    int changed = 0;
    while (*r) {
        unsigned v = *r;
        int n = 1, bad = v == 0x7f;
        if (v >= 0x80) {
            int len = v >= 0xf0 ? 4 : v >= 0xe0 ? 3 : 2;
            bad = v < 0xc2 || v > 0xf4;
            v &= 0x7fu >> len;
            while (!bad && n < len && (r[n] & 0xc0) == 0x80) v = v << 6 | (r[n++] & 63u);
            bad = bad || n < len || (len == 3 && v < 0x800) || (len == 4 && (v < 0x10000 || v > 0x10ffff)) ||
                  (v >= 0xd800 && v < 0xe000) || v < 0xa0 || v == 0x61c || (v >= 0x200b && v <= 0x200f) ||
                  (v >= 0x2028 && v <= 0x202e) || (v >= 0x2060 && v <= 0x2069) || v == 0xfeff ||
                  (v >= 0xe0000 && v <= 0xe007f);                  /* HM2: 0; HM3: 1 */
        }
        if (bad || (v < 0x20 && v != '\n')) {
            *w++ = bad ? '?' : ' ';
            r += n;
            changed++;
        } else {
            while (n--) *w++ = *r++;
        }
    }
    *w = 0;
    return changed;
}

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
