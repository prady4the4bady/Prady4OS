/* user/aether_daemon.c — AETHER daemon, ring 3 (Layer 6, ADR-026 §D11).
 *
 * Spawned by the kernel as init's child and granted CAP_SOVEREIGN. It is the
 * operator's proxy: it owns the global mode and the approve/reject authority, and
 * it spawns agents. In this reference (test-mode) build it auto-spawns one agent
 * to exercise the full pipeline, then becomes a reaper for its children.
 *
 * The NIA IPC command surface (AETHER_SPAWN/STATUS/KILL/MODE) maps 1:1 onto the
 * NSI calls below; a richer console front-end is a later refinement. SFS config
 * (/etc/aether/config) reading is deferred — the reference build defaults to test
 * mode (see docs/build_status.md).
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include "fwcfg.h"

/* NSI numbers — keep in sync with kernel/syscall/syscall.h. */
#define SYS_EXIT        4
#define SYS_YIELD       3
#define SYS_READ        5
#define SYS_OPEN        7
#define SYS_CLOSE       8
#define SYS_WAIT4       16
#define SYS_GET_MODE    29
#define SYS_SET_MODE    30
#define SYS_SPAWN_AGENT 35
#define SYS_SPAWN_TASK 107
#define TASK_FLAG_UI_READ 2u                  /* kernel/aether/aether.h */
#define TASK_FLAG_UI_INPUT 4u
#define TASK_FLAG_SHELL 8u
#define TASK_FLAG_TUNE 16u
#define SYS_NET_ALLOW6  154
#define SYS_FIREWALL    156
#define WNOHANG         1

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}

/* DDR-732/761 — boot policy from /etc/aether/config on the SFS root (DDR-761
 * moved it off the FAT boot volume). key=value lines:
 * mode=sovereign|manual, task=<str>, slot=<0..7>, ui=read or ui=read,input (DDR-1254:
 * the agent may list the windows, and propose to type), shell=yes (it may propose a
 * shell in a sandbox), tune=yes (it may propose tunings), model=, agent=, heal=yes, world=, control= and skills= (DDR-1256,
 * aether_roles.h); unknown keys ignored). Filled
 * with the compiled defaults first, so a missing/garbled file changes nothing —
 * the daemon must never fail to boot over config. Returns 1 iff the file was
 * read and at least one key parsed (the CFG_OK/CFG_DEFAULT distinction). */
struct aether_cfg {
    int mode; long slot; char task[64];
    unsigned may;                             /* DDR-1254: TASK_FLAG_* */
    /* DDR-734: net=<a.b.c.d>:<port> or, DDR-1239 P3, net=[<IPv6>]:<port> egress
     * rules (up to 8, matching the kernel list bound); installed via
     * SYS_NET_ALLOW6 before any agent spawns. An IPv4 address is ::ffff:a.b.c.d. */
    int nnet;
    unsigned char net_addr[8][16];
    unsigned net_port[8];
    struct fw_cfg fw;                         /* DDR-1240: fw= lines */
};

/* Parse "a.b.c.d:port" or "[IPv6]:port" -> 16 bytes + port; 1 on success. */
static int parse_hostport(const char *s, unsigned char addr[16], unsigned *port) {
    char host[INET6_ADDRSTRLEN];
    int six = *s == '[';
    const char *end = strchr(s, six ? ']' : ':');
    size_t n = end ? (size_t)(end - s) - (size_t)six : sizeof host;
    if (n >= sizeof host) return 0;
    memcpy(host, s + six, n);
    host[n] = 0;
    memset(addr, 0, 10);
    addr[10] = addr[11] = 0xff;
    if (inet_pton(six ? AF_INET6 : AF_INET, host, six ? addr : addr + 12) != 1) return 0;
    s = end + six;
    if (*s++ != ':') return 0;
    unsigned p = 0; int d = 0;
    while (*s >= '0' && *s <= '9' && d < 6) { p = p * 10 + (unsigned)(*s++ - '0'); d++; }
    if (!d || *s || p > 65535) return 0;
    *port = p;
    return 1;
}

#include "aether_roles.h"
#include "aether_control.h"

static int cfg_load(struct aether_cfg *c) {
    c->mode = 1;                              /* defaults: sovereign/test/0 */
    c->slot = 0;
    c->may = 0;
    c->task[0] = 't'; c->task[1] = 'e'; c->task[2] = 's'; c->task[3] = 't'; c->task[4] = 0;
    c->nnet = 0;                              /* DDR-734: no rules = deny-all */
    c->fw.lines = c->fw.bad = 0;              /* DDR-1240: none = the kernel's list stays */
    long fd = nsi(SYS_OPEN, (long)"/etc/aether/config", 0, 0);  /* DDR-761: SFS root */
    if (fd < 0)
        return 0;
    static char buf[4097];
    long n = 0, got;
    while (n < 4096 && (got = nsi(SYS_READ, fd, (long)&buf[n], 4096 - n)) > 0)
        n += got;
    nsi(SYS_CLOSE, fd, 0, 0);
    if (n <= 0)
        return 0;
    if (n == 4096)
        c->fw.bad = 1;                        /* perhaps cut: a rule may be missing */
    buf[n] = 0;
    int parsed = 0;
    for (long i = 0; i < n; ) {
        long e = i;                            /* line = [i, e) */
        while (e < n && buf[e] != '\n') e++;
        buf[e] = 0;
        const char *ln = &buf[i];
        if (ln[0] == 'm' && ln[1] == 'o' && ln[2] == 'd' && ln[3] == 'e' && ln[4] == '=') {
            if (ln[5] == 's') { c->mode = 1; parsed = 1; }
            else if (ln[5] == 'm') { c->mode = 0; parsed = 1; }
        } else if (ln[0] == 't' && ln[1] == 'a' && ln[2] == 's' && ln[3] == 'k' && ln[4] == '=') {
            int k = 0;
            while (ln[5 + k] && k < 63) { c->task[k] = ln[5 + k]; k++; }
            if (k > 0) { c->task[k] = 0; parsed = 1; }
        } else if (ln[0] == 's' && ln[1] == 'l' && ln[2] == 'o' && ln[3] == 't' && ln[4] == '=') {
            if (ln[5] >= '0' && ln[5] <= '7' && !ln[6]) { c->slot = ln[5] - '0'; parsed = 1; }
        } else if (ln[0] == 'n' && ln[1] == 'e' && ln[2] == 't' && ln[3] == '=') {
            unsigned p;                        /* DDR-734: net=<address>:<port> */
            if (c->nnet < 8 && parse_hostport(&ln[4], c->net_addr[c->nnet], &p)) {
                c->net_port[c->nnet] = p;
                c->nnet++;
                parsed = 1;
            }
        } else if (!strcmp(ln, "ui=read") || !strcmp(ln, "ui=read,input")) {
            c->may &= ~(TASK_FLAG_UI_READ | TASK_FLAG_UI_INPUT);
            c->may |= TASK_FLAG_UI_READ | (ln[7] ? TASK_FLAG_UI_INPUT : 0);
            parsed = 1;
        } else if (!strcmp(ln, "shell=yes")) {
            c->may |= TASK_FLAG_SHELL;
            parsed = 1;
        } else if (!strcmp(ln, "tune=yes")) {
            c->may |= TASK_FLAG_TUNE;
            parsed = 1;
        } else if (!strncmp(ln, "model=", 6) || !strncmp(ln, "agent=", 6)) {   /* DDR-1256 */
            if (ln[0] == 'm' ? role_model(&buf[i + 6]) : role_job(&buf[i + 6])) parsed = 1;
            else g_role.bad++;
        } else if (!strncmp(ln, "world=", 6)) {
            if (role_world(&ln[6])) parsed = 1;
            else g_role.bad++;
        } else if (!strncmp(ln, "skills=", 7)) {
            if (role_source(&ln[7])) parsed = 1;
            else g_role.bad++;
        } else if (!strncmp(ln, "control=", 8)) {
            if (role_control(&ln[8])) parsed = 1;
            else g_role.bad++;
        } else if (!strcmp(ln, "heal=yes")) {
            g_role.heal = parsed = 1;
        } else if (!strncmp(ln, "fw=", 3)) {
            fw_cfg_add(&c->fw, &ln[3]);
            parsed = 1;
        }
        i = e + 1;
    }
    return parsed;
}

int main(void) {
    long mode = nsi(SYS_GET_MODE, 0, 0, 0);
    printf("PRADYOS_AETHER_DAEMON_OK mode=%s\n", mode ? "sovereign" : "manual");
    fflush(stdout);

    /* DDR-732/761: load the boot policy from /etc/aether/config (falls back to the compiled
     * defaults; the mode is applied AFTER the DDR-701 toggle self-check below so
     * the check's fixed sequence stays deterministic). */
    static struct aether_cfg cfg;
    if (cfg_load(&cfg))
        printf("PRADYOS_AETHER_CFG_OK mode=%s task=%s slot=%ld\n",
               cfg.mode ? "sovereign" : "manual", cfg.task, cfg.slot);
    else
        printf("PRADYOS_AETHER_CFG_DEFAULT\n");
    fflush(stdout);

    /* L7 (DDR-701): Sovereign/Manual toggle binding self-check. As the
     * CAP_SOVEREIGN authority, exercise SYS_SET_MODE both ways and confirm via
     * SYS_GET_MODE, then restore SOVEREIGN so the agent pipeline auto-approves.
     * This proves the toggle's control path end-to-end (the future graphical
     * Super+M toggle is a renderer over exactly this binding). */
    {
        long ok = 1;
        printf("PRADYOS_MODE_%s\n", nsi(SYS_GET_MODE, 0, 0, 0) ? "SOVEREIGN" : "MANUAL");
        ok &= (nsi(SYS_SET_MODE, 0, 0, 0) == 0);                 /* -> MANUAL */
        ok &= (nsi(SYS_GET_MODE, 0, 0, 0) == 0);
        printf("PRADYOS_MODE_%s\n", nsi(SYS_GET_MODE, 0, 0, 0) ? "SOVEREIGN" : "MANUAL");
        ok &= (nsi(SYS_SET_MODE, 1, 0, 0) == 0);                 /* -> SOVEREIGN */
        ok &= (nsi(SYS_GET_MODE, 0, 0, 0) == 1);
        printf("PRADYOS_MODE_%s\n", nsi(SYS_GET_MODE, 0, 0, 0) ? "SOVEREIGN" : "MANUAL");
        printf("PRADYOS_MODE_TOGGLE_%s\n", ok ? "OK" : "FAIL");
        fflush(stdout);
    }

    /* DDR-732: apply the configured mode (the toggle self-check above ended in
     * SOVEREIGN; the config may say otherwise), then spawn the bring-up agent
     * with the configured task into the configured roster slot (DDR-707: slot 0
     * = KRYOS by default). The kernel loads the embedded agent image and marks
     * it CAP_AGENT (+CAP_NET, DDR-731); sovereign mode auto-approves its action,
     * so the default agent completes and prints PRADYOS_AGENT_DONE. */
    /* DDR-1240: the firewall's rules, before any agent too. What is printed is
     * what the kernel holds afterwards. */
    if (cfg.fw.lines || cfg.fw.bad) {
        int bad = cfg.fw.bad;
        if (bad)
            printf("aetherd: a fw= line cannot be read: the firewall drops everything\n");
        long rc = nsi(SYS_FIREWALL, FW_OP_SET, (long)cfg.fw.r, fw_cfg_rules(&cfg.fw));
        long n = nsi(SYS_FIREWALL, FW_OP_GET, (long)cfg.fw.r, FW_RULES_MAX);
        printf("PRADYOS_FW_CFG rc=%ld n=%ld bad=%d last=%d rate=%u\n", rc, n, bad,
               n > 0 ? cfg.fw.r[n - 1].port_lo : -1, n > 1 ? cfg.fw.r[1].rate : 0);
        fflush(stdout);
    }
    /* DDR-734: install the configured egress allowlist BEFORE any agent exists
     * (deny-by-default: with no rules, a CAP_NET agent's connect is -EPERM). */
    {
        int installed = 0;
        for (int i = 0; i < cfg.nnet; i++)
            if (nsi(SYS_NET_ALLOW6, (long)cfg.net_addr[i], (long)cfg.net_port[i], 0) == 0)
                installed++;
        printf("PRADYOS_NET_ALLOW_OK n=%d\n", installed);
        fflush(stdout);
    }
    nsi(SYS_SET_MODE, cfg.mode, 0, 0);
    /* DDR-1254: struct task_budget without limits, only to carry the flags. */
    const struct { unsigned long ticks, bytes; unsigned actions, flags; } b = { 0, 0, 0, cfg.may };
    if (g_role.njob)                          /* DDR-1256: in place of the task= agent */
        roles_begin();
    control_start();                          /* DDR-1256 P8 */
    long apid = g_role.njob ? 0 : cfg.may ? nsi(SYS_SPAWN_TASK, (long)cfg.task, cfg.slot, (long)&b)
                       : nsi(SYS_SPAWN_AGENT, 0, (long)cfg.task, cfg.slot);
    if (apid > 0) {
        printf("aetherd: spawned agent PID=%ld\n", apid);
        fflush(stdout);
    } else if (!g_role.njob) {
        printf("aetherd: spawn_agent failed rc=%ld\n", apid);
        fflush(stdout);
    }

    /* Reaper loop: collect the agent (and any other child) so nothing leaks; the
     * daemon never exits. Yield instead of busy-spinning. */
    for (;;) {
        int st = 0;
        long r = nsi(SYS_WAIT4, -1, (long)&st, WNOHANG);
        if (r > 0 && roles_ended(r, st)) {
            fflush(stdout);
        } else if (r > 0) {
            printf("aetherd: reaped PID=%ld exit=%d\n", r, st);
            fflush(stdout);
        } else {
            world_look();
            control_look();
            nsi(SYS_YIELD, 0, 0, 0);
        }
    }
    return 0;
}
