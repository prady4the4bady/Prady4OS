/* DDR-1222 P1a: process credentials (C3.1). One struct per process, shared
 * by its threads (clone takes a reference) and copied by fork, as the
 * capability table is (DDR-1181 §3.6). Capabilities stay the authority: an
 * id never grants what a capability does not (DDR-1222 §2.3). */
#ifndef PRADYOS_CRED_H
#define PRADYOS_CRED_H

#include <stdint.h>
#include "spinlock.h"

#define CRED_NGROUPS 16
#define CRED_KEEP    0xFFFFFFFFu        /* "unchanged" in SYS_SETRES*ID */
#define DAC_R 4                         /* DDR-1222 P1b: wanted access */
#define DAC_W 2
#define DAC_X 1                         /* search, on a directory */

struct cred {
    spinlock_t lk;
    uint32_t   refs;
    uint32_t   ruid, euid, suid, rgid, egid, sgid;
    uint32_t   umask;
    uint32_t   ngroups;
    uint32_t   groups[CRED_NGROUPS];
};

struct cred *cred_new_root(void);                /* ids 0, umask 022; refs 1   */
struct cred *cred_dup(struct cred *c);           /* fork: a copy, refs 1       */
void         cred_get(struct cred *c);           /* clone: one more thread     */
void         cred_put(struct cred *c);           /* the last reference frees   */
void         cred_snap(struct cred *c, struct cred *out);   /* consistent copy */
int          cred_setresuid(struct cred *c, uint32_t r, uint32_t e, uint32_t s);
int          cred_setresgid(struct cred *c, uint32_t r, uint32_t e, uint32_t s);
int          cred_setgroups(struct cred *c, uint32_t n, const uint32_t *g);
uint32_t     cred_umask(struct cred *c, uint32_t mask);    /* returns the old */
int          cred_in_group(const struct cred *snap, uint32_t gid);
int          cred_dac_ok(const struct cred *snap, uint32_t mode, uint32_t uid,
                         uint32_t gid, int want);           /* DDR-1222 §3.1 */
int          cred_may_signal(const struct cred *me, struct cred *to);  /* A4 */
int          cred_is_root(void);                 /* the caller's euid is 0 (A4) */
void         sys_cred_register(void);         /* kernel/syscall/sys_cred.c */

#endif
