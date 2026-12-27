/* kernel/syscall/sys_shell.c -- SYS_SHELL: a shell in a sandbox, for an agent
 * (DDR-1254 P4). A human has approved it by the name of its sandbox. The box is
 * made here from nothing, before the shell's first instruction, and the shell
 * has no way to change it. */
#include <stdint.h>
#include "syscall.h"
#include "errno.h"
#include "sched.h"
#include "mm.h"
#include "fd.h"
#include "pipe.h"
#include "elf.h"
#include "vfs.h"
#include "cred.h"
#include "mac.h"
#include "rgroup.h"
#include "../aether/aether.h"

#define BOX_NAME  16                    /* with the 0 at its end               */
#define BOX_UID   100000u               /* user 0 inside is this one outside   */
#define BOX_IDS   65536u
#define BOX_CPU   500u                  /* thousandths of one CPU              */
#define BOX_MEM   (32ull << 20)
#define BOX_IO    (4ull << 20)          /* bytes a second                      */
#define BOX_TOTAL (8ull << 20)          /* bytes written, for ever             */

extern const unsigned char prism_elf[], prism_elf_end[];

static int g_box_mnt = -1;              /* the volume of the AETHER daemon     */
void shell_set_volume(int mnt) { g_box_mnt = mnt; }

/* What a shell and simple programs need. No SYS_FSYNC: §5.4, "total". */
static const uint8_t allowed[] = {
    SYS_GETPID, SYS_YIELD, SYS_EXIT, SYS_READ, SYS_WRITE, SYS_WRITEV, SYS_OPEN, SYS_CLOSE,
    SYS_FSTAT, SYS_LSEEK, SYS_GETCWD, SYS_MMAP, SYS_MUNMAP, SYS_MPROTECT, SYS_MSYNC,
    SYS_EXECVE, SYS_FORK, SYS_WAIT4, SYS_PIPE, SYS_DUP2, SYS_POLL,
    SYS_SIGACTION, SYS_SIGACTION2, SYS_SIGPROCMASK, SYS_SIGRETURN, SYS_KILL,
    SYS_SET_TLS, SYS_THREAD_CREATE, SYS_THREAD_EXIT, SYS_FUTEX,
    SYS_GETDENTS, SYS_GETPROCS, SYS_UNLINK, SYS_FTRUNCATE, SYS_RENAME, SYS_LINK,
    SYS_MKDIR, SYS_FCHMOD, SYS_FLOCK, SYS_FCNTL, SYS_UMASK, SYS_GETRESID, SYS_GETGROUPS,
    SYS_TIME, SYS_CLOCK_GETTIME, SYS_NANOSLEEP,
};

static int name_ok(const char *s) {
    int n = 0;
    for (; n < BOX_NAME && s[n]; n++)
        if (!((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= '0' && s[n] <= '9') || s[n] == '-'))
            return 0;
    return n > 0 && n < BOX_NAME;
}

static int is_pipe(const struct fd_entry *e, int writes) {
    return e && e->kind == FD_PIPE && (e->flags == PIPE_WRITE_END) == writes;   /* BX3: e != 0 */
}

static void give(struct tcb *s, int fd, struct pipe *p, int writes) {
    struct fd_entry *e = &s->fdt.e[fd];
    pipe_incref(p, writes);
    e->kind = FD_PIPE;
    e->pipe = p;
    e->flags = writes ? PIPE_WRITE_END : 0;
}

static long start(struct tcb *t, const char *name, struct pipe *in, struct pipe *out) {
    uint64_t allow[CRED_SC_WORDS] = { 0 };
    struct mntns *view;
    struct tcb *s = 0;
    int r = vfs_box_view(g_box_mnt, name, BOX_UID, &view);
    if (r < 0)
        return r;
    for (unsigned i = 0; i < sizeof allowed; i++)
        allow[allowed[i] >> 6] |= 1UL << (allowed[i] & 63);
    struct cred *nc = cred_box(t->tgid, BOX_UID, BOX_IDS, allow, view);
    if (!nc) {
        mntns_put(view);
        return -ENOMEM;
    }
    if (mac_prof(t->cred))
        mac_set(nc, mac_prof(t->cred));
    if (elf_load_args(prism_elf, (uint64_t)(prism_elf_end - prism_elf), "BOXSH", 0, &s) != ELF_OK || !s) {
        cred_put(nc);
        return -ENOMEM;
    }
    struct mm *mm = s->mm;
    sched_swap_cred(s, nc);
    if (rg_box(s, BOX_CPU, BOX_MEM, BOX_IO, BOX_TOTAL) < 0 || sched_ns_join(s) != 0) {
        sched_destroy(s);                      /* never ran */
        mm_put(mm);
        return -ENOMEM;
    }
    s->root_mnt = g_box_mnt;
    s->parent_pid = t->tgid;
    s->agent_depth = 1;                        /* an agent's process (P1) */
    give(s, 0, in, 0);
    give(s, 1, out, 1);
    give(s, 2, out, 1);
    aether_audit(t->pid, ACTION_SHELL, s->pid, AR_SHELL);                       /* BX13: delete */
    long pid = (long)t->ns_child;
    sched_unblock(s);
    return pid;
}

static long sys_shell(long action, long in, long out, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    char name[BOX_NAME];
    /* §5.6: the box is made from nothing, so whoever is confined would gain. An
     * undo log (DDR-1171) could not take back what the shell did. */
    if (!t->is_agent || !cred_plain(t->cred) || rg_of(t) || t->rb_log) {
        aether_audit(t->pid, 0, SYS_SHELL, AR_CAP_DENIED);
        return -EPERM;
    }
    struct fd_entry *ei = fd_get(t, (int)in), *eo = fd_get(t, (int)out);
    if (!is_pipe(ei, 0) || !is_pipe(eo, 1))
        return -EBADF;
    if (g_box_mnt < 0)
        return -ENODEV;
    long r = aether_take(t->pid, (uint64_t)action, ACTION_SHELL, name, sizeof name);
    if (r < 0)
        return r;
    if (!name_ok(name))                                                         /* BX2: 0 && */
        return -EINVAL;
    if (sched_box_live(t->tgid))                                                /* BX4: 0 && */
        return -EBUSY;
    return start(t, name, ei->pipe, eo->pipe);
}

void sys_shell_register(void) {
    syscall_register(SYS_SHELL, sys_shell);
}
