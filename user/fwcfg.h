/* DDR-1240 2.6: the fw= lines of /etc/aether/config, for user/aether_daemon.c
 * and for tools/ci/fwcfg_test.c on the build machine. */
#ifndef PRADYOS_FWCFG_H
#define PRADYOS_FWCFG_H

#include <arpa/inet.h>
#include <string.h>
#include "../kernel/fw.h"

struct fw_cfg {
    int lines, bad;
    struct fw_rule r[FW_RULES_MAX];
};

/* The next word of *s in `w`, "" at the end; 0 when it is too long. */
static int fw_word(const char **s, char *w, size_t size) {
    size_t n = 0;
    while (**s == ' ')
        (*s)++;
    for (; **s && **s != ' '; (*s)++) {
        if (n + 1 >= size)
            return 0;
        w[n++] = **s;
    }
    w[n] = 0;
    return 1;
}

/* A number up to `max` at *s, which then points behind it; or -1. */
static long fw_num(const char **s, long max) {
    long v = -1;
    for (; **s >= '0' && **s <= '9'; (*s)++) {
        v = (v < 0 ? 0 : v * 10) + (**s - '0');
        if (v > max)
            return -1;
    }
    return v;
}

/* a.b.c.d or [IPv6], each with an optional /bits. */
static int fw_addr(char *w, struct fw_rule *r) {
    int six = *w == '[';
    char *end = strchr(w, six ? ']' : '/');
    if (!end && six)
        return 0;
    if (!end)
        end = w + strlen(w);
    const char *bits = end + six;
    long n = six ? 128 : 32;
    if (*bits == '/') {
        bits++;
        n = fw_num(&bits, n);
    }
    if (n < 0 || *bits)
        return 0;
    *end = 0;
    if (!six)
        r->addr[10] = r->addr[11] = 0xff;
    r->prefix = (uint8_t)(six ? n : 96 + n);
    return inet_pton(six ? AF_INET6 : AF_INET, w + six, r->addr + (six ? 0 : 12)) == 1;
}

/* "in allow tcp 10.0.0.0/8 8007": 1 when all of it could be read. */
static int fw_line(const char *s, struct fw_rule *r) {
    char w[64];
    memset(r, 0, sizeof *r);
    if (!fw_word(&s, w, sizeof w))
        return 0;
    r->dir = !strcmp(w, "in") ? FW_IN : !strcmp(w, "out") ? FW_OUT : 0;
    if (!fw_word(&s, w, sizeof w))
        return 0;
    r->action = !strcmp(w, "allow") ? FW_ALLOW : !strcmp(w, "drop") ? FW_DROP : 0;
    if (!r->dir || !r->action || !fw_word(&s, w, sizeof w))
        return 0;
    if (!strcmp(w, "ping"))
        r->proto = FW_PING;
    else if (!strcmp(w, "tcp"))
        r->proto = FW_TCP;
    else if (!strcmp(w, "udp"))
        r->proto = FW_UDP;
    else if (strcmp(w, "any"))
        return 0;
    if (!fw_word(&s, w, sizeof w) || (strcmp(w, "any") && !fw_addr(w, r)))
        return 0;
    r->port_hi = 65535;
    if (!fw_word(&s, w, sizeof w))
        return 0;
    if (*w && strcmp(w, "rate")) {
        const char *p = w;
        long lo = fw_num(&p, 65535), hi = lo;
        if (*p == '-') {
            p++;
            hi = fw_num(&p, 65535);
        }
        if (lo < 0 || hi < lo || *p || r->proto == FW_PING)
            return 0;                            /* a ping has no port */
        r->port_lo = (uint16_t)lo;
        r->port_hi = (uint16_t)hi;
        if (!fw_word(&s, w, sizeof w))
            return 0;
    }
    if (*w) {
        const char *p = w;
        if (strcmp(w, "rate") || !fw_word(&s, w, sizeof w))
            return 0;
        long rate = fw_num(&p, FW_RATE_MAX);
        if (rate < (long)FW_RATE_MIN || *p || r->action != FW_ALLOW || r->proto == FW_PING)
            return 0;
        r->rate = (uint32_t)rate;
    }
    return fw_word(&s, w, sizeof w) && !*w;
}

static void fw_cfg_add(struct fw_cfg *c, const char *line) {
    if (c->lines >= FW_RULES_MAX || !fw_line(line, &c->r[c->lines]))
        c->bad = 1;
    else
        c->lines++;
}

/* How many rules to install. One line that cannot be read closes everything. */
static int fw_cfg_rules(struct fw_cfg *c) {
    if (!c->bad)
        return c->lines;
    memset(c->r, 0, 2 * sizeof c->r[0]);
    for (int i = 0; i < 2; i++) {
        c->r[i].dir = i ? FW_OUT : FW_IN;
        c->r[i].action = FW_DROP;
        c->r[i].port_hi = 65535;
    }
    return 2;
}

#endif
