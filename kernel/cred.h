/* DDR-1222 P1a: process credentials (C3.1). One struct per process, shared
 * by its threads (clone takes a reference) and copied by fork, as the
 * capability table is (DDR-1181 §3.6). Capabilities stay the authority: an
 * id never grants what a capability does not (DDR-1222 §2.3). */
#ifndef PRADYOS_CRED_H
#define PRADYOS_CRED_H

#include <stdint.h>
#include "spinlock.h"
#include "netlist.h"

#define CRED_NGROUPS 16
#define CRED_SC_WORDS 3                 /* DDR-1225: 192 system calls */
#define CRED_KEEP    0xFFFFFFFFu        /* "unchanged" in SYS_SETRES*ID */
#define CRED_NOBODY  65534u             /* DDR-1225 P4b: an id outside the range */
#define DAC_R 4                         /* DDR-1222 P1b: wanted access */
#define DAC_W 2
#define DAC_X 1                         /* search, on a directory */

/* DDR-1225 P2a: a process namespace. The numbers and `ended` are guarded by
 * the scheduler lock (sched.c), the count is atomic. */
#define NS_PID 1u                       /* SYS_UNSHARE */
#define NS_HOST 2u                      /* DDR-1225 P2b: alone or with others */
#define NS_NET 4u                       /* DDR-1225 P4a: likewise */
#define HOST_MAX 63                     /* a hostname's length, without its NUL */
struct pidns {
    uint32_t refs;                      /* credentials that point here */
    uint32_t next;                      /* the next number, from 2; never reused */
    uint32_t init_tgid;                 /* global number of number 1; 0 = none yet */
    uint32_t ended;                     /* number 1 has exited: nobody can join */
};

struct hostns;                          /* DDR-1225 P2b: cred.c */

/* DDR-1225 P3: a process's view of the file tree (vfs.c, vfs_route). Never
 * changed once made; the count is under cred.c's g_host_lk. */
#define MNT_ROOT_MAX 256                /* VFS_PATH_MAX */
struct mntns {
    uint32_t refs;
    int      mnt;                       /* the mount the root is on when mp is -1 */
    int8_t   mp;                        /* or the mount point (g_mp entry) it is on */
    uint8_t  hide;                      /* bit e: mount point e is not in this view */
    uint8_t  moved;                     /* the root moved: no mount points at all */
    uint16_t len;                       /* of root; 0: the mount's own root */
    char     root[MNT_ROOT_MAX];        /* the root directory on that mount */
};

/* DDR-1225 P4a: where the processes of a network namespace may connect to,
 * on top of the machine's list. Both fields are under cred.c's g_host_lk. */
struct netns {
    uint32_t       refs;
    struct netlist list;
};

struct cred {
    spinlock_t lk;
    uint32_t   refs;
    uint32_t   ruid, euid, suid, rgid, egid, sgid;
    uint32_t   umask;
    uint32_t   ngroups;
    uint32_t   groups[CRED_NGROUPS];
    uint64_t   sc_deny[CRED_SC_WORDS];   /* DDR-1225 P1: a set bit is a refused
                                          * system call; bits are only ever set */
    struct pidns *ns;                    /* DDR-1225 P2a: the one this process is
                                          * in, 0 = root; fixed at creation */
    struct pidns *ns_kids;               /* the one its next children go into */
    struct hostns *host;                 /* DDR-1225 P2b: its hostname, 0 = the
                                          * machine's; under cred.c's g_host_lk */
    struct mntns *mnt;                   /* DDR-1225 P3: its view of the file tree,
                                          * 0 = the whole one; under g_host_lk */
    struct netns *net;                   /* DDR-1225 P4a: 0 = only the machine's
                                          * list; set once, under lk */
    uint32_t ubase, ucount;              /* DDR-1225 P4b: ids 0..ucount-1 in ring 3
                                          * are ubase.. here; both 0: no range */
    uint8_t  prof;                       /* DDR-1225 P6a: its access profile, 0 =
                                          * none; set once (mac.c) */
    uint32_t box;                        /* DDR-1254 P4: the agent whose sandbox it
                                          * is in, 0 = none; fixed at creation */
};

/* DDR-1225 §2.3: is system call `num` refused? num is in 0..191. Lock-free:
 * one word, and a bit never goes back to 0. */
static inline int cred_sc_denied(const struct cred *c, long num) {
    return (int)((__atomic_load_n(&c->sc_deny[num >> 6], __ATOMIC_RELAXED) >>
                  (num & 63)) & 1);
}

struct cred *cred_new_root(void);                /* ids 0, umask 022; refs 1   */
struct cred *cred_dup(struct cred *c);           /* fork: a copy, refs 1       */
void         cred_get(struct cred *c);           /* clone: one more thread     */
void         cred_put(struct cred *c);           /* the last reference frees   */
void         cred_snap(struct cred *c, struct cred *out);   /* consistent copy */
int          cred_setresuid(struct cred *c, uint32_t r, uint32_t e, uint32_t s);
int          cred_setresgid(struct cred *c, uint32_t r, uint32_t e, uint32_t s);
int          cred_setgroups(struct cred *c, uint32_t n, const uint32_t *g);
void         cred_sc_filter(struct cred *c, const uint64_t *allow);   /* DDR-1225 */
uint32_t     cred_umask(struct cred *c, uint32_t mask);    /* returns the old */
int          cred_in_group(const struct cred *snap, uint32_t gid);
int          cred_dac_ok(const struct cred *snap, uint32_t mode, uint32_t uid,
                         uint32_t gid, int want);           /* DDR-1222 §3.1 */
int          cred_may_signal(const struct cred *me, struct cred *to);  /* A4 */
int          cred_is_root(void);                 /* the caller's euid is 0 (A4), and its profile lets it use that */
int          cred_usermap(struct cred *c, uint32_t base, uint32_t count);   /* DDR-1225 P4b: 0 | -EPERM */
int          cred_id_in(const struct cred *s, uint32_t *id);      /* ring 3's id to ours: 0 | -EINVAL */
uint32_t     cred_id_out(const struct cred *s, uint32_t id);      /* ours to ring 3's */
int          cred_root_over(const struct cred *s, uint32_t a, uint32_t b);  /* uid 0 for both ids */
int          cred_logs_ok(void);                 /* and it is in no namespace   */
int          cred_unshare(struct cred *c, uint32_t flags);  /* DDR-1225 P2: 0 | -EPERM | -ENOMEM */
uint32_t     cred_host_get(struct cred *c, char *out);      /* HOST_MAX + 1 bytes; the length */
int          cred_host_set(struct cred *c, const char *name, uint32_t len);  /* 0 | -EINVAL | -EPERM */
int          cred_net_ok(struct cred *c, const struct netaddr *a, uint16_t port);   /* DDR-1225 P4a: its namespace allows it */
int          cred_net_add(struct cred *c, const struct netaddr *a, uint16_t port);  /* 0 | -EPERM | -ENOSPC; 1: it is in none */
struct mntns *cred_mnt_get(struct cred *c);                 /* a reference, or 0 */
int          cred_mnt_set(struct cred *c, struct mntns *was, struct mntns *m);  /* takes m over; 0 if it is not `was` any more */
void         mntns_put(struct mntns *m);                    /* m may be 0 */
/* DDR-1254 P4: the credentials of a sandbox; takes `view` over. 0: no memory. */
struct cred *cred_box(uint32_t owner, uint32_t base, uint32_t count, const uint64_t *allow, struct mntns *view);
int          cred_plain(struct cred *c);      /* no view, namespace, id range or call filter */
void         sys_cred_register(void);         /* kernel/syscall/sys_cred.c */

#endif
