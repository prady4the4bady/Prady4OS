/* user/prism.c — PRISM, the first interactive PRADYOS shell (Layer 5 slice 5e).
 *
 * A ring-3 C program launched by PID 1 init. It reads command lines from the
 * serial console (raw SYS_READ on fd 0 — musl stdin would need SYS_READV), and
 * writes prompts/output with musl printf (fflush'd: the console is non-tty so
 * stdout is fully buffered). Commands are one line, space-separated; no pipes,
 * redirection or quoting yet (ADR-024 §D3) -- all three have since shipped
 * (DDR-780/786 pipes+redirection, DDR-1067 quoting), and DDR-1087 adds
 * `source`: a script is an alternative LINE SOURCE for readline(), not a
 * second interpreter. Builtins dispatch in
 * process; `run` fork+execve+waits an external ELF. */
#include <stdio.h>
#include <string.h>

/* PRADYOS NSI numbers — keep in sync with kernel/syscall/syscall.h. */
#define SYS_GETPID 2
#define SYS_EXIT   4
#define SYS_READ   5
#define SYS_WRITE    6
#define SYS_OPEN   7
#define SYS_CLOSE  8
#define SYS_EXECVE 14
#define SYS_FORK   15
#define SYS_WAIT4  16
#define SYS_PIPE   17     /* DDR-780: PROC-A, (int fds[2]) -> 0 — pipes */
#define SYS_DUP2   18     /* DDR-778: PROC-A, already in the kernel — output redirection */
#define REDIR_SAVE_FD 9   /* DDR-778: parking slot for the real stdout (FD_MAX=64) */
#define REDIR_SAVE_IN 10  /* DDR-781: parking slot for the real stdin */
#define REDIR_SAVE_ERR 11 /* DDR-784: parking slot for the real stderr */
#define SYS_KILL   23     /* DDR-755: (pid, signum) -> 0 | -errno */
#define SIGTERM    15
#define SYS_GETDENTS 66     /* DDR-742: (path, index, name_buf) -> namelen | 0 | -errno */
#define SYS_GETPROCS 67     /* DDR-743: (index, struct procinfo*) -> 1 | 0(end) | -errno */
#define SYS_RENAME  95   /* DDR-956 */
#define SYS_DISK_LIST 104   /* DDR-1143: (struct disk_info*, n) -> total count */
#define SYS_INSTALL   105   /* DDR-1143: (idx, confirm, u64 *nonce) -> 0 | -errno */
#define SYS_UNLINK   68     /* DDR-744: (path) -> 0 | -errno */
#define O_WRONLY     0x1    /* DDR-745: touch open mode */
#define O_CREAT      0x40
#define O_TRUNC      0x200  /* DDR-782: kernel sys_file.h values (Linux octal 01000) */
#define O_APPEND     0x400  /* DDR-782: atomic append, honoured by the FD_VFS write path */
#define SYS_SYSINFO  71     /* DDR-748: (struct sysinfo*) -> 0 | -EFAULT */
#define SYS_TIME     72     /* DDR-749: (struct rtc_time*) -> 0 | -EFAULT */
#define SYS_DMESG    73     /* DDR-750: (buf, max) -> bytes | -EFAULT */
#define SYS_MEMINFO  74     /* DDR-752: (struct meminfo*) -> 0 | -EFAULT */
#define SYS_SETNAME  75     /* DDR-756: (const char *name) -> 0 | -EFAULT */

/* Mirror of kernel struct meminfo (sys_proc.c) — DDR-752. */
struct meminfo {
    unsigned long long total_pages, free_pages, used_pages;
    unsigned page_size, _pad;
};

/* Mirror of kernel struct sysinfo (sys_proc.c) — DDR-748. */
struct sysinfo {
    char vendor[16];
    char brand[64];
    unsigned cpu_count, feat_edx, feat_ecx, _pad;
    unsigned long long uptime_ticks, free_pages;
};
/* Mirror of kernel struct rtc_time (rtc.h) — DDR-749. */
struct rtc_time {
    unsigned short year;
    unsigned char  month, day, hour, minute, second;
};

/* Mirrors kernel struct procinfo (sched.h) — pure-value process snapshot. */
struct procinfo {
    unsigned int pid;
    unsigned int ppid;
    unsigned int state;     /* 0 ready 1 running 2 done 3 blocked 4 zombie */
    unsigned int flags;     /* bit 0 = user */
    char name[16];
    unsigned long long run_ticks;   /* DDR-754: 100 Hz ticks */
    unsigned long long dispatches;  /* DDR-754: switch-in count */
};
/* DDR-1098: the audit log's read surface. The record layout is mirrored from
 * kernel/aether/aether.h struct aether_audit_entry_pub; three other ring-3
 * probes carry the same copy, which is exactly why DDR-842 refused to widen it
 * and why the SEQUENCE travels beside the records in a cursor instead. */
#define SYS_READ_AUDIT     37   /* (buf*, max, cursor*|0) -> n entries copied         */
struct audit_rec {
    unsigned long long timestamp;
    unsigned pid, type;
    unsigned long long id;
    unsigned rc, _pad;
};
/* In/out. `from` is a 1-based append sequence (0 = the oldest still retained);
 * `first` is written BY THE KERNEL and is the only value in the exchange this
 * shell cannot manufacture -- which is why it is poisoned before every call. */
struct audit_cur { unsigned long long from, first; };
#define AUDIT_POISON 0xA0D17C0ULL

/* DDR-888 (item 36): the agent DSL's NSI surface. */
#define SYS_SUBMIT_ACTION  31   /* (type, payload*, len) -> id | -EPERM (agents only) */
#define SYS_POLL_RESULT    32   /* (action_id) -> status | -ESRCH                     */
#define SYS_APPROVE_ACTION 33   /* (action_id) -> 0 | -EPERM (CAP_SOVEREIGN)          */
#define SYS_SPAWN_AGENT    35   /* (path*, task*) -> pid | -EPERM (CAP_AGENT)         */
#define SYS_AGENT_ROSTER   53   /* (buf*, max) -> count  (ungated: observability)     */
#define EPERM              1
#define ESRCH              3
#define SYS_GET_MODE 29   /* L7: sovereign/manual toggle binding (DDR-701) */
#define SYS_SET_MODE 30

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}

/* Read one line from the console into buf (NUL-terminated); returns length, or
 * -1 on EOF/error. CR is ignored; LF ends the line. */
/* ---- DDR-1087: `source` -- a script is an alternative LINE SOURCE ---------
 *
 * NOT a second interpreter. main()'s dispatch is ~300 lines inline in the loop
 * body, so the alternative was to refactor it into execute_line() and call that
 * per script line -- a rewrite of the single most-asserted-on path in the shell
 * to gain nothing this needs. Switching the SOURCE touches only readline(), is
 * additive (with no script loaded this file behaves byte-for-byte as before),
 * and means quoting, redirection, pipes, $? and job control all work inside a
 * script for free and cannot drift from their interactive behaviour.
 *
 * ONE buffer, and that is why nesting is REFUSED rather than recursed: a nested
 * `source` would overwrite the outer script's bytes WHILE THE OUTER SCRIPT IS
 * MID-EXECUTION, so the shell would resume at an arbitrary offset of the wrong
 * file. Refusing is the bounded answer (S2). */
#define SCRIPT_MAX 2048
static char g_script[SCRIPT_MAX];
static int  g_script_len, g_script_pos, g_script_active;

/* Load `path` as the line source. Returns 0, or -1 having reported why.
 * An OVERSIZED script is REFUSED, never truncated: a truncated script executes
 * a PREFIX of the user's commands and then stops, which is worse than not
 * running -- and it is the failure a user would least expect to be silent. */
static int script_load(const char *path) {
    if (g_script_active) {
        fprintf(stderr, "prism: source: nested source is refused\n");
        fflush(stderr);
        return -1;
    }
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0) {
        fprintf(stderr, "prism: source: cannot open %s\n", path);
        fflush(stderr);
        return -1;
    }
    int total = 0;
    for (;;) {
        long r = nsi(SYS_READ, fd, (long)(g_script + total),
                     (long)(SCRIPT_MAX - total));
        if (r <= 0)
            break;
        total += (int)r;
        if (total >= SCRIPT_MAX) {           /* did not fit -> refuse, see above */
            nsi(SYS_CLOSE, fd, 0, 0);
            fprintf(stderr, "prism: source: %s exceeds %d bytes, not run\n",
                    path, SCRIPT_MAX - 1);
            fflush(stderr);
            return -1;
        }
    }
    nsi(SYS_CLOSE, fd, 0, 0);
    g_script_len = total;
    g_script_pos = 0;
    g_script_active = 1;
    return 0;
}

/* Next line from the loaded script, or -1 when it is exhausted (which clears
 * the flag, so the caller falls back to stdin on the very same call). */
static int script_line(char *buf, int max) {
    if (!g_script_active)
        return -1;
    if (g_script_pos >= g_script_len) {
        g_script_active = 0;
        return -1;
    }
    int n = 0;
    while (g_script_pos < g_script_len) {
        char c = g_script[g_script_pos++];
        if (c == '\n')
            break;
        if (c == '\r')
            continue;
        if (n < max - 1)
            buf[n++] = c;
    }
    buf[n] = 0;
    return n;
}

static int readline(char *buf, int max) {
    int n = 0;

    /* DDR-1087: the script is drained first; when it runs out the flag clears
     * and this falls through to the console read below, in this same call. */
    int sn = script_line(buf, max);
    if (sn >= 0)
        return sn;

    for (;;) {
        char c;
        long r = nsi(SYS_READ, 0, (long)&c, 1);
        if (r <= 0)
            return -1;
        if (c == '\r')
            continue;
        if (c == '\n') {
            buf[n] = 0;
            return n;
        }
        /* DDR-1039: ERASE. 0x7F (DEL) and 0x08 (BS) both arrive from real
         * terminals depending on the emulator, so both are honoured. Before
         * this, every byte was appended verbatim — a backspace landed IN the
         * command, so hepl<BS><BS>lp parsed as hepl\x7f\x7flp and matched no
         * builtin. Invisible to the suite (every gate injects byte-perfect
         * lines and none has ever typed a typo) and visible to a human on the
         * first mistake.
         *
         * At column zero this does nothing: n must not underflow, and there is
         * nothing of the user's to erase — the prompt is not theirs to delete.
         * That guard is UNCOVERED by the gate and DDR-1039 §4 says so: from
         * outside the shell, erasing at column zero and erasing nothing look
         * identical.
         *
         * No echo is emitted. sys_io.c:301 states there is no line discipline
         * in the console read either, and adding echo would put typed input
         * into the serial log that every gate asserts on (DDR-1039 §2). */
        if (c == 0x7F || c == 0x08) {
            if (n > 0)
                n--;
            continue;
        }
        if (n < max - 1)
            buf[n++] = c;
    }
}

/* DDR-789: exit status of the last reaped child, surfaced to the user as `$?`.
 * do_run and the DDR-786 pipeline loop already collected this and discarded it. */
static long last_status = 0;

/* DDR-789: expand tokens that are EXACTLY "$?" to the decimal last status. This
 * is deliberately not general variable expansion — no $VAR, no interpolation
 * inside a larger token, no quoting. The rotating buffers let a line mention $?
 * more than once; a token points at one until the next command overwrites it,
 * which is safe because expansion happens once per line, before dispatch. */
static void fmt_long(char *out, unsigned cap, long v) {
    /* snprintf is NOT in the musl subset (the same gap DDR-784 hit with stderr),
     * and one integer does not justify growing it. Bounded by cap (S2). */
    char tmp[24];
    unsigned n = 0;
    int neg = v < 0;
    unsigned long u = neg ? (unsigned long)(-(v + 1)) + 1UL : (unsigned long)v;
    do { tmp[n++] = (char)('0' + (u % 10)); u /= 10; } while (u && n < sizeof tmp);
    unsigned o = 0;
    if (neg && o + 1 < cap) out[o++] = '-';
    while (n > 0 && o + 1 < cap) out[o++] = tmp[--n];
    out[o] = 0;
}

static void expand_status(char **argv, int argc) {
    static char sbuf[4][64];
    static int  slot = 0;
    for (int i = 0; i < argc; i++) {
        unsigned n = (unsigned)strlen(argv[i]);
        /* A token ENDING in "$?" — so both `$?` alone and the usual idiom
         * `status=$?` work. Still not general expansion: no $VAR, and nothing is
         * substituted mid-token. Bounded copy into a fixed buffer (S2). */
        if (n < 2 || argv[i][n - 2] != '$' || argv[i][n - 1] != '?')
            continue;
        char *out = sbuf[slot];
        unsigned cap = (unsigned)sizeof sbuf[0], o = 0, pre = n - 2;
        for (unsigned k = 0; k < pre && o + 1 < cap; k++)
            out[o++] = argv[i][k];
        fmt_long(out + o, cap - o, last_status);
        argv[i] = out;
        slot = (slot + 1) % 4;
    }
}

/* Split s in place on runs of spaces; fills argv (up to maxv), returns argc,
 * or -1 on an unterminated quote.
 *
 * DDR-1067: this used to split on spaces ONLY, with no quote handling anywhere,
 * so `echo "hello world"` passed THREE arguments (quotes included) and a
 * filename containing a space could not be named at all. Since DDR-1032b wired
 * PRISM's `run` through to execve's argv marshalling, the defect also reached
 * the child process rather than stopping at the shell.
 *
 * '...' and "..." are both LITERAL here and are stripped. Writing is done
 * through a separate cursor `w` that trails `s`, so the token is rebuilt in
 * place: the result is never longer than the input, so no buffer is needed and
 * every caller is unchanged.
 *
 * An unterminated quote returns -1 rather than being treated as terminated: a
 * typo must not execute a command the user did not write, and this shell has no
 * continuation prompt to offer instead.
 *
 * NOT DONE, stated rather than implied (DDR-1067 §4.1): no backslash escapes;
 * no expansion inside double quotes (the `$?` substitution above is a
 * whole-token suffix match applied AFTER this, so "$?" behaves as $? does);
 * and quoting does NOT protect the operators -- `|`, `>`, `>>`, `<` and `2>`
 * are matched by strcmp on the STRIPPED token, so `echo ">"` still redirects. */
static int tokenize(char *s, char **argv, int maxv) {
    int argc = 0;
    while (*s && argc < maxv) {
        while (*s == ' ')
            *s++ = 0;
        if (!*s)
            break;
        argv[argc++] = s;
        char *w = s;                  /* write cursor, always <= s */
        while (*s && *s != ' ') {
            if (*s == '\'' || *s == '"') {
                char q = *s++;
                while (*s && *s != q)
                    *w++ = *s++;
                if (*s != q)
                    return -1;        /* unterminated */
                s++;                  /* consume the closing quote */
            } else {
                *w++ = *s++;
            }
        }
        char *end = s;                /* where the unquoted scan stopped */
        while (w < end)
            *w++ = 0;                 /* erase what the quote strip left behind */
    }
    return argc;
}

/* DDR-780: `cat` with no argument copies stdin -> stdout, the standard shell
 * behaviour. Without this nothing in PRISM consumes fd 0, so a pipe could not be
 * demonstrated (or used) at all. Bounded per read (S2); a closed/empty stdin just
 * yields EOF and returns. */
static void do_cat_stdin(void) {
    char b[256];
    long r;
    while ((r = nsi(SYS_READ, 0, (long)b, (long)sizeof b)) > 0)
        fwrite(b, 1, (size_t)r, stdout);
    fflush(stdout);
}

static void do_cat(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, 0 /*O_RDONLY*/, 0);
    if (fd < 0) {
        fprintf(stderr, "cat: cannot open %s\n", path);
        return;
    }
    char b[256];
    long r;
    while ((r = nsi(SYS_READ, fd, (long)b, (long)sizeof b)) > 0)
        fwrite(b, 1, (size_t)r, stdout);
    fflush(stdout);
    nsi(SYS_CLOSE, fd, 0, 0);
}


/* DDR-1247: a copy in /SPOOL is a print job. The service takes only .JOB files,
 * so it never sees half a copy. */
static void do_print(const char *path) {
    static char b[1024], nm[256], tmp[] = "/SPOOL/P00000.TMP", job[] = "/SPOOL/P00000.JOB";
    long r, w = 0, last = 0;
    for (long i = 0; (r = nsi(SYS_GETDENTS, (long)"/SPOOL", i, (long)nm)) > 0; i++) {
        long v = 0;                             /* after the highest number there is */
        int k = 1;
        while (r > 9 && k < 6 && nm[k] >= '0' && nm[k] <= '9') v = v * 10 + (nm[k++] - '0');
        if (k == 6 && v > last) last = v;
    }
    last = last % 99999 + 1;
    for (int k = 12; k > 7; k--, last /= 10) tmp[k] = job[k] = (char)('0' + last % 10);
    long in = nsi(SYS_OPEN, (long)path, 0 /*O_RDONLY*/, 0);
    if (in < 0) { fprintf(stderr, "print: cannot open %s\n", path); return; }
    long out = r < 0 ? r : nsi(SYS_OPEN, (long)tmp, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    while (out >= 0 && (r = nsi(SYS_READ, in, (long)b, sizeof b)) > 0 &&
           (w = nsi(SYS_WRITE, out, (long)b, r)) == r) {}
    nsi(SYS_CLOSE, in, 0, 0);
    if (out >= 0) nsi(SYS_CLOSE, out, 0, 0);
    if (out >= 0 && r == 0 && nsi(SYS_RENAME, (long)tmp, (long)job, 0) == 0) {
        printf("print: %s is job %.6s\n", path, job + 7);
        return;
    }
    if (out >= 0) nsi(SYS_UNLINK, (long)tmp, 0, 0);
    fprintf(stderr, "print: cannot write to /SPOOL\n");
}

/* ---- DDR-881 (item 34): job control ------------------------------------
 *
 * SCOPE, stated before the code. This is `&`, a job table, `jobs`, `fg`, and
 * signalling a job by %n. It is NOT ^Z/SIGTSTP stop-and-continue, and it is not
 * POSIX job control in the full sense — that needs process GROUPS and a tty
 * layer that owns a foreground group, and PRADYOS has neither. Claiming `bg`
 * and `%1` suspension on a kernel with no setpgid and no controlling terminal
 * would be a shell pretending to a capability the system does not have.
 *
 * What IS here is the part that is real without those: a background child that
 * the shell does not wait for, a table that remembers it, and a reap that turns
 * a finished child into a reported exit status instead of a silent zombie.
 */
#define NJOBS 8
#define WNOHANG 1

struct job {
    long pid;              /* 0 = free slot                                  */
    int  id;               /* %n as the user sees it                         */
    int  done;             /* reaped, status valid, not yet reported         */
    int  status;
    char cmd[64];
};
static struct job jobs_tab[NJOBS];
static int next_job_id = 1;

static struct job *job_slot(void) {
    for (int i = 0; i < NJOBS; i++)
        if (!jobs_tab[i].pid && !jobs_tab[i].done)
            return &jobs_tab[i];
    return 0;
}

static struct job *job_by_spec(const char *s) {
    if (*s == '%') s++;
    int n = 0;
    if (!*s) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
        n = n * 10 + (*s - '0');
    }
    for (int i = 0; i < NJOBS; i++)
        if (jobs_tab[i].id == n && (jobs_tab[i].pid || jobs_tab[i].done))
            return &jobs_tab[i];
    return 0;
}

/* Reap without blocking and REPORT. A background child that exits and is never
 * waited for stays a zombie holding its TCB, so this is not cosmetic: the shell
 * is the only thing that can collect them. Called before each prompt. */
static void jobs_reap(void) {
    for (int i = 0; i < NJOBS; i++) {
        if (!jobs_tab[i].pid)
            continue;
        int st = 0;
        long r = nsi(SYS_WAIT4, jobs_tab[i].pid, (long)&st, WNOHANG);
        if (r == jobs_tab[i].pid) {
            printf("[%d]+ Done(%d)   %s\n", jobs_tab[i].id, st, jobs_tab[i].cmd);
            jobs_tab[i].pid = 0;
            jobs_tab[i].done = 0;
            jobs_tab[i].id = 0;
        }
    }
}

static void job_record(long pid, const char *cmdline) {
    struct job *j = job_slot();
    if (!j) {
        /* Refuse rather than silently dropping the job: an unrecorded
         * background child can never be waited for or signalled, and the user
         * would see a command that appeared to start and then vanished. */
        fprintf(stderr, "jobs: table full (%d); run in foreground\n", NJOBS);
        return;
    }
    j->pid = pid;
    j->id = next_job_id++;
    j->done = 0;
    j->status = 0;
    int k = 0;
    while (cmdline[k] && k < (int)sizeof j->cmd - 1) { j->cmd[k] = cmdline[k]; k++; }
    j->cmd[k] = 0;
    printf("[%d] %ld\n", j->id, pid);
}

/* DDR-1032b: `av` is the run's own NULL-terminated vector -- av[0] is the path
 * and doubles as the child's argv[0], which is the execv(3) convention. Before
 * DDR-1032 the kernel discarded argv entirely, so `run /X a b` and `run /X` were
 * the same call; passing a vector here is what makes them differ. */
static void do_run_bg(char *const *av) {
    long kid = nsi(SYS_FORK, 0, 0, 0);
    if (kid == 0) {
        nsi(SYS_EXECVE, (long)av[0], (long)av, 0);
        nsi(SYS_EXIT, 127, 0, 0);
    }
    if (kid < 0) {
        fprintf(stderr, "run: fork failed\n");
        return;
    }
    job_record(kid, av[0]);             /* parent does NOT wait — that is `&` */
}

static void do_run(char *const *av) {
    long kid = nsi(SYS_FORK, 0, 0, 0);
    if (kid == 0) {
        nsi(SYS_EXECVE, (long)av[0], (long)av, 0);
        nsi(SYS_EXIT, 127, 0, 0);          /* execve failed: child gives up */
    }
    if (kid < 0) {
        fprintf(stderr, "run: fork failed\n");
        return;
    }
    int st = 0;
    nsi(SYS_WAIT4, kid, (long)&st, 0);     /* block until the child finishes */
    last_status = st;                      /* DDR-789: surfaced as `$?` */
}

int main(void) {
    printf("PRISM_READY\n");
    fflush(stdout);

    char line[256];
    char *argv[16];
    for (;;) {
        jobs_reap();                   /* DDR-881: report finished background jobs */
        /* DDR-1087: no prompt for a line the user did not type. PRISM shares
         * COM1 with the kernel and every gate asserts on that log, so emitting
         * one prompt per script line would put N spurious lines into the
         * capture. The INTERACTIVE prompt is unchanged. */
        if (!g_script_active) {
            printf("prism> ");
            fflush(stdout);
        }

        int len = readline(line, sizeof line);
        if (len < 0)                       /* EOF: controlled exit, init won't respawn */
            return 0;
        int argc = tokenize(line, argv, 16);
        if (argc < 0) {                    /* DDR-1067: unterminated quote.
                                            * Reported and NOT run -- a typo must
                                            * not execute a command the user did
                                            * not write, and there is no
                                            * continuation prompt to offer. */
            fprintf(stderr, "prism: unterminated quote\n");
            fflush(stderr);
            last_status = 2;
            continue;
        }
        if (argc == 0)
            continue;
        expand_status(argv, argc);         /* DDR-789: `$?` -> last exit status */
        /* DDR-881 (item 34): a trailing `&`. Stripped BEFORE redirection and
         * pipe parsing so neither ever sees it as a filename or a command — the
         * same ordering trap DDR-868 hit with `2>&1`, which had to be matched
         * before the generic `2>` prefix or it read as a redirect to a file
         * literally named "&1". */
        int background = 0;
        if (argc > 0 && !strcmp(argv[argc - 1], "&")) {
            background = 1;
            argv[--argc] = 0;
            if (argc == 0)
                continue;                  /* a bare `&` is not a command */
        }
        /* DDR-780: pipes `cmd1 | cmd2`. PRISM builtins are internal functions,
         * not execs, so the fork must wrap the builtin DISPATCH itself. Rather
         * than hoist the 120-line if/else chain into a function, each child sets
         * up its fds here and FALLS THROUGH to the existing dispatch, then exits
         * at the bottom of the loop (see `pipe_child`). Exactly one pipe and two
         * children — bounded (S2); a fault in a builtin now kills only the child,
         * not the shell (S6). */
        /* DDR-786 generalises this to N stages. DDR-780 scanned for the FIRST `|`
         * only, and its right-hand child fell through having already passed this
         * block — so a second `|` reached the builtin as a literal token (`cat`
         * would try to open a file named "|"). The shell now splits the line into
         * all its stages up front and forks each one itself, threading a pipe
         * between neighbours. That keeps the correct topology — N processes, one
         * waiter — instead of leaving an intermediate shell at each boundary
         * holding the previous read end open (which, with non-blocking 4 KiB
         * pipes, silently drops output rather than hanging). */
        int pipe_child = 0;
        {
            int cut[8];                                /* start index of each stage */
            int nstage = 1, bad = 0;
            cut[0] = 0;
            for (int i = 0; i < argc; i++) {
                if (strcmp(argv[i], "|") != 0)
                    continue;
                /* `|` first, last, or doubled is malformed — reject before any
                 * fork, so a bad line costs no processes (S2). */
                if (i == 0 || i + 1 >= argc || !strcmp(argv[i + 1], "|")) { bad = 1; break; }
                if (nstage >= (int)(sizeof cut / sizeof cut[0])) { bad = 1; break; }
                argv[i] = 0;                           /* terminate the previous stage */
                cut[nstage++] = i + 1;
            }
            if (bad) {
                fprintf(stderr, "pipe: missing command\n"); fflush(stderr); continue;
            }
            if (nstage > 1) {
                long pids[8];
                int prev_read = -1, forked = 0, am_child = 0;
                for (int s = 0; s < nstage; s++) {
                    int fds[2] = { -1, -1 };
                    if (s + 1 < nstage && nsi(SYS_PIPE, (long)fds, 0, 0) != 0) {
                        fprintf(stderr, "pipe: unavailable\n"); fflush(stderr);
                        break;                         /* reap what we already forked */
                    }
                    long pid = nsi(SYS_FORK, 0, 0, 0);
                    if (pid == 0) {                    /* this stage's process */
                        if (prev_read >= 0) {
                            nsi(SYS_DUP2, prev_read, 0, 0);
                            nsi(SYS_CLOSE, prev_read, 0, 0);
                        }
                        if (fds[1] >= 0) {
                            nsi(SYS_DUP2, fds[1], 1, 0);
                            nsi(SYS_CLOSE, fds[0], 0, 0);
                            nsi(SYS_CLOSE, fds[1], 0, 0);
                        }
                        int n = 0;                     /* shift this stage down to argv[0] */
                        for (int i = cut[s]; i < argc && argv[i]; i++) argv[n++] = argv[i];
                        argc = n;
                        pipe_child = 1;
                        am_child = 1;
                        break;                         /* fall through to the dispatch */
                    }
                    pids[forked++] = pid;
                    /* The parent must hold NO pipe end open, or the reader never
                     * sees EOF and the shell wedges (the DDR-780 lesson, applied
                     * once per stage boundary). */
                    if (prev_read >= 0) nsi(SYS_CLOSE, prev_read, 0, 0);
                    if (fds[1] >= 0)    nsi(SYS_CLOSE, fds[1], 0, 0);
                    prev_read = fds[0];
                }
                if (!am_child) {
                    if (prev_read >= 0) nsi(SYS_CLOSE, prev_read, 0, 0);
                    /* int, not long: sys_wait4 copies out sizeof(int), so a long
                     * would leave its upper bytes uninitialised (DDR-789). */
                    int st = 0;
                    for (int i = 0; i < forked; i++) {
                        nsi(SYS_WAIT4, pids[i], (long)&st, 0);
                        /* DDR-789: a pipeline reports its LAST stage's status,
                         * as a real shell does; pids[] is in stage order. */
                        if (i == forked - 1)
                            last_status = st;
                    }
                    continue;                          /* parent runs no builtin */
                }
            }
        }

        const char *cmd = argv[0];

        /* DDR-778: output redirection `cmd ... > file`. Scan from index 1 so a
         * leading "> file" can never leave argv[0] undefined; truncating argc at
         * the '>' hides the redirect tokens from the builtin. Ring-3 only —
         * SYS_DUP2 (PROC-A) and O_CREAT|O_WRONLY already exist. */
        /* DDR-781 extends this to `<` and `>>`. argc is truncated at the FIRST
         * redirect token so the builtin sees only its own arguments. */
        /* DDR-784 adds `2>`. Diagnostics now go to stderr, so redirecting fd 2 is
         * observable; `2>` truncates like `>` (DDR-782 flags). */
        /* DDR-868 (item 33) adds `2>>` and `2>&1`.
         *
         * `2>&1` takes NO filename, so it must be matched before the
         * "next token is the target" logic — treating it as `2>` followed by a
         * file named "&1" would create a junk file and leave stderr pointing at
         * it, which looks like it worked. */
        const char *redir = 0, *redir_in = 0, *redir_e = 0;
        int redir_err = 0, redir_append = 0, redir_e_append = 0;
        int redir_e_to_out = 0, cut = argc;
        for (int i = 1; i < argc; i++) {
            int is_out  = !strcmp(argv[i], ">");
            int is_app  = !strcmp(argv[i], ">>");
            int is_in   = !strcmp(argv[i], "<");
            int is_e    = !strcmp(argv[i], "2>");
            int is_eapp = !strcmp(argv[i], "2>>");
            int is_edup = !strcmp(argv[i], "2>&1");
            if (!is_out && !is_app && !is_in && !is_e && !is_eapp && !is_edup)
                continue;
            if (i < cut) cut = i;
            if (is_edup) {               /* no operand — do not consume a token */
                redir_e_to_out = 1;
                redir_e = 0;             /* last one wins, as a real shell does */
                continue;
            }
            if (i + 1 >= argc) { redir_err = 1; break; }
            if (is_in)      redir_in = argv[i + 1];
            else if (is_e || is_eapp) {
                redir_e = argv[i + 1];
                redir_e_append = is_eapp;
                redir_e_to_out = 0;      /* an explicit file overrides an earlier 2>&1 */
            }
            else          { redir = argv[i + 1]; redir_append = is_app; }
            i++;                         /* skip the filename token */
        }
        argc = cut;
        if (redir_err) {
            fprintf(stderr, "redirect: missing filename\n");
            fflush(stderr);
            continue;                    /* fds untouched — nothing to restore */
        }
        long redir_save = -1, redir_save_in = -1, redir_save_err = -1;
        if (redir_in) {                  /* DDR-781: `< file` */
            long ifd = nsi(SYS_OPEN, (long)redir_in, 0 /*O_RDONLY*/, 0);
            if (ifd < 0) {
                fprintf(stderr, "redirect: cannot open %s\n", redir_in);
                fflush(stderr);
                continue;
            }
            nsi(SYS_DUP2, 0, REDIR_SAVE_IN, 0);   /* stash the real stdin */
            nsi(SYS_DUP2, ifd, 0, 0);
            nsi(SYS_CLOSE, ifd, 0, 0);
            redir_save_in = REDIR_SAVE_IN;
        }
        if (redir_e) {                   /* DDR-784 `2> file`, DDR-868 `2>> file` */
            long eflags = O_CREAT | O_WRONLY | (redir_e_append ? O_APPEND : O_TRUNC);
            long efd = nsi(SYS_OPEN, (long)redir_e, eflags, 0);
            if (efd < 0) {
                fprintf(stderr, "redirect: cannot open %s\n", redir_e);
                fflush(stderr);
                if (redir_save_in >= 0) {         /* undo the stdin swap */
                    nsi(SYS_DUP2, redir_save_in, 0, 0);
                    nsi(SYS_CLOSE, redir_save_in, 0, 0);
                }
                continue;                /* still before the stdout swap — safe */
            }
            fflush(stderr);              /* musl leaves stderr unbuffered, but be explicit */
            nsi(SYS_DUP2, 2, REDIR_SAVE_ERR, 0);  /* stash the real stderr */
            nsi(SYS_CLOSE, efd, 0, 0);
            redir_save_err = REDIR_SAVE_ERR;
        }
        if (redir) {
            /* DDR-782: the kernel now honours O_TRUNC and O_APPEND, so `>` really
             * replaces the file and `>>` appends atomically per write(). */
            long oflags = O_CREAT | O_WRONLY | (redir_append ? O_APPEND : O_TRUNC);
            long rfd = nsi(SYS_OPEN, (long)redir, oflags, 0);
            if (rfd < 0) {
                /* stderr may already be redirected — that is where a real shell
                 * puts this message too. Unwind exactly the swaps made so far. */
                fprintf(stderr, "redirect: cannot open %s\n", redir);
                fflush(stderr);
                if (redir_save_err >= 0) {
                    nsi(SYS_DUP2, redir_save_err, 2, 0);
                    nsi(SYS_CLOSE, redir_save_err, 0, 0);
                }
                if (redir_save_in >= 0) {
                    nsi(SYS_DUP2, redir_save_in, 0, 0);
                    nsi(SYS_CLOSE, redir_save_in, 0, 0);
                }
                continue;                /* still before the stdout swap — safe */
            }
            fflush(stdout);              /* don't spill buffered console text into the file */
            nsi(SYS_DUP2, 1, REDIR_SAVE_FD, 0);   /* stash the real stdout */
            nsi(SYS_DUP2, rfd, 1, 0);
            nsi(SYS_CLOSE, rfd, 0, 0);
            redir_save = REDIR_SAVE_FD;
        }

        /* DDR-868 (item 33): `2>&1` — point stderr at WHATEVER fd 1 IS NOW.
         *
         * ORDER IS THE WHOLE POINT, and it is why this sits after the `>` block
         * rather than beside the `2>` one. `cmd > f 2>&1` must send both streams
         * to f, which only works if fd 1 already refers to f when fd 2 is
         * duplicated from it. Doing it earlier would capture the console, and
         * `cmd > f 2>&1` would silently leave errors on the terminal — the exact
         * bug this syntax exists to avoid, and one that looks like it worked.
         *
         * Note this is a SNAPSHOT, not an alias: a later change to fd 1 does not
         * follow. That matches the shell semantics being implemented. */
        if (redir_e_to_out && redir_save_err < 0) {
            fflush(stderr);
            nsi(SYS_DUP2, 2, REDIR_SAVE_ERR, 0);  /* stash the real stderr */
            nsi(SYS_DUP2, 1, 2, 0);               /* fd 2 := current fd 1      */
            redir_save_err = REDIR_SAVE_ERR;
        }

        if (!strcmp(cmd, "help")) {
            printf("builtins: help echo cat print run ls ps jobs fg kill wait source agent action audit setname touch rm mv uname date uptime dmesg free mode install exit\n");
        } else if (!strcmp(cmd, "install")) {                /* DDR-1143 */
            /* `install` lists the disks; `install <idx> WIPE-<name><idx>`
             * wipes one and lays the installed layout on it. The kernel checks
             * the typed confirmation and that the caller is THIS shell (not a
             * fork of it); the shell only relays. Static, not a local: see the
             * `audit` builtin for the measured stack-window reason. */
            static struct { char name[16]; unsigned long long sectors;
                            unsigned flags, index; } di[16];
            if (argc < 3) {
                long n = nsi(SYS_DISK_LIST, (long)di, 16, 0);
                if (n < 0) { fprintf(stderr, "install: disk list rc=%ld\n", n); }
                for (long i = 0; i < n && i < 16; i++) {
                    unsigned f = di[i].flags;
                    printf("install: disk %u %s %llu MiB%s%s%s%s%s%s\n", di[i].index,
                           di[i].name, di[i].sectors / 2048,
                           (f & 1) ? " phys" : "", (f & 2) ? " ramdisk" : "",
                           (f & 4) ? " part" : "", (f & 8) ? " blank" : "",
                           (f & 16) ? " installed" : "",
                           (f & 64) ? " removable" : "");      /* DDR-1235 S2 */
                }
                printf("install: to wipe disk N type: install N WIPE-<name>N\n");
            } else {
                long idx = 0;
                for (const char *p = argv[1]; *p >= '0' && *p <= '9'; p++)
                    idx = idx * 10 + (*p - '0');
                static unsigned long long nonce;
                long r = nsi(SYS_INSTALL, idx, (long)argv[2], (long)&nonce);
                if (r == 0)
                    printf("install: done nonce=%016llx -- remove the install medium and reboot\n", nonce);
                else
                    fprintf(stderr, "install: refused rc=%ld\n", r);
            }
        } else if (!strcmp(cmd, "mode")) {
            /* L7 (DDR-701): the Sovereign/Manual toggle binding. `mode [get]`
             * reads SYS_GET_MODE; `mode set sovereign|manual` attempts
             * SYS_SET_MODE — denied here (no CAP_SOVEREIGN), proving the gate. */
            if (argc >= 3 && !strcmp(argv[1], "set")) {
                int want = !strcmp(argv[2], "sovereign") ? 1 : 0;
                long r = nsi(SYS_SET_MODE, want, 0, 0);
                if (r == 0)
                    printf("mode: set %s\n", want ? "SOVEREIGN" : "MANUAL");
                else
                    fprintf(stderr, "mode: denied (rc=%ld) — toggling requires CAP_SOVEREIGN\n", r);
            } else {
                long m = nsi(SYS_GET_MODE, 0, 0, 0);
                printf("MODE: %s\n", m ? "SOVEREIGN" : "MANUAL");
            }
        } else if (!strcmp(cmd, "echo")) {
            for (int i = 1; i < argc; i++)
                printf("%s%s", argv[i], i + 1 < argc ? " " : "");
            printf("\n");
        } else if (!strcmp(cmd, "cat")) {
            if (argc < 2) do_cat_stdin();        /* DDR-780: `... | cat` */
            else do_cat(argv[1]);
        } else if (!strcmp(cmd, "print")) {
            if (argc != 2) fprintf(stderr, "print: usage: print <path>\n");
            else do_print(argv[1]);
        } else if (!strcmp(cmd, "run")) {
            if (argc < 2) fprintf(stderr, "run: usage: run <path> [args...] [&]\n");
            else {
                /* DDR-1032b: hand the child everything after `run`, path first.
                 * Bounded by argv[]'s own 16 slots, less one for the NULL. */
                char *rv[16];
                int n = 0;
                for (int i = 1; i < argc && argv[i] && n < 15; i++)
                    rv[n++] = argv[i];
                rv[n] = 0;
                if (background) do_run_bg(rv);         /* DDR-881 */
                else do_run(rv);
            }
        } else if (!strcmp(cmd, "ls")) {
            const char *dir = (argc > 1) ? argv[1] : "/";   /* DDR-742 */
            char nm[256];
            int any = 0;
            for (long i = 0; ; i++) {
                long len = nsi(SYS_GETDENTS, (long)dir, i, (long)nm);
                if (len <= 0) break;
                for (const char *c = nm; *c; c++)          /* DDR-1258 5.3 */
                    printf(*c >= ' ' && *c <= '~' ? "%c" : "\\x%02x", (unsigned char)*c);
                printf("\n");
                any = 1;
            }
            if (!any) fprintf(stderr, "ls: %s: empty or not a directory\n", dir);
        } else if (!strcmp(cmd, "ps")) {
            /* DDR-743: enumerate the scheduler ring via SYS_GETPROCS. */
            static const char st[] = "RrDBZ";     /* ready run done blkd zomb */
            printf("  PID  PPID S U    CPUms   DISP NAME\n");
            struct procinfo pi;
            for (long i = 0; ; i++) {
                if (nsi(SYS_GETPROCS, i, (long)&pi, 0) <= 0) break;
                char s = (pi.state < sizeof st - 1) ? st[pi.state] : '?';
                printf("%5u %5u %c %c %8llu %6llu %s\n",
                       pi.pid, pi.ppid, s, (pi.flags & 1) ? 'u' : 'k',
                       pi.run_ticks * 10ULL, pi.dispatches, pi.name);
            }
        } else if (!strcmp(cmd, "touch")) {
            /* DDR-745: create-if-absent an empty file on the (FAT) root. */
            if (argc < 2) printf("touch: usage: touch <path>\n");
            else {
                long fd = nsi(SYS_OPEN, (long)argv[1], O_CREAT | O_WRONLY, 0);
                if (fd < 0) printf("touch: cannot create %s\n", argv[1]);
                else { nsi(SYS_CLOSE, fd, 0, 0); printf("touch: %s\n", argv[1]); }
            }
        } else if (!strcmp(cmd, "mv")) {
            /* DDR-956: rename within the shell root mount. Both paths go to
             * SYS_RENAME unchanged -- there is no cross-mount form to reject,
             * because a process only ever sees t->root_mnt. */
            if (argc < 3) printf("mv: usage: mv <old> <new>\n");
            else if (nsi(SYS_RENAME, (long)argv[1], (long)argv[2], 0) == 0)
                printf("mv: %s -> %s\n", argv[1], argv[2]);
            else
                printf("mv: cannot rename %s\n", argv[1]);
        } else if (!strcmp(cmd, "rm")) {
            /* DDR-745: remove a file (or empty dir) from the root. */
            if (argc < 2) printf("rm: usage: rm <path>\n");
            else if (nsi(SYS_UNLINK, (long)argv[1], 0, 0) == 0)
                printf("rm: removed %s\n", argv[1]);
            else
                printf("rm: cannot remove %s\n", argv[1]);
        } else if (!strcmp(cmd, "uname")) {                  /* DDR-751 */
            struct sysinfo si;
            if (nsi(SYS_SYSINFO, (long)&si, 0, 0) == 0)
                printf("uname: %s \"%s\" cpus=%u\n",
                       si.vendor, si.brand[0] ? si.brand : "(none)", si.cpu_count);
            else
                printf("uname: unavailable\n");
        } else if (!strcmp(cmd, "date")) {                   /* DDR-751 */
            struct rtc_time t;
            if (nsi(SYS_TIME, (long)&t, 0, 0) == 0)
                printf("date: %04u-%02u-%02u %02u:%02u:%02u\n",
                       t.year, t.month, t.day, t.hour, t.minute, t.second);
            else
                printf("date: unavailable\n");
        } else if (!strcmp(cmd, "uptime")) {                 /* DDR-751 */
            struct sysinfo si;
            if (nsi(SYS_SYSINFO, (long)&si, 0, 0) == 0)
                printf("uptime: %llus\n", si.uptime_ticks / 100ULL);  /* 100 Hz tick */
            else
                printf("uptime: unavailable\n");
        } else if (!strcmp(cmd, "dmesg")) {                  /* DDR-751 */
            char b[4096];
            long n = nsi(SYS_DMESG, (long)b, (long)sizeof b, 0);
            printf("dmesg: %ld bytes\n", n > 0 ? n : 0);
            if (n > 0) fwrite(b, 1, (size_t)n, stdout);
        } else if (!strcmp(cmd, "audit")) {                  /* DDR-1098 */
            /* WHY THIS EXISTS. SYS_VERIFY_AUDIT (93) reports the INDEX of the
             * first tampered record, and DDR-842 says in as many words why an
             * index rather than a boolean: "tampered at entry 1204" locates the
             * event being hidden. Until DDR-1098 ring 3 could not read entry
             * 1204 -- aether_audit_read returned the newest n and nothing else,
             * clamped to 64 of a 4096-entry ring. The verifier's answer was
             * unactionable from the only ring that receives it.
             *
             * The 64 clamp is unchanged and is now a PAGE SIZE, not a ceiling:
             * this loop resumes at first + n, so a request for more than 64 is
             * simply more syscalls. On a kernel that ignores the cursor every
             * call returns the same newest window, which is what dup= reports,
             * and `first` keeps the poison, which is what pois= reports. */
            unsigned long long from = 0;
            long want = 16;
            if (argc >= 2) { const char *p = argv[1]; from = 0;
                             while (*p >= '0' && *p <= '9') from = from * 10 + (unsigned)(*p++ - '0'); }
            if (argc >= 3) { const char *p = argv[2]; want = 0;
                             while (*p >= '0' && *p <= '9') want = want * 10 + (*p++ - '0'); }
            if (want <= 0) want = 16;
            /* STATIC, NOT A LOCAL, and it is not a style preference -- it was
             * measured. A 2 KiB local here pushed this function's frame (which
             * already carries dmesg's char b[4096]) past ADR-038's eagerly-mapped
             * stack window, and because vmm_user_range_ok validates a syscall
             * pointer WITHOUT faulting the page in, the next builtin to hand the
             * kernel a stack buffer got -EFAULT rather than a fault: the observed
             * symptom was `agent list: rc=-14` from an UNRELATED builtin whose
             * own bits[16] had landed on an unmapped page. ADR-038 sized
             * USER_STACK_EAGER_PAGES = 8 by measurement for exactly this reason;
             * a shell builtin must not spend that budget. */
            static struct audit_rec buf[64];
            struct audit_cur cur;
            struct audit_rec prev0;
            int have_prev = 0, dup = 0, pois = 0;
            long total = 0, calls = 0;
            unsigned long long first0 = 0, lost = 0;
            cur.from = from;
            while (want > 0) {
                long ask = (want > 64) ? 64 : want;
                cur.first = AUDIT_POISON;     /* only the kernel can clear this */
                long n = nsi(SYS_READ_AUDIT, (long)buf, ask, (long)&cur);
                calls++;
                if (cur.first == AUDIT_POISON) pois = 1;
                if (n <= 0) break;
                if (calls == 1) {
                    first0 = cur.first;
                    /* Wrap loss is meaningful only against an explicit start:
                     * from == 0 asks for the NEWEST window, which by definition
                     * skipped nothing. Reporting first - 0 there would print the
                     * whole log length as "lost", which is the opposite of true. */
                    lost = (from != 0 && cur.first > from) ? (cur.first - from) : 0ULL;
                }
                /* Two consecutive windows that START with the same record mean
                 * the cursor did not advance the read -- the signature of a
                 * kernel serving `newest n` regardless of what was asked. */
                if (have_prev && prev0.timestamp == buf[0].timestamp
                              && prev0.id == buf[0].id
                              && prev0.pid == buf[0].pid
                              && prev0.type == buf[0].type)
                    dup = 1;
                prev0 = buf[0]; have_prev = 1;
                for (long i = 0; i < n; i++)
                    printf("audit %llu t=%llu pid=%u type=%u rc=%u id=%llu\n",
                           cur.first + (unsigned long long)i, buf[i].timestamp,
                           buf[i].pid, buf[i].type, buf[i].rc, buf[i].id);
                total += n;
                want  -= n;
                cur.from = cur.first + (unsigned long long)n;
                if (n < ask) break;           /* caught up with the newest */
            }
            printf("PRADYOS_AUDIT first=%llu n=%ld calls=%ld dup=%d pois=%d lost=%llu\n",
                   first0, total, calls, dup, pois, lost);
        } else if (!strcmp(cmd, "agent")) {                  /* DDR-888 item 36 */
            /* The agent DSL. PRISM runs WITHOUT CAP_AGENT and WITHOUT
             * CAP_SOVEREIGN, so the privileged verbs here are expected to be
             * REFUSED — and printing the refusal is the point. A shell that
             * offered `agent spawn` and silently did nothing would look like a
             * missing feature; one that appeared to succeed would be worse. */
            if (argc >= 2 && !strcmp(argv[1], "list")) {
                unsigned char bits[16];
                long n = nsi(SYS_AGENT_ROSTER, (long)bits, (long)sizeof bits, 0);
                if (n < 0) {
                    fprintf(stderr, "agent list: rc=%ld\n", n);
                } else {
                    int active = 0;
                    for (long i = 0; i < n; i++)
                        if (bits[i]) active++;
                    printf("AGENT ROSTER slots=%ld active=%d\n", n, active);
                }
            } else if (argc >= 3 && !strcmp(argv[1], "spawn")) {
                long r = nsi(SYS_SPAWN_AGENT, (long)argv[2], (long)(argc > 3 ? argv[3] : ""), 0);
                if (r >= 0) printf("agent spawn: pid %ld\n", r);
                else        printf("AGENT SPAWN DENIED rc=%ld\n", r);
            } else {
                printf("agent: usage: agent list | agent spawn <path> [task]\n");
            }
        } else if (!strcmp(cmd, "action")) {                 /* DDR-888 item 36 */
            if (argc >= 3 && !strcmp(argv[1], "submit")) {
                /* Type is parsed from the argument rather than fixed: a DSL that
                 * hard-coded one action type could not express the 3C set. */
                long type = 0; const char *s = argv[2];
                while (*s >= '0' && *s <= '9') type = type * 10 + (*s++ - '0');
                const char *payload = (argc > 3) ? argv[3] : "";
                long r = nsi(SYS_SUBMIT_ACTION, type, (long)payload, (long)strlen(payload));
                if (r >= 0) printf("action submit: id %ld\n", r);
                else        printf("ACTION SUBMIT DENIED rc=%ld\n", r);
            } else if (argc >= 3 && !strcmp(argv[1], "poll")) {
                long id = 0; const char *s = argv[2];
                while (*s >= '0' && *s <= '9') id = id * 10 + (*s++ - '0');
                long r = nsi(SYS_POLL_RESULT, id, 0, 0);
                printf("action poll %ld -> %ld\n", id, r);
            } else if ((argc >= 3 && !strcmp(argv[1], "show")) ||
                       (argc >= 2 && !strcmp(argv[1], "list"))) {       /* DDR-1254 4.4 */
                static struct { unsigned long id; unsigned type, agent, status, pad;
                                unsigned char data[512]; } a;
                unsigned long want = 0;
                if (argc >= 3)
                    for (const char *s = argv[2]; *s >= '0' && *s <= '9'; s++)
                        want = want * 10 + (unsigned long)(*s - '0');
                int shown = 0;
                a.id = want;
                while (nsi(162 /* SYS_UI */, 3 /* UI_ACTION */, (long)&a, sizeof a) == 0) {
                    if (argc >= 3 && a.id != want)
                        break;
                    unsigned i = 0, n = 512;
                    printf("action %lu: agent %u type %u state %u ", a.id, a.agent, a.type, a.status);
                    if (a.type == 22) {                     /* ACTION_UI_INPUT: window, gen, text */
                        printf("window %u ", (unsigned)a.data[0]);
                        i = 8;
                        n = 40;
                    }
                    if (a.type == 24) {                     /* ACTION_TUNE: knob, value */
                        static const char *const knob[] = { "slice", "writeback", "reclaim" };
                        unsigned q[2];
                        memcpy(q, a.data, sizeof q);
                        printf("%s=%u ", q[0] < 3 ? knob[q[0]] : "?", q[1]);
                        i = n;
                    }
                    while (n > i && !a.data[n - 1]) n--;
                    printf("[");
                    for (; i < n; i++) {
                        if (a.data[i] >= ' ' && a.data[i] <= '~' && a.data[i] != '\\') printf("%c", a.data[i]);
                        else printf("\\x%02x", a.data[i]);
                    }
                    printf("]\n");
                    shown++;
                    if (argc >= 3)
                        break;
                    a.id++;
                }
                if (!shown) printf("action: none\n");
            } else if (argc >= 3 && !strcmp(argv[1], "approve")) {
                long id = 0; const char *s = argv[2];
                while (*s >= '0' && *s <= '9') id = id * 10 + (*s++ - '0');
                long r = nsi(SYS_APPROVE_ACTION, id, 0, 0);
                if (r == 0) printf("action approve: %ld ok\n", id);
                else        printf("ACTION APPROVE DENIED rc=%ld\n", r);
            } else {
                printf("action: usage: action submit <type> [payload] | poll <id> | list | show <id> | approve <id>\n");
            }
        } else if (!strcmp(cmd, "jobs")) {                   /* DDR-881 */
            int any = 0;
            for (int i = 0; i < NJOBS; i++) {
                if (!jobs_tab[i].pid) continue;
                printf("[%d]  Running  %ld  %s\n",
                       jobs_tab[i].id, jobs_tab[i].pid, jobs_tab[i].cmd);
                any = 1;
            }
            if (!any) printf("jobs: none\n");
        } else if (!strcmp(cmd, "wait")) {                   /* DDR-1068 */
            /* Block until every live background job has finished. Bounded by
             * construction: the loop is over a FIXED table (NJOBS) and each
             * SYS_WAIT4 targets a pid the shell itself forked, so there is no
             * unbounded wait here of the DDR-961/994 kind.
             *
             * `reaped` counts jobs THIS call waited on, not jobs that ever ran:
             * jobs_reap() runs at every prompt, so anything already finished is
             * gone from the table before `wait` is typed. DDR-1068 §3 is why
             * that number is NOT the gate's discriminator — a correct `wait`
             * legitimately reports reaped=0 when nothing was still running, the
             * same value a missing `wait` would produce. The gate asserts
             * ORDERING against a job that is still alive (/SLOWTEST.ELF).
             *
             * NOT `bg`, and not by omission: DDR-881 refused it with the reason
             * in this file's own job-control header — no setpgid, no controlling
             * terminal, and no SIGTSTP/SIGCONT in kernel/proc/signal.h, so there
             * is nothing suspended to resume. */
            int reaped = 0;
            for (int i = 0; i < NJOBS; i++) {
                if (!jobs_tab[i].pid)
                    continue;
                int st = 0;
                nsi(SYS_WAIT4, jobs_tab[i].pid, (long)&st, 0);
                last_status = st;
                jobs_tab[i].pid = 0; jobs_tab[i].id = 0; jobs_tab[i].done = 0;
                reaped++;
            }
            printf("PRADYOS_WAIT_OK reaped=%d\n", reaped);
            fflush(stdout);
        } else if (!strcmp(cmd, "fg")) {                     /* DDR-881 */
            struct job *j = (argc >= 2) ? job_by_spec(argv[1]) : 0;
            if (!j) {
                fprintf(stderr, "fg: usage: fg %%<n>  (see `jobs`)\n");
            } else {
                printf("%s\n", j->cmd);
                fflush(stdout);
                int st = 0;
                nsi(SYS_WAIT4, j->pid, (long)&st, 0);   /* blocking: it is fg now */
                last_status = st;
                j->pid = 0; j->id = 0; j->done = 0;
            }
        } else if (!strcmp(cmd, "kill")) {                   /* DDR-755 */
            if (argc < 2) { printf("kill: usage: kill <pid|%%n> [signum]\n"); }
            else {
                /* DDR-881: `%n` resolves through the job table. A shell that
                 * prints %n in `jobs` but only accepts pids is advertising a
                 * handle it does not honour. */
                long pid = 0; const char *s = argv[1];
                int resolved = 1;
                if (*s == '%') {
                    struct job *j = job_by_spec(s);
                    if (!j) {
                        fprintf(stderr, "kill: no such job %s\n", s);
                        resolved = 0;      /* MUST NOT fall through: pid is still
                                            * 0, and kill(0, sig) is a broadcast
                                            * to the process group, not a no-op */
                    } else {
                        pid = j->pid;
                    }
                } else {
                    while (*s >= '0' && *s <= '9') pid = pid * 10 + (*s++ - '0');
                }
                int sig = SIGTERM;
                if (argc >= 3) {
                    sig = 0; const char *t = argv[2];
                    while (*t >= '0' && *t <= '9') sig = sig * 10 + (*t++ - '0');
                }
                if (resolved) {
                    long r = nsi(SYS_KILL, pid, sig, 0);
                    if (r == 0) printf("kill: sent %d to %ld\n", sig, pid);
                    else        printf("kill: pid %ld not found (rc=%ld)\n", pid, r);
                }
            }
        } else if (!strcmp(cmd, "setname")) {                /* DDR-756 */
            if (argc < 2) printf("setname: usage: setname <name>\n");
            else if (nsi(SYS_SETNAME, (long)argv[1], 0, 0) == 0)
                printf("setname: now %s\n", argv[1]);
            else
                printf("setname: failed\n");
        } else if (!strcmp(cmd, "free")) {                   /* DDR-752 */
            struct meminfo mi;
            if (nsi(SYS_MEMINFO, (long)&mi, 0, 0) == 0)
                printf("mem: total=%lluK free=%lluK used=%lluK\n",
                       mi.total_pages * 4ULL, mi.free_pages * 4ULL, mi.used_pages * 4ULL);
            else
                printf("free: unavailable\n");
        } else if (!strcmp(cmd, "source")) {             /* DDR-1087 */
            /* Run a file of commands in THIS shell. Not a scripting language:
             * no variables, no control flow, no `#` comments (§5 records that
             * the last of those is deferred on an untestability, not on
             * effort), no shebang, no arguments. */
            if (argc < 2) {
                fprintf(stderr, "prism: source: need a path\n");
                last_status = 2;
            } else {
                last_status = script_load(argv[1]) == 0 ? 0 : 1;
            }
        } else if (!strcmp(cmd, "exit")) {
            return 0;
        } else {
            fprintf(stderr, "prism: unknown command: %s\n", cmd);
        }
        fflush(stdout);                  /* DDR-778: MUST flush INTO the file before
                                          * restoring fd 1 — musl fully buffers a
                                          * non-tty stdout, so a late flush would
                                          * land on the console instead. */
        if (redir_save >= 0) {
            nsi(SYS_DUP2, redir_save, 1, 0);
            nsi(SYS_CLOSE, redir_save, 0, 0);
        }
        if (redir_save_in >= 0) {        /* DDR-781: restore the real stdin */
            nsi(SYS_DUP2, redir_save_in, 0, 0);
            nsi(SYS_CLOSE, redir_save_in, 0, 0);
        }
        if (redir_save_err >= 0) {       /* DDR-784: restore the real stderr */
            fflush(stderr);              /* flush INTO the file, as for fd 1 above */
            nsi(SYS_DUP2, redir_save_err, 2, 0);
            nsi(SYS_CLOSE, redir_save_err, 0, 0);
        }
        if (pipe_child)                  /* DDR-780: a pipe half never loops —
                                          * output already flushed above. */
            nsi(SYS_EXIT, 0, 0, 0);
    }
}
