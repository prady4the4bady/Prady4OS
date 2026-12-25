/* DDR-1240 P1: the firewall. First-party, part of the port layer.
 *
 * It judges whole Ethernet frames: those from the wire before lwIP sees them,
 * those to the wire after lwIP is done with them. What the machine sends to
 * itself never gets here. Nothing in a received frame is trusted, not even that
 * its lengths agree. The caller of every function here holds g_net_lock. */
#include "lwip/opt.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/udp.h"
#include "lwip/netif.h"

#include "fw_port.h"
#include "irq.h"                                 /* g_ticks */
#include "string.h"

/* What is open is written down: ping, and the echo server of the tests. */
static struct fw_rule g_rule[FW_RULES_MAX] = {
    { FW_IN, FW_ALLOW, FW_PING, 0, { 0 }, 0, 65535, 0, 0, 0 },
    { FW_IN, FW_ALLOW, FW_TCP,  0, { 0 }, 8007, 8007, 0, 0, 0 },
};
static uint32_t g_rules = 2;
static uint64_t g_drops[2];                      /* in, out */
static uint32_t g_by;                            /* the rule judge() took; FW_RULES_MAX: none */

/* DDR-1240 P2: a credit for each rule, in bytes x 100, and the frames that wait
 * for it, oldest first. */
#define HZ          100u
#define FRAME_MAX   1514u
#define WAIT_MAX    48u
#define WAIT_RULE   16u
static struct { uint64_t credit, at; uint32_t waiting; } g_shape[FW_RULES_MAX];
static struct { uint16_t len, rule; uint8_t frame[1532]; } g_wait[WAIT_MAX];
static uint8_t g_order[WAIT_MAX];                /* places of g_wait; the first g_waits are taken */
static uint32_t g_waits;

/* What was asked over UDP, so that an answer is known as one. */
#define UDP_ASKED 16
#define UDP_TICKS 3000u                          /* 30 s at 100 Hz */
static struct { struct netaddr to; uint16_t own, port; uint64_t until; } g_asked[UDP_ASKED];

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static int in_prefix(const struct fw_rule *r, const struct netaddr *a) {
    uint32_t bytes = r->prefix / 8, bits = r->prefix % 8;
    if (memcmp(r->addr, a->b, bytes))            /* FW3: 0 && */
        return 0;
    return !bits || !((r->addr[bytes] ^ a->b[bytes]) >> (8 - bits));
}

/* The first rule that fits, or `none`. */
static int judge(int dir, int proto, const struct netaddr *other, uint16_t port, int none) {
    g_by = FW_RULES_MAX;
    for (uint32_t i = 0; i < g_rules; i++) {
        struct fw_rule *r = &g_rule[i];
        if (r->dir != dir || (r->proto != FW_ANY && r->proto != proto) || !in_prefix(r, other))
            continue;
        if (proto != FW_PING && (port < r->port_lo || port > r->port_hi))
            continue;
        r->hits++;
        g_by = i;
        return r->action;
    }
    return none;
}

static struct netaddr from_lwip(const ip_addr_t *ip) {
    if (IP_IS_V4(ip))
        return netaddr_v4(lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(ip))));
    struct netaddr a;
    memcpy(a.b, ip_2_ip6(ip)->addr, sizeof a.b);
    return a;
}

static int same(const ip_addr_t *ip, const struct netaddr *a) {
    struct netaddr b = from_lwip(ip);
    return memcmp(b.b, a->b, sizeof b.b) == 0;
}

/* Is it one of this machine's addresses? One that is still being asked for is
 * not: the answer "it is mine" comes from that very address. */
static int is_own(const struct netaddr *a) {
    if (netaddr_is_v4(a) ? a->b[12] == 127 : netaddr_zero(a, 12) && netaddr_host(a) == 1)
        return 1;
    struct netif *n;
    NETIF_FOREACH(n) {
        if (netaddr_is_v4(a)) {
            if (netaddr_host(a) && lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(n))) == netaddr_host(a))
                return 1;
            continue;
        }
        for (int i = 0; i < LWIP_IPV6_NUM_ADDRESSES; i++)
            if (ip6_addr_isvalid(netif_ip6_addr_state(n, i)) &&
                memcmp(netif_ip6_addr(n, i)->addr, a->b, 16) == 0)
                return 1;
    }
    return 0;
}

/* The TCP stack knows every connection; a second table could only be wrong. */
static int tcp_listens(const struct netaddr *own, uint16_t port) {
    for (struct tcp_pcb_listen *l = tcp_listen_pcbs.listen_pcbs; l; l = l->next)
        if (l->local_port == port &&
            (ip_addr_isany(&l->local_ip)
                 ? IP_IS_ANY_TYPE_VAL(l->local_ip) || (!IP_IS_V6(&l->local_ip)) == netaddr_is_v4(own)
                 : same(&l->local_ip, own)))
            return 1;
    return 0;
}

static int tcp_known(const struct netaddr *own, uint16_t op, const struct netaddr *other, uint16_t p) {
    struct tcp_pcb *lists[2] = { tcp_active_pcbs, tcp_tw_pcbs };
    for (int i = 0; i < 2; i++)
        for (struct tcp_pcb *t = lists[i]; t; t = t->next)
            if (t->local_port == op && t->remote_port == p && same(&t->remote_ip, other) &&
                same(&t->local_ip, own))
                return 1;
    return 0;
}

struct pkt { struct netaddr src, dst; const uint8_t *l4; uint32_t len; int proto; };

/* 1: *k is a whole packet or the first piece of one; 2: a later piece; 3: IPv6
 * group membership behind its options; 0: not to be let through. */
static int parse4(const uint8_t *ip, uint32_t len, struct pkt *k) {
    if (len < 20 || ip[0] >> 4 != 4)
        return 0;
    uint32_t hl = (ip[0] & 15u) * 4, tot = be16(ip + 2);
    if (hl < 20 || tot < hl || tot > len)
        return 0;
    k->src = netaddr_v4((uint32_t)be16(ip + 12) << 16 | be16(ip + 14));
    k->dst = netaddr_v4((uint32_t)be16(ip + 16) << 16 | be16(ip + 18));
    k->proto = ip[9];
    k->l4 = ip + hl;
    k->len = tot - hl;
    return be16(ip + 6) & 0x1fff ? 2 : 1;
}

static int parse6(const uint8_t *ip, uint32_t len, struct pkt *k) {
    if (len < 40 || ip[0] >> 4 != 6 || be16(ip + 4) > len - 40)
        return 0;
    memcpy(k->src.b, ip + 8, 16);
    memcpy(k->dst.b, ip + 24, 16);
    /* On the wire that form would pass for the IPv4 address it means in a rule. */
    if (netaddr_is_v4(&k->src) || netaddr_is_v4(&k->dst))
        return 0;
    k->proto = ip[6];
    k->l4 = ip + 40;
    k->len = be16(ip + 4);
    if (k->proto == 0) {                         /* options, then a group message, or nothing */
        uint32_t o = k->len >= 8 ? (k->l4[1] + 1u) * 8 : 0;
        if (!o || o >= k->len || k->l4[0] != 58)
            return 0;
        uint8_t t = k->l4[o];
        return (t >= 130 && t <= 132) || t == 143 ? 3 : 0;
    }
    if (k->proto == 44) {
        if (k->len < 8)
            return 0;
        uint32_t off = be16(k->l4 + 2) & 0xfff8u;
        k->proto = k->l4[0];
        k->l4 += 8;
        k->len -= 8;
        if (off)
            return 2;
    }
    return 1;
}

static int in_ok(const struct pkt *k) {
    const uint8_t *h = k->l4;
    if (k->proto == (netaddr_is_v4(&k->dst) ? 1 : 58)) {
        if (k->len < 8)
            return 0;
        if (netaddr_is_v4(&k->dst))
            return h[0] == 8 && judge(FW_IN, FW_PING, &k->src, 0, FW_DROP) == FW_ALLOW;
        if (h[0] == 128)
            return judge(FW_IN, FW_PING, &k->src, 0, FW_DROP) == FW_ALLOW;
        /* Too big, group messages, routers and neighbours: lwIP checks them. */
        return h[0] == 2 || (h[0] >= 130 && h[0] <= 137) || h[0] == 143;
    }
    uint32_t need = k->proto == FW_TCP ? 20 : 8;
    if ((k->proto != FW_TCP && k->proto != FW_UDP) || k->len < need)   /* FW8: k->len < 4 */
        return 0;
    uint16_t from = be16(h), to = be16(h + 2);
    if (k->proto == FW_UDP) {
        if (netaddr_is_v4(&k->dst) && from == 67 && to == 68)
            return 1;                            /* DHCP */
        for (int i = 0; i < UDP_ASKED; i++)
            if (g_asked[i].until > g_ticks && g_asked[i].own == to &&
                g_asked[i].port == from &&       /* FW12: these two lines gone */
                memcmp(g_asked[i].to.b, k->src.b, 16) == 0)
                return judge(FW_OUT, FW_UDP, &k->src, from, FW_ALLOW) == FW_ALLOW;
        if (judge(FW_IN, FW_UDP, &k->src, to, FW_DROP) != FW_ALLOW)
            return 0;
        for (struct udp_pcb *u = udp_pcbs; u; u = u->next)
            if (u->local_port == to)
                return 1;
        return 0;
    }
    int first = (h[13] & (TCP_SYN | TCP_ACK | TCP_RST | TCP_FIN)) == TCP_SYN;
    int known = tcp_known(&k->dst, to, &k->src, from);
    if (tcp_listens(&k->dst, to) && (known || first))          /* FW5: known ? 1 : */
        return judge(FW_IN, FW_TCP, &k->src, to, FW_DROP) == FW_ALLOW;   /* FW1: FW_ALLOW */
    if (known)
        return judge(FW_OUT, FW_TCP, &k->src, from, FW_ALLOW) == FW_ALLOW;
    /* Nobody listens: the stack says so with a reset, unless a rule wants silence. */
    return first && judge(FW_IN, FW_TCP, &k->src, to, FW_ALLOW) == FW_ALLOW;     /* FW2: !first || */
}

static int out_ok(const struct pkt *k) {
    if ((k->proto != FW_TCP && k->proto != FW_UDP) || k->len < 8)
        return 1;                                /* pongs, errors, routers and neighbours */
    uint16_t own = be16(k->l4), to = be16(k->l4 + 2);
    if (k->proto == FW_TCP)
        return (tcp_listens(&k->src, own)
                    ? judge(FW_IN, FW_TCP, &k->dst, own, FW_DROP)
                    : judge(FW_OUT, FW_TCP, &k->dst, to, FW_ALLOW)) == FW_ALLOW;
    if (own == 68 && to == 67)
        return 1;                                /* DHCP */
    if (judge(FW_OUT, FW_UDP, &k->dst, to, FW_ALLOW) != FW_ALLOW)
        return 0;
    int at = 0;
    for (int i = 0; i < UDP_ASKED; i++) {
        if (g_asked[i].own == own && g_asked[i].port == to &&
            memcmp(g_asked[i].to.b, k->dst.b, 16) == 0) {
            at = i;
            break;
        }
        if (g_asked[i].until < g_asked[at].until)
            at = i;
    }
    g_asked[at].to = k->dst;
    g_asked[at].own = own;
    g_asked[at].port = to;
    g_asked[at].until = g_ticks + UDP_TICKS;
    return 1;
}

int fw_frame(const uint8_t *f, uint32_t len, int dir) {
    if (len < 14)
        return 0;
    uint16_t type = be16(f + 12);
    if (type != 0x0800 && type != 0x86dd)
        return 1;                                /* ARP; the stack drops what it does not know */
    struct pkt k;
    g_by = FW_RULES_MAX;
    int what = type == 0x0800 ? parse4(f + 14, len - 14, &k) : parse6(f + 14, len - 14, &k);
    int ok = what == 2 || what == 3;             /* a later piece is nothing without the first */
    if (dir == FW_OUT)
        ok = ok || (what == 1 && out_ok(&k));    /* FW6: 1 */
    else if (what && is_own(&k.src))             /* FW9: 0 && */
        ok = 0;
    else if (what == 1)
        ok = in_ok(&k);
    if (!ok)
        g_drops[dir == FW_OUT]++;
    return ok;
}

/* May `len` more bytes go out through rule `i` now? Then they are paid for. */
static int pay(uint32_t i, uint32_t len) {
    if (!g_rule[i].rate)
        return 1;
    uint64_t rate = g_rule[i].rate, most = rate * (HZ / 10) + (uint64_t)FRAME_MAX * HZ;
    uint64_t c = g_shape[i].credit + (g_ticks - g_shape[i].at) * rate;
    g_shape[i].at = g_ticks;
    g_shape[i].credit = c > most ? most : c;     /* SH2: c */
    if (g_shape[i].credit < (uint64_t)len * HZ)
        return 0;
    g_shape[i].credit -= (uint64_t)len * HZ;
    return 1;
}

/* Right after fw_frame() let `f` out. 1: send it now. 0: it waits, or is lost. */
int fw_shape(const uint8_t *f, uint32_t len) {
    uint32_t i = g_by;
    if (i >= g_rules || !g_rule[i].rate || len > FRAME_MAX)      /* SH1: 1 || */
        return 1;
    if (!g_shape[i].waiting && pay(i, len))
        return 1;
    if (g_waits == WAIT_MAX || g_shape[i].waiting == WAIT_RULE) {
        g_drops[1]++;                            /* SH5: only return 1 */
        return 0;
    }
    uint32_t w = g_order[g_waits++];             /* SH3: put in front */
    g_wait[w].len = (uint16_t)len;
    g_wait[w].rule = (uint16_t)i;
    memcpy(g_wait[w].frame, f, len);
    g_shape[i].waiting++;
    return 0;
}

/* Send what may go now. A rule that has to wait does not hold up another. */
void fw_release(int (*send)(const void *, uint32_t)) {
    uint32_t stop = 0, kept = 0, sent = 0;
    uint8_t gone[WAIT_MAX];
    for (uint32_t n = 0; n < g_waits; n++) {
        uint32_t w = g_order[n], i = g_wait[w].rule;
        if ((stop & 1u << i) || !pay(i, g_wait[w].len)) {
            stop |= 1u << i;                     /* SH4: ~0u */
            g_order[kept++] = (uint8_t)w;
            continue;
        }
        send(g_wait[w].frame, g_wait[w].len);
        g_shape[i].waiting--;
        gone[sent++] = (uint8_t)w;
    }
    memcpy(&g_order[kept], gone, sent);
    g_waits = kept;
}

int fw_may_connect(const struct netaddr *to, int proto, uint16_t port) {
    return is_own(to) || judge(FW_OUT, proto, to, port, FW_ALLOW) == FW_ALLOW;   /* FW7: 1 || */
}

int fw_valid(const struct fw_rule *r) {
    return (r->dir == FW_IN || r->dir == FW_OUT) &&
           (r->action == FW_ALLOW || r->action == FW_DROP) &&
           (r->proto == FW_ANY || r->proto == FW_PING || r->proto == FW_TCP || r->proto == FW_UDP) &&
           r->prefix <= 128 && r->port_lo <= r->port_hi && !r->zero &&
           (!r->rate || (r->action == FW_ALLOW && r->proto != FW_PING &&
                         r->rate >= FW_RATE_MIN && r->rate <= FW_RATE_MAX));   /* SH7: no MIN */
}

void fw_replace(const struct fw_rule *r, uint32_t n) {
    memcpy(g_rule, r, n * sizeof *r);
    for (uint32_t i = 0; i < n; i++)
        g_rule[i].hits = 0;
    g_rules = n;
    /* The old rules let the waiting frames out; the new ones have not been asked. */
    g_waits = 0;                                 /* SH6: gone */
    for (uint32_t i = 0; i < WAIT_MAX; i++)
        g_order[i] = (uint8_t)i;
    memset(g_shape, 0, sizeof g_shape);
}

uint32_t fw_copy(struct fw_rule *out) {
    memcpy(out, g_rule, g_rules * sizeof *out);
    return g_rules;
}

void fw_drops(uint64_t out[2]) {
    out[0] = g_drops[0];
    out[1] = g_drops[1];
}
