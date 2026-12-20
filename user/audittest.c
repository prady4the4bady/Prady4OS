/* user/audittest.c - DDR-1221 P1: the durable audit log (smoke-auditlog).
 *
 * Built twice, -DAUDIT_PHASE=1 and 2, packed as audittest1 and audittest2,
 * and linked with sha256_user.o to recompute the chain.
 *   Phase 1 (boot 1, fresh /persist, no periodic thread): A1, A2, A3.
 *   Phase 2 (boot 2, same image, thread running): A4, A6, A5.
 *
 * scan() reads /persist/AUDIT.LOG and checks it as DDR-1221 §2.4 says: the
 * magic, each segment's chain from 32 zero bytes (SHA-256 over the five
 * fields in chain_step's order), each header's link and index, re-anchoring
 * after a gap, and sequences increasing inside a segment.
 *
 * On the tree before DDR-1221, no file is written: A1 prints mine=0 (§3.1). */
#include "pradyos.h"
#include "sha256.h"

#ifndef AUDIT_PHASE
#error "AUDIT_PHASE must be 1 or 2"
#endif

#define O_RDWR   0x2
#define O_CREAT  0x40
#define nsi pradyos_syscall
#define MAGIC    0x31474F4C54445541ull
#define AR_AUDIT_READ 26u   /* enum aether_result (kernel/aether/aether.h) */
#define KIND_ENTRY  0u
#define KIND_HEADER 1u
#define KIND_GAP    2u
#define LOG "/persist/AUDIT.LOG"
#define PIDF "/persist/PID.TXT"

struct rec {
    uint64_t seq, timestamp;
    uint32_t agent_pid, action_type;
    uint64_t action_id;
    uint32_t result, kind;
    uint8_t  chain[32];
    uint64_t magic;
};
_Static_assert(sizeof(struct rec) == 80, "the DDR-1221 record");

static void put(const char *s) {
    long n = 0;
    while (s[n]) n++;
    nsi(SYS_WRITE, 1, (long)s, n);
}

static void putnum(long v) {
    char d[24], o[24];
    int nd = 0;
    unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
    do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) d[nd++] = '-';
    for (int i = 0; i < nd; i++) o[i] = d[nd - 1 - i];
    nsi(SYS_WRITE, 1, (long)o, nd);
}

/* "<head><t0><v0>[<t1><v1>[<t2><v2>[<t3><v3>]]] .\n" */
static void say(const char *head, const char *t0, long v0, const char *t1, long v1,
                const char *t2, long v2, const char *t3, long v3) {
    put(head);
    const char *ts[4] = { t0, t1, t2, t3 };
    long vs[4] = { v0, v1, v2, v3 };
    for (int k = 0; k < 4 && ts[k]; k++) { put(ts[k]); putnum(vs[k]); }
    put(" .\n");
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    put("AUDITTEST FAIL: "); put(why); putnum(v); put(" .\n");
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

static int eq32(const uint8_t *a, const uint8_t *b) {
    int d = 0;
    for (int i = 0; i < 32; i++) d |= a[i] ^ b[i];
    return d == 0;                                    /* L5: return 1 */
}

/* chain_step (kernel/aether/aether_audit.c): SHA-256(prev || timestamp ||
 * agent_pid || action_type || action_id || result), each in its own width. */
static void step(const uint8_t prev[32], const struct rec *r, uint8_t out[32]) {
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, prev, 32);
    sha256_update(&c, &r->timestamp, 8);
    sha256_update(&c, &r->agent_pid, 4);
    sha256_update(&c, &r->action_type, 4);
    sha256_update(&c, &r->action_id, 8);
    sha256_update(&c, &r->result, 4);
    sha256_final(&c, out);
}

struct scan {
    long recs, segs, entries, gaps, torn;
    long bad;          /* first bad record index, or -1 */
    long link;         /* 1 while every header links and indexes correctly */
    long dup;          /* sequences not increasing inside a segment */
    long mine;         /* AR_AUDIT_READ entries of `pid` in the last segment */
    long old;          /* AR_AUDIT_READ entries of `opid` before the last segment */
};

static void scan(struct scan *s, uint32_t pid, uint32_t opid) {
    struct rec buf[50];             /* the stack: user.ld has no writable segment */
    uint8_t cur[32], lastf[32], want[32];
    long seg_mine = 0, prev_mine_total = 0, old_here = 0;
    uint64_t lastseq = 0;
    int anchor = 0;                 /* the next entry re-anchors (after a gap) */
    long torn_at = -1;
    for (int i = 0; i < 32; i++) cur[i] = lastf[i] = 0;
    s->recs = s->segs = s->entries = s->gaps = s->torn = s->dup = 0;
    s->bad = -1; s->link = 1; s->mine = 0; s->old = 0;
    long fd = nsi(SYS_OPEN, (long)LOG, 0, 0);
    if (fd < 0)
        fail("open log ", fd);      /* never read a missing log as an empty one */
    long idx = 0;
    for (;;) {
        long n = nsi(SYS_READ, fd, (long)buf, sizeof buf);
        if (n < 0)
            fail("read log ", n);   /* never read an error as the end */
        if (n == 0)
            break;
        long k = n / 80;
        if (n % 80) {               /* a torn tail at the end */
            s->torn++;
            n -= n % 80;
        }
        for (long i = 0; i < k; i++, idx++) {
            const struct rec *r = &buf[i];
            if (r->magic != MAGIC) {            /* torn: only directly before a header */
                if (torn_at >= 0 && s->bad < 0) s->bad = torn_at;
                torn_at = idx;
                continue;
            }
            if (torn_at >= 0) {
                if (r->kind == KIND_HEADER) s->torn++;
                else if (s->bad < 0) s->bad = torn_at;
                torn_at = -1;
            }
            if (r->kind == KIND_HEADER) {
                if (!eq32(r->chain, lastf) || r->action_id != (uint64_t)idx)
                    s->link = 0;
                s->segs++;
                prev_mine_total += old_here;
                old_here = 0;
                seg_mine = 0;
                for (int b = 0; b < 32; b++) cur[b] = 0;
                lastseq = 0;
                anchor = 0;
            } else if (r->kind == KIND_GAP) {
                if (!eq32(r->chain, lastf) && s->bad < 0) s->bad = idx;
                s->gaps++;
                anchor = 1;
            } else {
                if (anchor) {
                    anchor = 0;
                } else {
                    step(cur, r, want);
                    if (!eq32(want, r->chain) && s->bad < 0) s->bad = idx;
                }
                for (int b = 0; b < 32; b++) cur[b] = r->chain[b];
                if (r->seq <= lastseq) s->dup++;
                lastseq = r->seq;
                s->entries++;
                if (r->result == AR_AUDIT_READ) {
                    if (r->agent_pid == pid) seg_mine++;
                    if (r->agent_pid == opid) old_here++;
                }
            }
            for (int b = 0; b < 32; b++) lastf[b] = r->chain[b];
        }
        if (n < (long)sizeof buf)
            break;
    }
    if (torn_at >= 0 && s->bad < 0)
        s->bad = torn_at;
    nsi(SYS_CLOSE, fd, 0, 0);
    s->recs = idx;
    s->mine = seg_mine;
    s->old = prev_mine_total;       /* matches of opid in segments before the last */
}

static void verify_and_sync(int sync) {
    long v = nsi(SYS_VERIFY_AUDIT, 0, 0, 0);
    if (v != 0)
        fail("verify_audit ", v);
    if (sync) {
        long y = nsi(SYS_SYNC, 0, 0, 0);
        if (y != 0)
            fail("sync ", y);
    }
}

__attribute__((noreturn, force_align_arg_pointer))
void _start(void) {
    struct scan s;
    uint32_t pid = (uint32_t)nsi(SYS_GETPID, 0, 0, 0);
#if AUDIT_PHASE == 1
    long pf = nsi(SYS_OPEN, (long)PIDF, O_RDWR | O_CREAT, 0644);
    if (pf < 0)
        fail("pidfile ", pf);
    if (nsi(SYS_WRITE, pf, (long)&pid, 4) != 4)
        fail("pidwrite ", 0);
    nsi(SYS_FSYNC, pf, 0, 0);
    nsi(SYS_CLOSE, pf, 0, 0);

    verify_and_sync(1);
    scan(&s, pid, 0);
    say("PRADYOS_AUDLOG_A1", " mine=", s.mine, 0, 0, 0, 0, 0, 0);
    say("PRADYOS_AUDLOG_A2", " segs=", s.segs, " bad=", s.bad, 0, 0, 0, 0);
    verify_and_sync(1);
    scan(&s, pid, 0);
    say("PRADYOS_AUDLOG_A3", " mine=", s.mine, " dup=", s.dup, 0, 0, 0, 0);
    say("PRADYOS_AUDLOG_INFO", " recs=", s.recs, " entries=", s.entries,
        " gaps=", s.gaps, " torn=", s.torn);
#else
    uint32_t opid = 0;
    long pf = nsi(SYS_OPEN, (long)PIDF, 0, 0);
    if (pf < 0 || nsi(SYS_READ, pf, (long)&opid, 4) != 4)
        fail("pidread ", pf);
    nsi(SYS_CLOSE, pf, 0, 0);

    /* A4: boot 1's entries survive; after a sync the second segment links. */
    long y = nsi(SYS_SYNC, 0, 0, 0);
    if (y != 0)
        fail("sync ", y);
    scan(&s, pid, opid);
    say("PRADYOS_AUDLOG_A4", " old=", s.old > 0, " segs=", s.segs, " link=", s.link,
        " bad=", s.bad);

    /* A6: no sync; the periodic thread writes the entry within 7 s. */
    verify_and_sync(0);
    struct { long sec, nsec; } ts = { 7, 0 };
    nsi(SYS_NANOSLEEP, (long)&ts, 0, 0);
    scan(&s, pid, opid);
    say("PRADYOS_AUDLOG_A6", " mine=", s.mine, 0, 0, 0, 0, 0, 0);

    /* A5: one forged entry, magic and kind right, chain wrong. */
    struct rec f;
    for (unsigned i = 0; i < sizeof f; i++) ((uint8_t *)&f)[i] = 0;
    f.seq = 0x7FFFFFFFull; f.agent_pid = pid; f.result = AR_AUDIT_READ;
    f.kind = KIND_ENTRY; f.magic = MAGIC;
    long lf = nsi(SYS_OPEN, (long)LOG, O_RDWR, 0);
    if (lf < 0)
        fail("logopen ", lf);
    long end = nsi(SYS_LSEEK, lf, 0, 2);
    if (end < 0 || end % 80)
        fail("logend ", end);
    if (nsi(SYS_WRITE, lf, (long)&f, 80) != 80)
        fail("forge ", 0);
    nsi(SYS_FSYNC, lf, 0, 0);
    nsi(SYS_CLOSE, lf, 0, 0);
    scan(&s, pid, opid);
    put(s.bad >= 0 ? "PRADYOS_AUDLOG_A5 forged=bad .\n" : "PRADYOS_AUDLOG_A5 forged=ok .\n");
    say("PRADYOS_AUDLOG_INFO", " recs=", s.recs, " entries=", s.entries,
        " gaps=", s.gaps, " torn=", s.torn);
#endif
    say("PRADYOS_AUDLOG_DONE", " phase=", AUDIT_PHASE, 0, 0, 0, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
