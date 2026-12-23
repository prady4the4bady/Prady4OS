/* DDR-1222 P1a: process credentials. See cred.h. */
#include "cred.h"
#include "kheap.h"
#include "lockdep.h"
#include "errno.h"

static void cred_lock_init(struct cred *c) {
    c->lk.v = 0;                         /* kmalloc does not zero */
    LOCKDEP_CLASS(&c->lk, "cred");
}

struct cred *cred_new_root(void) {
    struct cred *c = (struct cred *)kmalloc(sizeof *c);
    if (!c)
        return 0;
    cred_lock_init(c);
    c->refs = 1;
    c->ruid = c->euid = c->suid = 0;
    c->rgid = c->egid = c->sgid = 0;
    c->umask = 022;
    c->ngroups = 0;
    for (int i = 0; i < CRED_NGROUPS; i++)
        c->groups[i] = 0;
    return c;
}

void cred_snap(struct cred *c, struct cred *out) {
    uint64_t fl = spin_lock_irqsave(&c->lk);
    out->ruid = c->ruid; out->euid = c->euid; out->suid = c->suid;
    out->rgid = c->rgid; out->egid = c->egid; out->sgid = c->sgid;
    out->umask = c->umask;
    out->ngroups = c->ngroups;
    for (int i = 0; i < CRED_NGROUPS; i++)
        out->groups[i] = c->groups[i];
    spin_unlock_irqrestore(&c->lk, fl);
}

struct cred *cred_dup(struct cred *c) {
    struct cred *n = (struct cred *)kmalloc(sizeof *n);
    if (!n)
        return 0;
    cred_snap(c, n);                     /* A8: the child gets the root cred */
    cred_lock_init(n);
    n->refs = 1;
    return n;
}

void cred_get(struct cred *c) {
    __atomic_add_fetch(&c->refs, 1, __ATOMIC_ACQ_REL);
}

void cred_put(struct cred *c) {
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(c);
}

/* POSIX: an unprivileged caller may set each id only to one of its current
 * real, effective or saved values. Caller holds c->lk. */
static int id_ok(uint32_t v, uint32_t r, uint32_t e, uint32_t s) {
    return v == CRED_KEEP || v == r || v == e || v == s;
}

int cred_setresuid(struct cred *c, uint32_t r, uint32_t e, uint32_t s) {
    uint64_t fl = spin_lock_irqsave(&c->lk);
    if (c->euid != 0 &&                  /* A3: drop this check */
        !(id_ok(r, c->ruid, c->euid, c->suid) && id_ok(e, c->ruid, c->euid, c->suid) &&
          id_ok(s, c->ruid, c->euid, c->suid))) {
        spin_unlock_irqrestore(&c->lk, fl);
        return -EPERM;
    }
    if (r != CRED_KEEP) c->ruid = r;
    if (e != CRED_KEEP) c->euid = e;
    if (s != CRED_KEEP) c->suid = s;
    spin_unlock_irqrestore(&c->lk, fl);
    return 0;
}

int cred_setresgid(struct cred *c, uint32_t r, uint32_t e, uint32_t s) {
    uint64_t fl = spin_lock_irqsave(&c->lk);
    if (c->euid != 0 &&
        !(id_ok(r, c->rgid, c->egid, c->sgid) && id_ok(e, c->rgid, c->egid, c->sgid) &&
          id_ok(s, c->rgid, c->egid, c->sgid))) {
        spin_unlock_irqrestore(&c->lk, fl);
        return -EPERM;
    }
    if (r != CRED_KEEP) c->rgid = r;
    if (e != CRED_KEEP) c->egid = e;
    if (s != CRED_KEEP) c->sgid = s;
    spin_unlock_irqrestore(&c->lk, fl);
    return 0;
}

/* `g` is a kernel copy of the caller's list (the syscall copies it in). */
int cred_setgroups(struct cred *c, uint32_t n, const uint32_t *g) {
    if (n > CRED_NGROUPS)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&c->lk);
    if (c->euid != 0) {
        spin_unlock_irqrestore(&c->lk, fl);
        return -EPERM;
    }
    for (uint32_t i = 0; i < n; i++)
        c->groups[i] = g[i];
    c->ngroups = n;
    spin_unlock_irqrestore(&c->lk, fl);
    return 0;
}

uint32_t cred_umask(struct cred *c, uint32_t mask) {
    uint64_t fl = spin_lock_irqsave(&c->lk);
    uint32_t old = c->umask;
    c->umask = mask & 0777;
    spin_unlock_irqrestore(&c->lk, fl);
    return old;
}

int cred_in_group(const struct cred *snap, uint32_t gid) {
    if (snap->egid == gid)
        return 1;
    for (uint32_t i = 0; i < snap->ngroups && i < CRED_NGROUPS; i++)
        if (snap->groups[i] == gid)
            return 1;
    return 0;
}

/* DDR-1222 §3.1: owner, then group, then other; euid 0 is not checked. The
 * execute exception of rule 1 is not built (A1 item 13). */
int cred_dac_ok(const struct cred *s, uint32_t mode, uint32_t uid, uint32_t gid, int want) {
    if (s->euid == 0)
        return 1;
    uint32_t bits;
    if (s->euid == uid)
        bits = (mode >> 6) & 7;
    else if (cred_in_group(s, gid))          /* A2: drop this branch */
        bits = (mode >> 3) & 7;
    else
        bits = mode & 7;
    return ((uint32_t)want & bits) == (uint32_t)want;   /* A1: return 1 */
}

/* DDR-1222 A4 item 1, the POSIX rule. `me` is a snapshot of the caller's; the
 * caller holds the lock that keeps `to` alive. */
int cred_may_signal(const struct cred *me, struct cred *to) {
    if (me->euid == 0)
        return 1;
    struct cred t;
    cred_snap(to, &t);
    return me->ruid == t.ruid || me->ruid == t.suid ||
           me->euid == t.ruid || me->euid == t.suid;
}
