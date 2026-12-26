/* DDR-1222 P1a: credential system calls (C3.1). The rules are in
 * kernel/cred.c; this file only copies arguments in and out. */
#include "syscall.h"
#include "sched.h"
#include "cred.h"
#include "vfs.h"        /* DDR-1225 P3: vfs_set_view */
#include "uaccess.h"
#include "errno.h"
#include "mac.h"
#include "aether.h"

/* DDR-1222 A4 item 2: shared devices and the logs are euid 0 only. DDR-1225
 * §14.3 class 8: and in a profile only with its bit. DDR-1254 P1: never for an
 * agent, which has its spawner's ids. */
int cred_is_root(void) {
    struct cred s;
    cred_snap(current_thread->cred, &s);
    if (s.euid != 0)                                 /* A16: 0 && ; T10: != s.ubase */
        return 0;
    if (sched_of_agent(current_thread)) {            /* AR1: 0 && */
        aether_audit(current_thread->pid, 0, 0, AR_CAP_DENIED);
        return 0;
    }
    return mac_may(MAC_ROOT);                        /* K22 */
}

/* DDR-1225 §6.3: the logs carry global numbers, so a member cannot read them. */
int cred_logs_ok(void) {
    return cred_is_root() && !current_thread->cred->ns;     /* X8: no ns test */
}

static long sys_unshare(long flags, long a2, long a3, long a4, long a5, long a6) {
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (flags == 0 || (flags & ~(long)(NS_PID | NS_HOST | NS_NET)))
        return -EINVAL;
    return cred_unshare(current_thread->cred, (uint32_t)flags);
}

/* DDR-1225 P2b: read (set 0) or set (set 1) the caller's hostname. */
static long sys_hostname(long ubuf, long len, long set, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    char b[HOST_MAX + 1];
    if (set == 0) {
        long n = (long)cred_host_get(current_thread->cred, b);
        if (len <= n)                    /* no room for the NUL */
            return -EINVAL;
        if (copyout((void __user *)(uintptr_t)ubuf, b, (size_t)n + 1) < 0)
            return -EFAULT;
        return n;
    }
    if (set != 1 || len < 1 || len > HOST_MAX)
        return -EINVAL;
    if (copyin(b, (const void __user *)(uintptr_t)ubuf, (size_t)len) < 0)
        return -EFAULT;
    return cred_host_set(current_thread->cred, b, (uint32_t)len);
}

/* DDR-1225 P3: the authority is checked before anything is looked up. */
static long sys_mountns(long upath, long hide, long flags, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    if (flags != 0 || (hide & ~15L))
        return -EINVAL;
    char path[VFS_PATH_MAX];
    if (copyinstr(path, (const void __user *)(uintptr_t)upath, sizeof path, 0) < 0)
        return -EFAULT;
    if (!cred_is_root())                 /* Z6: 0 && */
        return -EPERM;
    if (current_thread->rb_log)          /* its undo goes by names; Z12: 0 && */
        return -EPERM;
    if (current_thread->root_mnt < 0)
        return -ENOENT;
    return vfs_set_view(path, (uint32_t)hide);
}

/* DDR-1225 P4b: ids 0..count-1 become base.. outside, for good. */
static long sys_usermap(long base, long count, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    if (base < 1 || count < 1 || count > (long)CRED_NOBODY ||
        base > (long)CRED_KEEP - count)              /* the last id is below KEEP */
        return -EINVAL;
    if (current_thread->is_sovereign)                /* T11: 0 && */
        return -EPERM;
    if (current_thread->rb_log)         /* its undo needs the ids; T14: 0 && */
        return -EPERM;
    return cred_usermap(current_thread->cred, (uint32_t)base, (uint32_t)count);
}

static long sys_getresid(long uout, long a2, long a3, long a4, long a5, long a6) {
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    struct cred s;
    cred_snap(current_thread->cred, &s);
    uint32_t out[6] = { s.ruid, s.euid, s.suid, s.rgid, s.egid, s.sgid };
    for (int i = 0; i < 6; i++)
        out[i] = cred_id_out(&s, out[i]);
    if (copyout((void __user *)(uintptr_t)uout, out, sizeof out) < 0)
        return -EFAULT;
    return 0;
}

/* DDR-1222 A7: an undo removes files with the ids its task has at the end, so
 * they must stay the ones it created the files with. */
static int ids_fixed(void) {
    return current_thread->rb_log != 0;              /* A19: 0 */
}

static long sys_setresuid(long r, long e, long s, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    if (ids_fixed())
        return -EPERM;
    return cred_setresuid(current_thread->cred, (uint32_t)r, (uint32_t)e, (uint32_t)s);
}

static long sys_setresgid(long r, long e, long s, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    if (ids_fixed())
        return -EPERM;
    return cred_setresgid(current_thread->cred, (uint32_t)r, (uint32_t)e, (uint32_t)s);
}

static long sys_getgroups(long n, long uout, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct cred s;
    cred_snap(current_thread->cred, &s);
    if (n == 0)
        return (long)s.ngroups;
    if (n < (long)s.ngroups)
        return -EINVAL;
    for (uint32_t i = 0; i < s.ngroups; i++)
        s.groups[i] = cred_id_out(&s, s.groups[i]);
    if (s.ngroups &&
        copyout((void __user *)(uintptr_t)uout, s.groups, s.ngroups * sizeof(uint32_t)) < 0)
        return -EFAULT;
    return (long)s.ngroups;
}

static long sys_setgroups(long n, long uin, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    if (ids_fixed())
        return -EPERM;
    if (n < 0 || n > CRED_NGROUPS)
        return -EINVAL;
    uint32_t g[CRED_NGROUPS];
    if (n && copyin(g, (const void __user *)(uintptr_t)uin, (size_t)n * sizeof(uint32_t)) < 0)
        return -EFAULT;
    return cred_setgroups(current_thread->cred, (uint32_t)n, g);
}

static long sys_umask(long mask, long a2, long a3, long a4, long a5, long a6) {
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return (long)cred_umask(current_thread->cred, (uint32_t)mask);
}

/* DDR-1225 P1: give up system calls for good. */
static long sys_scfilter(long uallow, long flags, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    uint64_t allow[CRED_SC_WORDS];
    if (flags != 0)
        return -EINVAL;
    if (copyin(allow, (const void __user *)(uintptr_t)uallow, sizeof allow) < 0)
        return -EFAULT;
    cred_sc_filter(current_thread->cred, allow);
    return 0;
}

void sys_cred_register(void) {
    syscall_register(SYS_SCFILTER,  sys_scfilter);
    syscall_register(SYS_UNSHARE,   sys_unshare);
    syscall_register(SYS_HOSTNAME,  sys_hostname);
    syscall_register(SYS_MOUNTNS,   sys_mountns);
    syscall_register(SYS_USERMAP,   sys_usermap);
    syscall_register(SYS_GETRESID,  sys_getresid);
    syscall_register(SYS_SETRESUID, sys_setresuid);
    syscall_register(SYS_SETRESGID, sys_setresgid);
    syscall_register(SYS_GETGROUPS, sys_getgroups);
    syscall_register(SYS_SETGROUPS, sys_setgroups);
    syscall_register(SYS_UMASK,     sys_umask);
}
