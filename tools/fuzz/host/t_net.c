/* tools/fuzz/host/t_net.c -- the network stack (DDR-1264 5): lwIP, its port layer and the firewall, with packets and
 * calls as input. The image is a row of packets, ROOM bytes each: length (2), two bytes of settings in the first,
 * then from byte 4 on the frame. Fields that depend on others hold the difference from the right value. */
#include <sys/mman.h>
#include "host.h"
#include "fw_port.h"
#include "../../../kernel/console.h"
static void said(kline *k);
#define kline_emit said
/* The firewall gets a frame in memory of just its length. In the kernel it stands in a buffer of 1,514 bytes, where a
 * look behind a short frame finds an older one's bytes and nobody notices. */
static int fw_exact(const u8 *f, u32 len, int dir) {
    u8 *b = stand_take(len);
    __builtin_memcpy(b, f, len);
    int r = fw_frame(b, len, dir);
    stand_give(b);
    return r;
}
#define fw_frame fw_exact
#include "../../../build/fuzzhost/lwip/src/core/timeouts.c"            /* its list of timers is static */
#include "../../../third_party/lwip-port/lwip_port.c"
#undef kline_emit
#undef fw_frame
#include "lwip/mld6.h"
#include "lwip/priv/tcp_priv.h"

const char t_name[] = "net";
const int  t_ops = 1;
const int  t_blocks = 20;

#define ROOM  1536u
#define FRAME 1514u
#define ME    1u                                           /* the process that makes the calls */

/* --- the same start for every input ---------------------------------------- */
extern u8 __start_netdata[], __stop_netdata[], __start_netbss[], __stop_netbss[];
static u8 *g_saved __attribute__((section("keep")));       /* not in the sections that are put back */

/* Not memcpy: the gaps between variables are forbidden to it. */
static void copy(u8 *to, const u8 *from, size_t n) { __asm__ volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(n) :: "memory"); }
static void same_start(void) {
    size_t d = (size_t)(__stop_netdata - __start_netdata), b = (size_t)(__stop_netbss - __start_netbss);
    if (!g_saved) {
        g_saved = mmap(0, d + b, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        copy(g_saved, __start_netdata, d);
        copy(g_saved + d, __start_netbss, b);
    }
    copy(__start_netdata, g_saved, d);
    copy(__start_netbss, g_saved + d, b);
}

/* --- stand-ins -------------------------------------------------------------- */
volatile uint64_t g_ticks;
static void (*g_rx)(const uint8_t *, uint32_t);
static struct { u32 len; u8 f[FRAME]; } g_sent[16];        /* what the stack sent over IP, the newest at g_nsent - 1 */
static u32 g_nsent;

void virtio_net_mac(uint8_t out[6]) { static const u8 m[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x56 }; memcpy(out, m, 6); }
int  virtio_net_up(void) { return 1; }
int  virtio_net_tx_idle(void) { return 1; }
int  virtio_net_tx_check(void) { return 1; }
int  netbuf_check(void) { return 1; }
void virtio_net_set_rx(void (*cb)(const uint8_t *, uint32_t)) { g_rx = cb; }
int  virtio_net_tx(const void *frame, uint32_t len) {
    const u8 *f = frame;
    if (len < 14 || len > FRAME)
        host_finding("a frame that no network card takes");
    if ((f[12] == 8 && f[13] == 0 && len >= 34) || (f[12] == 0x86 && f[13] == 0xdd && len >= 54)) {
        memcpy(g_sent[g_nsent % 16].f, f, len);
        g_sent[g_nsent++ % 16].len = len;
    }
    return 0;
}
int rng_bytes(void *p, uint32_t n) {
    for (u32 i = 0; i < n; i++)
        ((u8 *)p)[i] = (u8)(0x50 + i);
    return 0;
}
/* DDR-1275: always the same secret, or an input would not do the same thing twice. */
uint64_t aslr_random(void) { return 0x50524144594f5331ull; }
unsigned aslr_source(void) { return ASLR_SRC_RNG; }
struct percpu *percpu_get(uint32_t i) { (void)i; return 0; }
struct tcb *sched_create_blocked(void (*fn)(void *), void *arg, const char *name) { (void)fn; (void)arg; (void)name; return 0; }
int  sched_unblock(struct tcb *t) { (void)t; return 0; }
int snprintf(char *b, size_t n, const char *f, ...);

/* The kernel prints an assertion and goes on. Here it is a finding, with its place. */
static void said(kline *k) {
    char what[120];
    if (k->n > 16 && !strncmp(k->b, "[lwip-assert] ", 14)) {
        snprintf(what, sizeof what, "lwIP: %.*s", (int)(k->n - 16), k->b + 14);
        host_finding(what);
    }
    kline_emit(k);
}

/* --- putting a packet right -------------------------------------------------- */
static u32 g16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
static u32 g32(const u8 *p) { return g16(p) << 16 | g16(p + 2); }
static void add16(u8 *p, u32 v) { v += g16(p); p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void add32(u8 *p, u32 v) { v += g32(p); for (int i = 0; i < 4; i++) p[i] = (u8)(v >> (24 - 8 * i)); }
static u32 sum(const u8 *d, u32 n, u32 s) {
    for (u32 i = 0; i + 1 < n; i += 2)
        s += g16(d + i);
    if (n & 1)
        s += (u32)d[n - 1] << 8;
    while (s >> 16)
        s = (s & 0xffff) + (s >> 16);
    return s;
}
static void seal(u8 *at, const u8 *d, u32 n, u32 s, int zero) {        /* the checksum at `at`, plus what stands there */
    u32 more = g16(at);
    at[0] = at[1] = 0;
    u32 c = ~sum(d, n, s) & 0xffff;
    add16(at, (zero && !c ? 0xffff : c) + more);
}

/* The newest thing the stack sent with this protocol to this port; its IP header in *ip. */
static const u8 *sent_to(int proto, u32 port, u32 *len) {
    for (u32 n = g_nsent; n && n + 16 > g_nsent; n--) {
        const u8 *f = g_sent[(n - 1) % 16].f, *ip = f + 14;
        u32 h = f[12] == 8 ? 20 : 40, all = g_sent[(n - 1) % 16].len - 14;
        if ((f[12] == 8 ? ip[9] : ip[6]) != proto || all < h + 8 || g16(ip + h + 2) != port)
            continue;
        *len = (f[12] == 8 ? g16(ip + 2) : 40 + g16(ip + 4)) - h;      /* short frames are padded */
        return ip + h;
    }
    return 0;
}
static void transport(u8 *h, u32 n, int proto, u32 pseudo) {
    u32 len;
    const u8 *was;
    if (proto == 6 && n >= 20) {
        was = sent_to(6, g16(h), &len);
        if (was) {
            u32 hl = (was[12] >> 4) * 4u;
            if (!g16(h + 2))
                add16(h + 2, g16(was));
            add32(h + 4, g32(was + 8));
            add32(h + 8, g32(was + 4) + len - hl + !!(was[13] & 2) + (was[13] & 1));
        }
        seal(h + 16, h, n, pseudo, 0);
    } else if (proto == 17 && n >= 8) {
        was = sent_to(17, g16(h), &len);
        if (was && !g16(h + 2))
            add16(h + 2, g16(was));
        if (was && g16(h) == 53 && n >= 10 && len >= 10) {
            h[8] ^= was[8];
            h[9] ^= was[9];
        }
        if (was && g16(h) == 67 && n >= 16 && len >= 16)
            for (int i = 12; i < 16; i++)
                h[i] ^= was[i];
        add16(h + 4, n);
        seal(h + 6, h, n, pseudo, 1);
    } else if ((proto == 1 || proto == 58) && n >= 8) {
        int error = proto == 1 ? h[0] == 3 || h[0] == 4 || h[0] == 5 || h[0] == 11 || h[0] == 12 : h[0] >= 1 && h[0] <= 4;
        if (error && g_nsent)                              /* it quotes what the stack sent last */
            for (u32 i = 8, k = (g_nsent - 1) % 16; i < n && i + 6 < g_sent[k].len; i++)
                h[i] ^= g_sent[k].f[i + 6];
        seal(h + 2, h, n, proto == 1 ? 0 : pseudo, 0);
    }
}
static void put_right(u8 *f, u32 len) {
    u8 *ip = f + 14;
    u32 n = len - 14;
    if (f[12] == 8 && f[13] == 0 && n >= 20) {
        u32 h = (ip[0] & 15u) * 4;
        add16(ip + 2, n);
        if (h < 20 || h > n)
            return;
        transport(ip + h, n - h, ip[9], sum(ip + 12, 8, ip[9] + n - h));
        seal(ip + 10, ip, h, 0, 0);
    } else if (f[12] == 0x86 && f[13] == 0xdd && n >= 40) {
        u8 *at = ip + 40, next = ip[6];
        u32 left = n - 40;
        add16(ip + 4, left);
        while ((next == 0 || next == 43 || next == 44 || next == 60) && left >= 8) {
            u32 x = next == 44 ? 8 : 8 * (at[1] + 1u);
            if (x > left)
                return;
            next = at[0];
            at += x;
            left -= x;
        }
        transport(at, left, next, sum(ip + 8, 32, next + left));
    }
}

/* --- what happens ------------------------------------------------------------ */
static u32 rooms(void) { return g_size / ROOM; }
static u32 packet(u32 i, u8 *f) {                          /* packet i of the image, put right; its length */
    u32 at = i % rooms() * ROOM, len;
    host_read(at, 4);
    len = (g_disk[at] | (u32)g_disk[at + 1] << 8) % (ROOM - 3);
    host_read(at, 4 + len);
    memcpy(f, g_disk + at + 4, len);
    if (len >= 14)
        put_right(f, len);
    return len;
}
static void arrive(const u8 *f, u32 len) {                 /* in memory of just its length */
    u8 *b = kmalloc(len ? len : 1);
    if (!b)
        return;
    memcpy(b, f, len);
    g_rx(b, len);
    kfree(b);
}
static void pass(u32 ticks) {
    for (; ticks >= 10; ticks -= 10) {
        g_ticks += 10;
        net_poll_tick();
    }
    g_ticks += ticks;
}
static void pieces(const u8 *f, u32 len, u32 size, u32 how) {
    static u32 id = 77;
    u8 out[FRAME + 8];
    int six = f[12] == 0x86 && f[13] == 0xdd;
    u32 h = 14 + (six ? 40u : 20u), n = len > h ? len - h : 0, count = (n + size - 1) / size;
    if (len < h || (!six && (f[12] != 8 || f[13] || (f[14] & 15) != 5)))
        return;
    id++;
    for (u32 k = 0; k < count && k < 64; k++) {
        u32 i = how & 1 ? count - 1 - k : k, off = i * size, left = n - off, more = left > size, x = more ? size : left;
        if ((how & 2) && i == (how >> 3) % count)
            continue;
        if ((how & 4) && i == (how >> 3) % count && off)   /* over the end of the one before */
            off -= 8;
        memcpy(out, f, h);
        if (six) {
            u8 e[8] = { f[20], 0, (u8)(off >> 8), (u8)(off | more), 0, 0, (u8)(id >> 8), (u8)id };
            out[20] = 44;
            out[18] = (u8)((x + 8) >> 8);
            out[19] = (u8)(x + 8);
            memcpy(out + h, e, 8);
            memcpy(out + h + 8, f + h + i * size, x);
            arrive(out, h + 8 + x);
        } else {
            u8 *ip = out + 14;
            ip[2] = (u8)((x + 20) >> 8);
            ip[3] = (u8)(x + 20);
            ip[4] = (u8)(id >> 8);
            ip[5] = (u8)id;
            ip[6] = (u8)((more ? 0x20 : 0) | off >> 11);
            ip[7] = (u8)(off >> 3);
            ip[10] = ip[11] = 0;
            seal(ip + 10, ip, 20, 0, 0);
            memcpy(out + h, f + h + i * size, x);
            arrive(out, h + x);
        }
    }
}
static u32 connections(void) {
    u32 n = 0;
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
        n++;
    for (struct tcp_pcb *p = tcp_tw_pcbs; p; p = p->next)
        n++;
    return n;
}

/* A piece for one of the connections from our own network, placed by its window: no search finds these places. Full
 * pieces can lie one behind the other from the second byte to the end of the window, and then the first byte comes. */
static void at_window(const u8 *o) {
    static const u8 flags[] = { TCP_ACK, TCP_ACK | TCP_FIN, TCP_ACK | TCP_PSH, TCP_ACK | TCP_RST, TCP_ACK | TCP_SYN, TCP_RST, 0, TCP_ACK };
    u32 skip = o[1] & 15, x = 0;
    struct tcp_pcb *p;
    for (p = tcp_active_pcbs; p; p = p->next)
        if (IP_IS_V4_VAL(p->remote_ip) && (x = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&p->remote_ip)))) >> 8 == 0x0a0002 && !skip--)
            break;
    if (!p)
        return;
    u32 w = p->rcv_wnd, lens[] = { 0, 1, 10, 536, 1000, 1460, w, w + 1 }, n = lens[o[2] & 7];
    u32 at[] = { 0, 1, 10, 1000, w / 2, w - n, w - n + 1, w - 1, w, w + 1, 0u - 1, 0u - 1000, 1461, 2921, 4381, 5841 };
    u8 f[FRAME];
    n = n < 1460 ? n : 1460;
    arrive(f, (u32)build_seg(f, p->remote_port, (u8)x, lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&p->local_ip))), p->local_port,
                             p->rcv_nxt + at[o[2] >> 4], o[1] & 16 ? p->snd_nxt : p->lastack, flags[o[3] & 7], (int)n));
}

static int g_h[8];
static u32 g_gen;
static void call(const u8 *o) {
    static const u32 times[] = { 1, 10, 25, 50, 100, 200, 300, 600, 1000, 3000, 6000, 12000 };
    static const char *const names[] = { "a.example", "www.example.com", "10.0.2.9", "x", "", "2001:db8::1", ".", "a..b",
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.example" };
    static const u32 v4[] = { 0x0a000202, 0x0a000264, 0x08080808, 0x7f000001, 0x0a00020f, 0xffffffff, 0xe0000001 };
    static const u16 ports[] = { 80, 8007, 443, 1, 65535 };
    u8 f[ROOM], *b;
    u32 len;
    int r;
    struct netaddr a = { { 0xfe, 0xc0, [15] = 2 } }, got;
    if (o[0] >= 24) {
        at_window(o);
        return;
    }
    switch (o[0] % 13) {
    case 0: case 1:
        arrive(f, packet(o[1], f));
        break;
    case 2:
        len = packet(o[1], f);
        pieces(f, len, 8 * (1 + o[2] % 64u), o[3]);
        break;
    case 3:
        for (u32 i = 0; i < 1 + o[2] % 64u; i++) {
            len = packet(o[1], f);
            if (len >= 54) {                               /* the next port, and the checksum says so */
                u8 *h = f + 14 + (f[12] == 8 ? 20 : 40);
                add16(h, i);
                u32 c = h[-20 + 9] == 17 ? 6 : 16;
                if (c + 2 <= len - (u32)(h - f) && g16(h + c) > i)
                    add16(h + c, 0u - i);
            }
            arrive(f, len);
        }
        break;
    case 4:
        pass(times[o[1] % 12]);
        break;
    case 5:
        if (o[2] % 9 < 7)
            a = netaddr_v4(v4[o[2] % 9]);
        else if (o[2] % 9 == 7)
            a = (struct netaddr){ { [15] = 1 } };
        if (netaddr_ok(&a) && pfw_may_connect(&a, FW_TCP, ports[o[3] % 5]))
            g_h[o[1] % 8] = psock_connect(&a, ports[o[3] % 5], ME);
        break;
    case 6:
    case 7:
        len = o[2] % 9 == 8 ? 2048 : o[2] * 8u + o[3] % 8u;
        b = kmalloc(len ? len : 1);
        if (!b)
            break;
        memset(b, 'x', len);
        r = o[0] % 13 == 6 ? psock_write(g_h[o[1] % 8], ME, 0, b, (int)len) : psock_read(g_h[o[1] % 8], ME, 0, b, (int)len);
        if (r > (int)len)
            host_finding("it says it moved more than was asked for");
        kfree(b);
        break;
    case 8:
        (void)psock_state(g_h[o[1] % 8], ME, 0);
        (void)psock_close(g_h[o[1] % 8], ME, 0);
        break;
    case 9:
        psock_reap_owner(ME);
        break;
    case 10:
        if (pdns_start(names[o[1] % 9], o[3] & 1 ? 0x0a000203 : pdns_default_server(), o[2] & 1, &got, &g_gen) == 0 && (o[3] & 2))
            pass(100);
        break;
    case 11:
        if (o[1] & 1)
            pdns_abandon(g_gen);
        else
            (void)pdns_poll(g_gen, &got);
        break;
    case 12: {
        struct fw_rule *w = kmalloc(FW_RULES_MAX * sizeof *w);
        u64 n[2];
        len = o[1] % (FW_RULES_MAX + 1u);
        if (!w)
            break;
        host_read((rooms() - 1) * ROOM, 4 + len * sizeof *w);
        memcpy(w, g_disk + (rooms() - 1) * ROOM + 4, len * sizeof *w);
        (void)pfw_replace(w, len);
        if (pfw_copy(w) > FW_RULES_MAX)
            host_finding("more rules than there is room for");
        pfw_drops(n);
        kfree(w);
        break;
    }
    }
}

/* End every connection, take the interfaces away; then only the timers can hold something. */
static void end_all(void) {
    psock_reap_owner(ME);
    pdns_abandon(g_gen);
    while (tcp_active_pcbs)
        tcp_abort(tcp_active_pcbs);
    while (tcp_tw_pcbs)
        tcp_abort(tcp_tw_pcbs);
    while (tcp_bound_pcbs)
        tcp_abort(tcp_bound_pcbs);
    while (tcp_listen_pcbs.pcbs)
        tcp_close(tcp_listen_pcbs.pcbs);
    pass(10);
    dhcp_release_and_stop(&g_netif);
    netif_poll_all();                                      /* the release itself, if the server's address was our own */
    dhcp_cleanup(&g_netif);
    netif_remove(&g_netif);
    if (netif_find("lo0"))
        netif_remove(netif_find("lo0"));
    for (int i = 0; i < 750; i++) {                        /* 75 s: the longest wait for a fragment is 60 */
        u32 n = 0;
        for (struct sys_timeo *t = next_timeout; t; t = t->next)
            n++;
        if (stand_blocks() == n)
            break;
        pass(10);
    }
    while (next_timeout) {
        struct sys_timeo *t = next_timeout;
        next_timeout = t->next;
        memp_free(MEMP_SYS_TIMEOUT, t);
    }
    stand_leaks();
}

void t_run(const struct input *in) {
    u8 f[ROOM];
    if (g_size < 4 * ROOM)
        return;
    same_start();
    host_read(0, 4);
    g_ticks = g_disk[2] ? 429496730u - g_disk[2] * 8u : 1000;          /* lwIP counts ms in 32 bits */
    stand_fail(0);                                         /* there is memory while the machine starts */
    net_start();
    stand_fail(in->fail_alloc);
    if (!g_disk[3]) {                                      /* an address, and the router's hardware address */
        for (u32 i = 0; i < 3; i++) {
            arrive(f, packet(i, f));
            pass(20);
        }
    }
    for (u32 i = 0; i < in->nop && host_call(); i++) {
        call(in->op[i]);
        if (connections() > MEMP_NUM_TCP_PCB)
            host_finding("more connections than MEMP_NUM_TCP_PCB");
        for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
            if (p->rcv_wnd > TCP_WND || p->rcv_ann_wnd > TCP_WND)
                host_finding("a receive window over TCP_WND");
        if (stand_bytes() > (1u << 20))
            host_finding("more than 1 MiB of memory held");
    }
    host_call();
    stand_fail(0);
    end_all();
}
