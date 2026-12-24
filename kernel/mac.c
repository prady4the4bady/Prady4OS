/* kernel/mac.c -- DDR-1225 §14, §15 (C3.2 P6): the access policy, and what the
 * hooks ask of it. See mac.h. */
#include "mac.h"
#include "mm.h"
#include "syscall.h"
#include "vfs.h"
#include "aether.h"
#include "kheap.h"
#include "string.h"
#include "uaccess.h"
#include "errno.h"

#define MAC_PROFILES  16                /* number 0: in none */
#define MAC_RULES_MAX 64
#define MAC_NAME_MAX  120               /* a rule's path, with its NUL */
#define MAC_START     8                 /* a rule's right S (§15.1), with DAC_R|W|X */
#define MAC_MAY       (1u | 1u << MAC_NET | 1u << MAC_IPC | 1u << MAC_WINDOW | 1u << MAC_ROOT)

/* What ring 3 passes: the head, then `rules` rules. */
struct mac_head {
    uint32_t version;
    uint16_t rules, agent;              /* agent: the profile of every agent, or 0 */
    struct { uint16_t may, sig; } profile[MAC_PROFILES];
};
struct mac_in {
    uint8_t profile, rights, zero[6];
    char    path[MAC_NAME_MAX];
};
_Static_assert(sizeof(struct mac_head) == 72 && sizeof(struct mac_in) == 128, "SYS_MAC's format");

struct mac_rule {
    uint8_t  profile, rights;
    uint8_t  len;                       /* of path; 0 for "/", the whole mount */
    int      mnt;
    uint32_t gen;
    char     path[MAC_NAME_MAX];
};
struct mac_policy {
    uint16_t may[MAC_PROFILES], sig[MAC_PROFILES];
    uint16_t said[MAC_PROFILES];        /* the classes that are in the audit log */
    unsigned agent;
    uint32_t rules;
    struct mac_rule rule[];
};

/* Set once and never freed; only `said` changes after that. */
static struct mac_policy *g_mac;

static struct mac_policy *policy(void) {
    return __atomic_load_n(&g_mac, __ATOMIC_ACQUIRE);
}

int mac_loaded(void) {
    return policy() != 0;
}

unsigned mac_agent(void) {
    const struct mac_policy *m = policy();
    return m ? m->agent : 0;
}

int mac_has(unsigned prof, unsigned cls) {
    return policy()->may[prof] >> cls & 1;
}

int mac_sig_ok(unsigned prof, unsigned to) {
    return !prof || prof == to || (policy()->sig[prof] >> to & 1);      /* K14: 1; K15: not the last */
}

/* §14.6: the first refusal of each class in each profile. */
void mac_denied(unsigned prof, unsigned cls) {
    uint16_t bit = (uint16_t)(1u << cls);
    if (__atomic_fetch_or(&policy()->said[prof], bit, __ATOMIC_RELAXED) & bit)      /* K28: 0 && */
        return;
    aether_audit(current_thread->tgid, 0, (uint64_t)prof << 32 | cls, AR_MAC_DENIED);
}

int mac_ask(unsigned prof, unsigned cls) {
    if (mac_has(prof, cls))
        return 1;
    mac_denied(prof, cls);
    return 0;
}

/* 1 when p is the directory `dir` (n bytes, 0 for "/") or a name below it. */
static int under(const char *dir, size_t n, const char *p) {
    for (size_t i = 0; i < n; i++)
        if (p[i] != dir[i])
            return 0;
    return !p[n] || p[n] == '/';        /* K2: 1 */
}

/* The rights the rules give on name p; *below: a rule starts below it. */
static int rights(unsigned prof, int mnt, uint32_t gen, const char *p, int *below) {
    const struct mac_policy *m = policy();
    size_t n = p[1] ? strlen(p) : 0;
    int got = 0;
    *below = 0;
    for (uint32_t i = 0; i < m->rules; i++) {
        const struct mac_rule *r = &m->rule[i];
        if (r->profile != prof || r->mnt != mnt || r->gen != gen)
            continue;
        if (under(r->path, r->len, p))
            got |= r->rights & ~MAC_START;
        else if (under(p, n, r->path))
            *below = 1;
    }
    return got;
}

/* §15.1: of the S rules that fit, the one with the longest path. */
unsigned mac_start(int mnt, uint32_t gen, const char *p) {
    const struct mac_policy *m = policy();
    const struct mac_rule *best = 0;
    for (uint32_t i = 0; m && i < m->rules; i++) {              /* K33: 0 && */
        const struct mac_rule *r = &m->rule[i];
        if ((r->rights & MAC_START) && r->mnt == mnt && r->gen == gen &&
            under(r->path, r->len, p) && (!best || r->len > best->len))      /* K37: !best */
            best = r;
    }
    return best ? best->profile : 0;
}

/* Rule n has an S for a name that already has one: which profile, then? */
static int start_twice(const struct mac_policy *m, uint32_t n) {
    const struct mac_rule *r = &m->rule[n];
    for (uint32_t i = 0; i < n && (r->rights & MAC_START); i++) {
        const struct mac_rule *q = &m->rule[i];
        if ((q->rights & MAC_START) && q->mnt == r->mnt && q->gen == r->gen &&
            q->len == r->len && under(q->path, q->len, r->path))
            return 1;
    }
    return 0;
}

int mac_path_ok(unsigned prof, int mnt, uint32_t gen, const char *p, int want) {
    int below;
    return (rights(prof, mnt, gen, p, &below) & want) == want;      /* K1: 1; K4: any of them */
}

/* The new name gives nothing the old one did not, and neither does a name
 * below it, for a directory. */
int mac_move_ok(unsigned prof, int mnt, uint32_t gen, const char *p, const char *q) {
    int below;
    int had = rights(prof, mnt, gen, p, &below);
    int has = rights(prof, mnt, gen, q, &below);
    return !(has & ~had) && !below;     /* K5: only !below; K6: not !below */
}

/* One rule: checked, and its path resolved for good. */
static int rule_in(const struct mac_policy *m, const struct mac_in *in, struct mac_rule *r) {
    char b[VFS_PATH_MAX];
    int bad = in->path[0] != '/' || !in->rights ||
              (in->rights & ~(DAC_R | DAC_W | DAC_X | MAC_START)) ||
              (in->rights & (MAC_START | DAC_X)) == MAC_START ||
              !in->profile || in->profile >= MAC_PROFILES || !(m->may[in->profile] & 1);
    for (unsigned i = 0; i < sizeof in->zero; i++)
        bad |= in->zero[i];
    if (bad || in->path[MAC_NAME_MAX - 1])
        return -EINVAL;
    int rc = vfs_rule_path(in->path, b, &r->mnt, &r->gen);
    if (rc != 0)
        return rc;
    size_t n = strlen(b);               /* never longer than in->path */
    memcpy(r->path, b, n + 1);
    r->len = (uint8_t)(n > 1 ? n : 0);
    r->profile = in->profile;
    r->rights = in->rights;
    return 0;
}

static long mac_load(long uarg, long len) {
    struct mac_head h;
    struct mac_in in;
    if (!cred_logs_ok() || __atomic_load_n(&current_thread->cred->mnt, __ATOMIC_RELAXED))   /* K26: 0 && */
        return -EPERM;
    if (len < (long)sizeof h)
        return -EINVAL;
    if (copyin(&h, (const void __user *)(uintptr_t)uarg, sizeof h) < 0)
        return -EFAULT;
    if (h.version != 1 || h.rules > MAC_RULES_MAX || h.agent >= MAC_PROFILES ||
        (h.agent && !(h.profile[h.agent].may & 1)) ||
        len != (long)(sizeof h + h.rules * sizeof in) || h.profile[0].may || h.profile[0].sig)
        return -EINVAL;
    struct mac_policy *m = (struct mac_policy *)kmalloc(sizeof *m + h.rules * sizeof m->rule[0]);
    if (!m)
        return -ENOMEM;
    memset(m, 0, sizeof *m);
    m->rules = h.rules;
    m->agent = h.agent;
    int rc = 0;
    for (int p = 1; p < MAC_PROFILES; p++) {
        m->may[p] = h.profile[p].may;
        m->sig[p] = h.profile[p].sig;
        if ((m->may[p] & ~MAC_MAY) || (!(m->may[p] & 1) && (m->may[p] | m->sig[p])))
            rc = -EINVAL;
    }
    for (uint32_t i = 0; i < m->rules && rc == 0; i++) {
        long at = uarg + (long)(sizeof h + i * sizeof in);
        rc = copyin(&in, (const void __user *)(uintptr_t)at, sizeof in) < 0
                 ? -EFAULT : rule_in(m, &in, &m->rule[i]);
        if (rc == 0 && start_twice(m, i))                       /* K40: 0 && */
            rc = -EINVAL;
    }
    struct mac_policy *none = 0;
    if (rc == 0 && !__atomic_compare_exchange_n(&g_mac, &none, m, 0,        /* K25: a store */
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        rc = -EBUSY;
    if (rc != 0)
        kfree(m);
    return rc;
}

static long mac_enter(long prof) {
    struct tcb *t = current_thread;
    const struct mac_policy *m = policy();
    if (!m)
        return -ENOENT;
    if (prof < 1 || prof >= MAC_PROFILES || !(m->may[prof] & 1))
        return -EINVAL;
    /* An undo removes files, which the profile could refuse. */
    if (mac_prof(t->cred) || t->is_sovereign || t->rb_log)     /* K24: not the first; K27: nor the second */
        return -EPERM;
    /* Alone, nobody else uses this credential or changes this address space. */
    if (!t->mm || __atomic_load_n(&t->mm->live, __ATOMIC_ACQUIRE) > 1)
        return -EBUSY;
    mm_lock(t);                         /* reclaim reads the areas */
    for (int i = 0; i < VM_AREA_MAX; i++)       /* K29: drop this */
        t->mm->vma[i].x_ok = 0;
    mm_unlock(t);
    mac_set(t->cred, (unsigned)prof);
    return 0;
}

/* op 0: load the policy at arg, len bytes. op 1: enter profile arg. */
static long sys_mac(long op, long arg, long len, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    if (op == 0)
        return mac_load(arg, len);
    return op == 1 && len == 0 ? mac_enter(arg) : -EINVAL;
}

void mac_register(void) {
    syscall_register(SYS_MAC, sys_mac);
}
