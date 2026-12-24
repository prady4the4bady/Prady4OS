/* kernel/mac.h -- DDR-1225 §14, §15 (C3.2 P6): mandatory access control. uid 0
 * can load one policy per boot, and a process can be put into a profile of it,
 * for good: by itself, or by the policy when it is an agent or starts a program
 * from a named place. What the profile does not allow is then refused, on top of
 * every other check. For a process in no profile a hook is one load and one
 * branch. */
#ifndef PRADYOS_MAC_H
#define PRADYOS_MAC_H

#include <stdint.h>
#include "cred.h"
#include "sched.h"

/* The classes of §14.3. NET, IPC, WINDOW and ROOT have a bit in a profile's
 * `may`, the one of their own number; bit 0 says that the profile exists. */
#define MAC_FILE   1
#define MAC_RUN    2
#define MAC_SIGNAL 3
#define MAC_NET    4
#define MAC_SHM    5
#define MAC_IPC    6
#define MAC_WINDOW 7
#define MAC_ROOT   8

/* The profile a process is in, 0 for none. Set once. */
static inline unsigned mac_prof(const struct cred *c) {
    return __atomic_load_n(&c->prof, __ATOMIC_RELAXED);
}
static inline void mac_set(struct cred *c, unsigned prof) {
    __atomic_store_n(&c->prof, (uint8_t)prof, __ATOMIC_RELAXED);
}

/* §15: who is in a profile without asking. 0 is none, also without a policy.
 * mac_start: what a program runs in that is started from p (as below) by a
 * process in no profile. */
int      mac_loaded(void);
unsigned mac_agent(void);
unsigned mac_start(int mnt, uint32_t gen, const char *p);

/* `prof` below is never 0, but in mac_sig_ok. None of these takes a lock but
 * mac_denied, which writes to the audit log: not under a spinlock. */
int  mac_has(unsigned prof, unsigned cls);      /* its bit for the class          */
int  mac_sig_ok(unsigned prof, unsigned to);    /* may it signal a process in `to`? */
void mac_denied(unsigned prof, unsigned cls);   /* a refusal: the first is recorded */
int  mac_ask(unsigned prof, unsigned cls);      /* mac_has, or a refusal          */

/* §14.4. p is a normalised path on mount mnt, whose generation is gen; want is
 * DAC_R|DAC_W|DAC_X. mac_move_ok: may a file go from name p to name q? */
int  mac_path_ok(unsigned prof, int mnt, uint32_t gen, const char *p, int want);
int  mac_move_ok(unsigned prof, int mnt, uint32_t gen, const char *p, const char *q);

/* May the caller use a class that has a bit? */
static inline int mac_may(unsigned cls) {
    unsigned p = mac_prof(current_thread->cred);
    return !p || mac_ask(p, cls);
}

void mac_register(void);                        /* SYS_MAC */

#endif
