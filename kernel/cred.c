/* DDR-1222 P1a: process credentials. See cred.h. */
#include "cred.h"
#include "kheap.h"
#include "lockdep.h"
#include "string.h"
#include "errno.h"
#include "syscall.h"     /* DDR-1225: the three numbers that stay allowed */
#include "mac.h"         /* DDR-1225 P6a: uid 0's powers in a profile */

/* DDR-1225 P2b: hostnames. g_host_lk is a leaf lock and guards every name,
 * every count and every `host` pointer: one thread can replace its process's
 * `host` while another one reads it or forks. */
struct hostns {
    uint32_t refs;                       /* credentials; not used for g_host */
    uint32_t len;
    char     name[HOST_MAX + 1];
};
static spinlock_t g_host_lk = SPINLOCK_INIT;
static struct hostns g_host = { 0, 7, "pradyos" };    /* the machine's */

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
    for (int i = 0; i < CRED_SC_WORDS; i++)
        c->sc_deny[i] = 0;
    c->ns = c->ns_kids = 0;
    c->host = 0;
    c->mnt = 0;
    c->net = 0;
    c->ubase = c->ucount = 0;
    c->prof = 0;
    c->box = 0;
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
    for (int i = 0; i < CRED_SC_WORDS; i++)          /* S4: = 0 */
        out->sc_deny[i] = __atomic_load_n(&c->sc_deny[i], __ATOMIC_RELAXED);
    out->ns = c->ns; out->ns_kids = c->ns_kids;     /* no reference: `c` holds it */
    out->net = c->net;                               /* likewise */
    out->ubase = c->ubase; out->ucount = c->ucount;
    out->prof = (uint8_t)mac_prof(c);
    out->box = c->box;
    out->host = 0; out->mnt = 0;                     /* cred_dup sets them (§8.1) */
    spin_unlock_irqrestore(&c->lk, fl);
}

static void ns_get(struct pidns *ns) {
    if (ns)
        __atomic_add_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL);
}

static void ns_put(struct pidns *ns) {
    if (ns && __atomic_sub_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(ns);
}

static int last_ref(uint32_t *refs) {
    uint64_t fl = spin_lock_irqsave(&g_host_lk);
    uint32_t left = --*refs;
    spin_unlock_irqrestore(&g_host_lk, fl);
    return left == 0;
}

static void host_put(struct hostns *h) {
    if (h && last_ref(&h->refs))
        kfree(h);
}

static void netns_put(struct netns *n) {
    if (n && last_ref(&n->refs))
        kfree(n);
}

void mntns_put(struct mntns *m) {
    if (m && last_ref(&m->refs))
        kfree(m);
}

struct mntns *cred_mnt_get(struct cred *c) {
    if (!__atomic_load_n(&c->mnt, __ATOMIC_RELAXED))
        return 0;                        /* a process with no view of its own */
    uint64_t fl = spin_lock_irqsave(&g_host_lk);
    struct mntns *m = c->mnt;
    if (m)
        m->refs++;
    spin_unlock_irqrestore(&g_host_lk, fl);
    return m;
}

int cred_mnt_set(struct cred *c, struct mntns *was, struct mntns *m) {
    uint64_t fl = spin_lock_irqsave(&g_host_lk);
    int ok = c->mnt == was;              /* another thread may have moved it */
    if (ok)
        __atomic_store_n(&c->mnt, m, __ATOMIC_RELEASE);      /* Z10 */
    spin_unlock_irqrestore(&g_host_lk, fl);
    if (ok)
        mntns_put(was);                  /* this credential's reference */
    return ok;
}

/* For a NEW process only (fork, agent spawn): it is in the namespace its
 * creator chose for its children (DDR-1225 §7.2). */
struct cred *cred_dup(struct cred *c) {
    struct cred *n = (struct cred *)kmalloc(sizeof *n);
    if (!n)
        return 0;
    cred_snap(c, n);                     /* A8: the child gets the root cred; K23: then prof 0 */
    cred_lock_init(n);
    n->refs = 1;
    n->ns = n->ns_kids;
    ns_get(n->ns);
    ns_get(n->ns_kids);
    uint64_t fl = spin_lock_irqsave(&g_host_lk);
    n->host = c->host;                   /* Y3: 0 */
    if (n->host)
        n->host->refs++;
    n->mnt = c->mnt;                     /* Z4: 0 */
    if (n->mnt)
        n->mnt->refs++;
    if (n->net)                          /* Q5 */
        n->net->refs++;
    spin_unlock_irqrestore(&g_host_lk, fl);
    return n;
}

void cred_get(struct cred *c) {
    __atomic_add_fetch(&c->refs, 1, __ATOMIC_ACQ_REL);
}

void cred_put(struct cred *c) {
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    ns_put(c->ns);
    ns_put(c->ns_kids);
    host_put(c->host);
    mntns_put(c->mnt);
    netns_put(c->net);
    kfree(c);
}

/* cred_is_root for a check and a change under c->lk. *mac: only the access
 * profile refuses, to be recorded once the lock is free. */
static int root_ok(const struct cred *c, int *mac) {
    int root = c->euid == 0 && !sched_of_agent(current_thread);     /* DDR-1254 P1 */
    *mac = root && mac_prof(c) && !mac_has(mac_prof(c), MAC_ROOT);
    return root && !*mac;
}

/* DDR-1225 §6.2, §8.2: NS_PID, a process namespace for the caller's next
 * children (only from the root namespace, once); NS_HOST, its own copy of the
 * hostname, at once; NS_NET (§10.2), an empty list of destinations, at once
 * and once. euid 0. With several flags, all of them or nothing. */
int cred_unshare(struct cred *c, uint32_t flags) {
    struct pidns *ns = 0;
    struct hostns *h = 0;
    struct netns *nn = 0;
    int r = -ENOMEM;
    if (((flags & NS_PID) && !(ns = (struct pidns *)kmalloc(sizeof *ns))) ||
        ((flags & NS_HOST) && !(h = (struct hostns *)kmalloc(sizeof *h))) ||
        ((flags & NS_NET) && !(nn = (struct netns *)kmalloc(sizeof *nn))))
        goto undo;
    if (ns) {
        ns->refs = 1;
        ns->next = 2;
        ns->init_tgid = 0;
        ns->ended = 0;
    }
    if (nn) {
        nn->refs = 1;
        nn->list.n = 0;                  /* nowhere */
    }
    uint64_t fl = spin_lock_irqsave(&c->lk);
    int mac, no = !root_ok(c, &mac) || (ns && (c->ns || c->ns_kids));       /* X7, Y5 */
    no |= nn && c->net;                  /* one level (§10.2); Q6: drop this */
    if (!no && ns)
        c->ns_kids = ns;
    if (!no && nn)
        __atomic_store_n(&c->net, nn, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&c->lk, fl);
    if (mac)
        mac_denied(mac_prof(c), MAC_ROOT);
    r = -EPERM;
    if (no)
        goto undo;
    if (h) {                             /* Y1: 0 && h; Y7: h && !ns */
        fl = spin_lock_irqsave(&g_host_lk);
        struct hostns *old = c->host;
        memcpy(h, old ? old : &g_host, sizeof *h);
        h->refs = 1;
        c->host = h;
        spin_unlock_irqrestore(&g_host_lk, fl);
        host_put(old);
    }
    return 0;

undo:
    if (ns)
        kfree(ns);
    if (h)
        kfree(h);
    if (nn)
        kfree(nn);
    return r;
}

/* DDR-1225 §10.3. `net` never changes once set and `c` holds a reference, so
 * only the list needs the lock. */
int cred_net_ok(struct cred *c, const struct netaddr *a, uint16_t port) {
    struct netns *nn = __atomic_load_n(&c->net, __ATOMIC_ACQUIRE);
    if (!nn)
        return 1;
    uint64_t fl = spin_lock_irqsave(&g_host_lk);
    int ok = netlist_has(&nn->list, a, port);
    spin_unlock_irqrestore(&g_host_lk, fl);
    return ok;
}

int cred_net_add(struct cred *c, const struct netaddr *a, uint16_t port) {
    struct netns *nn = __atomic_load_n(&c->net, __ATOMIC_ACQUIRE);
    if (!nn)
        return 1;
    if (!cred_is_root())                 /* Q4: 0 && */
        return -EPERM;
    uint64_t fl = spin_lock_irqsave(&g_host_lk);
    int full = netlist_add(&nn->list, a, port);
    spin_unlock_irqrestore(&g_host_lk, fl);
    return full ? -ENOSPC : 0;
}

uint32_t cred_host_get(struct cred *c, char *out) {
    uint64_t fl = spin_lock_irqsave(&g_host_lk);
    const struct hostns *h = c->host ? c->host : &g_host;       /* Y2 */
    uint32_t n = h->len;
    memcpy(out, h->name, HOST_MAX + 1);
    spin_unlock_irqrestore(&g_host_lk, fl);
    return n;
}

static int host_char(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '-' || ch == '.';
}

/* The name is checked before the authority (§8.2). */
int cred_host_set(struct cred *c, const char *name, uint32_t len) {
    if (len < 1 || len > HOST_MAX)
        return -EINVAL;
    for (uint32_t i = 0; i < len; i++)
        if (!host_char(name[i]))         /* Y6: 0 && */
            return -EINVAL;
    if (!cred_is_root())                 /* Y4: 0 && */
        return -EPERM;
    uint64_t fl = spin_lock_irqsave(&g_host_lk);
    struct hostns *h = c->host ? c->host : &g_host;
    memcpy(h->name, name, len);
    h->name[len] = 0;
    h->len = len;
    spin_unlock_irqrestore(&g_host_lk, fl);
    return 0;
}

/* DDR-1225 §11: user ids. The kernel holds outside ids only; these two
 * translate at the edge. A caller with a range is uid 0 in it when its euid is
 * ubase, and with no range ubase is 0, so `euid == ubase` covers both. */
int cred_id_in(const struct cred *s, uint32_t *id) {
    if (!s->ucount)                      /* T1: return 0 */
        return 0;
    if (*id >= s->ucount)                /* T7: 0 && */
        return -EINVAL;
    *id += s->ubase;
    return 0;
}

uint32_t cred_id_out(const struct cred *s, uint32_t id) {
    if (!s->ucount)                      /* T2: return id */
        return id;
    uint32_t in = id - s->ubase;
    return in < s->ucount ? in : CRED_NOBODY;
}

int cred_root_over(const struct cred *s, uint32_t a, uint32_t b) {
    if (s->euid == 0)
        return 1;
    return s->ucount && s->euid == s->ubase &&       /* T4, T5 */
           a - s->ubase < s->ucount && b - s->ubase < s->ucount;       /* T12: || */
}

/* The three set calls translate under c->lk, the lock usermap takes: an id
 * read before the range existed is never stored after it (§11.3). */
static int ids_in(const struct cred *c, uint32_t *r, uint32_t *e, uint32_t *s) {
    if ((*r != CRED_KEEP && cred_id_in(c, r)) || (*e != CRED_KEEP && cred_id_in(c, e)) ||
        (*s != CRED_KEEP && cred_id_in(c, s)))
        return -EINVAL;
    return 0;
}

int cred_usermap(struct cred *c, uint32_t base, uint32_t count) {
    int mac;
    uint64_t fl = spin_lock_irqsave(&c->lk);
    int no = !root_ok(c, &mac);          /* in a range euid is never 0; T8: != c->ubase */
    if (!no) {
        c->ubase = base;
        c->ucount = count;
        c->ruid = c->euid = c->suid = base;          /* T3: keep them */
        c->rgid = c->egid = c->sgid = base;
        c->ngroups = 0;                              /* T13: keep them */
    }
    spin_unlock_irqrestore(&c->lk, fl);
    if (mac)
        mac_denied(mac_prof(c), MAC_ROOT);
    return no ? -EPERM : 0;
}

/* POSIX: an unprivileged caller may set each id only to one of its current
 * real, effective or saved values. Caller holds c->lk. */
static int id_ok(uint32_t v, uint32_t r, uint32_t e, uint32_t s) {
    return v == CRED_KEEP || v == r || v == e || v == s;
}

int cred_setresuid(struct cred *c, uint32_t r, uint32_t e, uint32_t s) {
    uint64_t fl = spin_lock_irqsave(&c->lk);
    int rc = ids_in(c, &r, &e, &s);
    if (rc == 0 && c->euid != c->ubase &&    /* A3: drop this check */
        !(id_ok(r, c->ruid, c->euid, c->suid) && id_ok(e, c->ruid, c->euid, c->suid) &&
          id_ok(s, c->ruid, c->euid, c->suid)))
        rc = -EPERM;
    if (rc == 0) {
        if (r != CRED_KEEP) c->ruid = r;
        if (e != CRED_KEEP) c->euid = e;
        if (s != CRED_KEEP) c->suid = s;
    }
    spin_unlock_irqrestore(&c->lk, fl);
    return rc;
}

int cred_setresgid(struct cred *c, uint32_t r, uint32_t e, uint32_t s) {
    uint64_t fl = spin_lock_irqsave(&c->lk);
    int rc = ids_in(c, &r, &e, &s);
    if (rc == 0 && c->euid != c->ubase &&
        !(id_ok(r, c->rgid, c->egid, c->sgid) && id_ok(e, c->rgid, c->egid, c->sgid) &&
          id_ok(s, c->rgid, c->egid, c->sgid)))
        rc = -EPERM;
    if (rc == 0) {
        if (r != CRED_KEEP) c->rgid = r;
        if (e != CRED_KEEP) c->egid = e;
        if (s != CRED_KEEP) c->sgid = s;
    }
    spin_unlock_irqrestore(&c->lk, fl);
    return rc;
}

/* `g` is a kernel copy of the caller's list (the syscall copies it in). */
int cred_setgroups(struct cred *c, uint32_t n, const uint32_t *g) {
    if (n > CRED_NGROUPS)
        return -EINVAL;
    uint32_t in[CRED_NGROUPS];
    uint64_t fl = spin_lock_irqsave(&c->lk);
    int rc = c->euid != c->ubase ? -EPERM : 0;       /* DDR-1225 P4b: uid 0 inside */
    for (uint32_t i = 0; i < n && rc == 0; i++) {
        in[i] = g[i];
        rc = cred_id_in(c, &in[i]);
    }
    if (rc == 0) {
        for (uint32_t i = 0; i < n; i++)
            c->groups[i] = in[i];
        c->ngroups = n;
    }
    spin_unlock_irqrestore(&c->lk, fl);
    return rc;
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
    if (cred_root_over(s, uid, gid))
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

/* DDR-1225 §2.2: refuse every number not in `allow`, on top of what is
 * refused already. A process can always end and leave a signal handler. */
void cred_sc_filter(struct cred *c, const uint64_t *allow) {
    static const uint8_t keep[] = { SYS_EXIT, SYS_THREAD_EXIT, SYS_SIGRETURN };
    uint64_t d[CRED_SC_WORDS];
    for (int i = 0; i < CRED_SC_WORDS; i++)
        d[i] = ~allow[i];
    for (unsigned i = 0; i < sizeof keep; i++)       /* S5: drop this loop */
        d[keep[i] >> 6] &= ~(1UL << (keep[i] & 63));
    for (int i = 0; i < CRED_SC_WORDS; i++)          /* S2: a plain store */
        __atomic_fetch_or(&c->sc_deny[i], d[i], __ATOMIC_ACQ_REL);
}

struct cred *cred_box(uint32_t owner, uint32_t base, uint32_t count, const uint64_t *allow,
                      struct mntns *view) {
    struct cred *c = cred_new_root();
    struct pidns *ns = (struct pidns *)kmalloc(sizeof *ns);
    struct netns *nn = (struct netns *)kmalloc(sizeof *nn);
    if (!c || !ns || !nn) {
        if (c)
            kfree(c);
        if (ns)
            kfree(ns);
        if (nn)
            kfree(nn);
        return 0;
    }
    ns->refs = 2;                        /* ns and ns_kids */
    ns->next = 2;
    ns->init_tgid = 0;
    ns->ended = 0;
    nn->refs = 1;
    nn->list.n = 0;                      /* nowhere */
    c->ns = c->ns_kids = ns;             /* BX7: 0 */
    c->net = nn;
    c->mnt = view;                       /* BX6: 0 */
    c->ruid = c->euid = c->suid = base;
    c->rgid = c->egid = c->sgid = base;
    c->ubase = base;
    c->ucount = count;
    c->box = owner;
    cred_sc_filter(c, allow);            /* BX8: delete */
    return c;
}

int cred_plain(struct cred *c) {
    struct mntns *v = cred_mnt_get(c);
    struct cred s;
    cred_snap(c, &s);
    int r = !v && !s.ns && !s.ns_kids && !s.net && !s.ucount && !s.box;
    for (int i = 0; i < CRED_SC_WORDS; i++)
        r &= s.sc_deny[i] == 0;
    mntns_put(v);
    return r;
}

/* DDR-1222 A4 item 1, the POSIX rule. `me` is a snapshot of the caller's; the
 * caller holds the lock that keeps `to` alive. */
int cred_may_signal(const struct cred *me, struct cred *to) {
    struct cred t;
    cred_snap(to, &t);
    return cred_root_over(me, t.ruid, t.suid) ||     /* T6: me->euid == me->ubase */
           me->ruid == t.ruid || me->ruid == t.suid ||
           me->euid == t.ruid || me->euid == t.suid;
}
