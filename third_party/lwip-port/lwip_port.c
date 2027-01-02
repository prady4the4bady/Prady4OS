/* third_party/lwip-port/lwip_port.c — PRADYOS lwIP port (NET-B, ADR-025).
 *
 * First-party (-Werror): the kernel-side glue lwIP needs (allocator, rand, diag,
 * timer) plus the virtio-net <-> lwIP netif bridge and net_init/net_poll_tick.
 * Compiled by the kernel build with the lwIP include path; the lwIP core itself
 * is in build/lwip/liblwip.a. */
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "lwip/udp.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h" /* DDR-1271: the list of connections */
#include "lwip/memp.h"
#include "lwip/stats.h"
#include "lwip/timeouts.h"
#include "lwip/ip_addr.h"
#include "lwip/dhcp.h"      /* DDR-1141 */
#include "lwip/dns.h"       /* DDR-1141 */
#include "lwip/ethip6.h"    /* DDR-1239 P2 */
#include "lwip/nd6.h"
#include "netif/ethernet.h"

#if LWIP_VERSION < 0x02020200            /* DDR-1272: 2.2.1 has holes that are known by name */
#error "third_party/lwip is older than the commit this tree names: git submodule update"
#endif

#include "kheap.h"
#include "console.h"
#include "irq.h"          /* g_ticks */
#include "string.h"
#include "pmm.h"          /* proxy-socket RX rings come from the PMM pool */
#include "spinlock.h"     /* DDR-987: the lwIP core lock */
#include "netlist.h"      /* DDR-1239 P3: struct netaddr */
#include "fw_port.h"      /* DDR-1240 */
#include "sched.h"        /* DDR-1239 A1: the ring check runs on another CPU */
#include "percpu.h"
#include "netbuf.h"
#include "crypto/aslr.h"  /* DDR-1275 */
#include "crypto/hkdf.h"

/* DDR-987. lwIP is built NO_SYS=1 / SYS_LIGHTWEIGHT_PROT=0, i.e. with NO internal
 * locking, on the assumption recorded in lwipopts.h that this is a single core.
 * That assumption died with ADR-029..031: socket syscalls run on ANY cpu and
 * net_poll_tick() runs from the TIMER ISR (idt.c), where tcp_tmr / tcp_input --
 * and tcp_abort from psock_close -- all FREE segs and pcbs. The local `cli` this
 * file used guards only the current cpu, so a syscall on cpu A walked
 * pcb->unsent inside tcp_output while cpu B freed it: a use-after-free that
 * surfaced as a ring-0 #GP with RAX = 0xDDDDDDDDDDDDDDDD (kheap POISON_FREE)
 * at tcp_output, reached from sys_sock_connect.
 *
 * A SPINLOCK, not a sleeping mutex: one holder is an ISR, where sleeping is
 * illegal. Safe because no region below yields, and every one already ran with
 * interrupts off. Lock order is net -> heap (lwIP allocates via kmalloc, which
 * takes g_heap_lock); kheap never calls the net stack, so there is no cycle. */
static spinlock_t g_net_lock = SPINLOCK_INIT;
#include "virtio_net.h"
#include "rng.h"          /* DDR-1239 P2: the interface part of the address */
#include "pradyos_net.h"

/* ---- lwIP platform shims (declared in lwipopts.h / arch/cc.h) -------------- */
static int g_mem_refuse;                  /* net_limit_test: the heap has nothing (DDR-1271) */
void *pradyos_lwip_malloc(unsigned long size) {
    return g_mem_refuse ? 0 : kmalloc((size_t)size);
}
void  pradyos_lwip_free(void *p)                         { kfree(p); }
void *pradyos_lwip_calloc(unsigned long n, unsigned long size) {
    size_t total = (size_t)n * (size_t)size;
    void *p = pradyos_lwip_malloc(total);
    if (p) memset(p, 0, total);
    return p;
}
/* A few lwIP paths call the libc names directly (not via mem_clib_*); route them
 * to the kernel allocator too (matches the third_party/lwip-port/stdlib.h shim). */
void *malloc(size_t size)            { return pradyos_lwip_malloc(size); }
void  free(void *p)                  { kfree(p); }
void *calloc(size_t n, size_t size)  { return pradyos_lwip_calloc(n, size); }

unsigned int sys_now(void);
/* DDR-1275: numbers that nobody outside can guess. All three uses are HMACs over a secret made at
 * this start; the first byte of the text says which use it is. Lock held, or no stack yet. */
enum { NUM_RAND = 1, NUM_ISN, NUM_TEST };
static uint8_t  g_num_secret[32];
static uint32_t g_num_out[8];
static uint64_t g_num_blocks;             /* g_num_out was made from this count */
static unsigned g_num_left;               /* values of g_num_out not given yet */

static void num_init(void) {
    uint64_t s[8];
    for (unsigned i = 0; i < 8; i++)
        s[i] = aslr_random();
    sha256(s, sizeof s, g_num_secret);
    memset(s, 0, sizeof s);
}

static void num_block(uint8_t use, const void *text, uint32_t n, uint32_t out[8]) {
    uint8_t m[40];
    m[0] = use;
    memcpy(m + 1, text, n);                /* n is at most 36 */
    hmac_sha256(g_num_secret, sizeof g_num_secret, m, n + 1, (uint8_t *)out);
}

unsigned int pradyos_lwip_rand(void) {
    if (!g_num_left) {
        g_num_blocks++;
        num_block(NUM_RAND, &g_num_blocks, sizeof g_num_blocks, g_num_out);
        g_num_left = 8;
    }
    return g_num_out[--g_num_left];
}

/* An address as 16 bytes, one of IPv4 as ::ffff:a.b.c.d. ip_addr_t itself has gaps and a zone. */
static void num_addr(uint8_t m[16], const ip_addr_t *a) {
    memset(m, 0, 16);
    if (IP_IS_V6(a)) {
        memcpy(m, ip_2_ip6(a)->addr, 16);
        return;
    }
    m[10] = m[11] = 0xff;
    memcpy(m + 12, &ip_2_ip4(a)->addr, 4);
}

/* The start number of a connection, RFC 6528. */
unsigned int pradyos_lwip_isn(const void *local, unsigned short lport,
                              const void *remote, unsigned short rport) {
    uint8_t m[36];
    uint32_t h[8];
    num_addr(m, local);
    num_addr(m + 16, remote);
    memcpy(m + 32, &lport, 2);
    memcpy(m + 34, &rport, 2);
    num_block(NUM_ISN, m, sizeof m, h);
    return h[0] + sys_now() * 250u;        /* the clock of RFC 6528: 4 us a step */
}

void pradyos_lwip_diag(const char *fmt, ...) { (void)fmt; }   /* LWIP_DEBUG=0: no-op */
static uint32_t g_asserts;                /* how many failed since the start */
static int g_assert_quiet;                /* net_hole_test makes one fail on purpose */
void pradyos_lwip_assert(const char *file, int line) {
    g_asserts++;
    if (g_assert_quiet)
        return;
    kline l;
    kline_init(&l);
    kline_s(&l, "[lwip-assert] ");
    kline_s(&l, file);
    kline_c(&l, ':');
    kline_d(&l, (uint32_t)line);
    kline_s(&l, "\r\n");
    kline_emit(&l);
    /* Do NOT halt the kernel on a stack assert — log and continue; the network
     * path is non-critical and must never DoS the system. */
}

/* sys_now(): lwIP timer base in milliseconds (PIT @100 Hz -> 10 ms/tick). */
static unsigned int g_now_add;            /* net_limit_test puts the clock forward (DDR-1271) */
unsigned int sys_now(void) { return (unsigned int)(g_ticks * 10u) + g_now_add; }

/* DDR-1276: at most ten ICMP error answers in a second, wherever that second begins. Lock held. */
#define ICMP_PER_S 10u
static uint32_t g_icmp_lines;             /* how often the console was told */
int pradyos_icmp_may_answer(void) {
    static uint32_t at[ICMP_PER_S], told;
    static uint64_t n;                    /* answers so far; at[n % 10] is the oldest of the last ten */
    uint32_t now = sys_now(), *o = &at[n % ICMP_PER_S];
    if (n >= ICMP_PER_S && now - *o < 1000) {
        if (!g_icmp_lines || now - told >= 60000) {
            told = now;
            g_icmp_lines++;
            kputs("ICMP_RATELIMITED\r\n");
        }
        return 0;
    }
    *o = now;
    n++;
    return 1;
}

int atoi(const char *s) {
    int n = 0, neg = 0;
    while (*s == ' ') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') n = n * 10 + (*s++ - '0');
    return neg ? -n : n;
}

/* ---- virtio-net <-> lwIP netif bridge (ADR-025 §D7) ----------------------- */
static struct netif g_netif;

/* lwIP -> wire: flatten the pbuf chain and hand it to the driver TX. */
static err_t pradyos_linkoutput(struct netif *netif, struct pbuf *p) {
    (void)netif;
    static uint8_t frame[1600];
    if (p->tot_len > sizeof frame)
        return ERR_BUF;
    pbuf_copy_partial(p, frame, p->tot_len, 0);
    if (!fw_frame(frame, p->tot_len, FW_OUT))
        return ERR_OK;                           /* DDR-1240: as if the wire had lost it */
    if (!fw_shape(frame, p->tot_len))
        return ERR_OK;                           /* it goes out later */
    return virtio_net_tx(frame, p->tot_len) == 0 ? ERR_OK : ERR_IF;
}

/* netif init callback: fill in MAC/MTU/flags + output hooks. */
static err_t pradyos_netif_init(struct netif *netif) {
    netif->name[0] = 'e';
    netif->name[1] = 'n';
    netif->mtu = 1500;
    netif->hwaddr_len = 6;
    virtio_net_mac(netif->hwaddr);
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP |
                   NETIF_FLAG_MLD6;
    netif->output = etharp_output;
    netif->output_ip6 = ethip6_output;           /* DDR-1239 P2 */
    netif->linkoutput = pradyos_linkoutput;
    return ERR_OK;
}

/* wire -> lwIP: called from the virtio-net IRQ with one Ethernet frame. Copies
 * it into a pooled pbuf and injects it; never reads past `len` (ADR-025 §D6). */
/* DDR-987 sec.2 (found in review of the first cut). virtio-net's completion
 * handler is registered on MSI-X vector 54 and calls this callback straight from
 * the ISR -- pbuf_alloc / netif.input -> ethernet_input -> ip_input -> tcp_input
 * is lwIP CORE. The first cut of DDR-987 locked the timer ISR and missed this
 * one, leaving the very race it set out to close: an RX interrupt on cpu B
 * entering tcp_input while cpu A held g_net_lock in tcp_output.
 *
 * The lock goes in a WRAPPER, not in pradyos_netif_rx itself, because
 * net_fuzz_test() calls the raw function from inside net_init()'s locked region
 * and g_net_lock is not recursive -- wrapping the callee would self-deadlock at
 * boot. ISR callers get the wrapper; already-locked callers keep the raw one. */
static void pradyos_netif_rx(const uint8_t *frame, uint32_t len);

/* ---- DDR-988: deferred lwIP work, drained by whoever RELEASES g_net_lock ----
 *
 * DDR-987 sec.11 stopped the timer ISR blocking on g_net_lock, but justified the
 * dropped tick with "the holder is inside lwIP, so the timer work is being
 * done". That is false: of this lock's holders only net_pump_locked and
 * net_timeouts_locked call sys_check_timeouts(). psock_read (which drains up to
 * 2048 bytes), psock_write, psock_close and the RX path all hold it without
 * running any timer, so a tick skipped behind one of them was lost outright --
 * with one attempt per event and no retry, that starves TCP retransmit and
 * delayed-ACK for as long as holders keep arriving. sec.11 also LEFT the
 * blocking acquire in the RX ISR, which is the same freeze mechanism on the
 * busier path: net_complete() calls it up to 64 times per IRQ, and its critical
 * section is the whole lwIP receive path, not the bounded pbuf_alloc sec.11
 * claimed.
 *
 * So: neither ISR ever blocks, and deferred work is serviced on the RELEASE
 * path instead of by a future trylock that may never win. Every acquire is
 * followed by a release in bounded time (no holder yields or sleeps, and sec.8
 * removed the two multi-hundred-round loops), so pending work is always drained
 * within one holder's critical section -- or, if the lock was free, by
 * net_poll_tick itself. */
#define NET_RXQ_N        16u
#define NET_RXQ_FRAME    1514u          /* max Ethernet payload lwIP will accept */
#define NET_DRAIN_ROUNDS 2

struct net_rxq_ent { uint16_t len; uint8_t data[NET_RXQ_FRAME]; };

static spinlock_t g_net_rxq_lock = SPINLOCK_INIT;   /* order: net -> rxq -> heap */
static struct net_rxq_ent g_net_rxq[NET_RXQ_N];
static uint32_t g_net_rxq_head, g_net_rxq_tail;
static volatile int g_net_ready;   /* set once lwIP is initialised (PIT may fire earlier) */
static uint8_t  g_net_rx_stage[NET_RXQ_FRAME];      /* drainer holds g_net_lock */
static uint32_t g_net_timer_pending;

/* DDR-988 sec.5. Counters are read by the [hb] heartbeat in idt.c. Atomic
 * because they are bumped from ISRs on several cpus at once and `cli` serializes
 * only the local one -- the plain ++ sec.11 used could lose increments. */
uint64_t g_net_tick_skipped;    /* timer events deferred instead of polled  */
uint64_t g_net_rx_deferred;     /* frames queued instead of injected inline */
uint64_t g_net_rx_dropped;      /* frames LOST: ring full or rxq contended  */
#define NET_CNT_INC(c) __atomic_add_fetch(&(c), 1, __ATOMIC_RELAXED)

/* ISR side: copy the frame out (virtio re-arms the buffer the moment we return)
 * and leave. Takes only g_net_rxq_lock, and only with trylock, so an RX
 * interrupt can never spin with interrupts off. A frame lost to a full ring or
 * to two cpus in RX at once is a real loss and is counted; TCP retransmits.
 * A blocked ISR, by contrast, freezes a cpu -- that is the trade, made
 * explicitly this time. */
static void net_rxq_push(const uint8_t *frame, uint32_t len) {
    if (len < 14u || len > NET_RXQ_FRAME)
        return;                                  /* not a plausible Ethernet frame */
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    if (spin_trylock(&g_net_rxq_lock)) {
        uint32_t next = (g_net_rxq_head + 1u) % NET_RXQ_N;
        if (next == g_net_rxq_tail) {            /* ring full */
            spin_unlock(&g_net_rxq_lock);
            NET_CNT_INC(g_net_rx_dropped);
        } else {
            g_net_rxq[g_net_rxq_head].len = (uint16_t)len;
            memcpy(g_net_rxq[g_net_rxq_head].data, frame, (size_t)len);
            g_net_rxq_head = next;
            spin_unlock(&g_net_rxq_lock);
            NET_CNT_INC(g_net_rx_deferred);
        }
    } else {
        NET_CNT_INC(g_net_rx_dropped);
    }
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");
}

/* Drain side: caller holds g_net_lock, so g_net_rx_stage is exclusive. Trylock
 * here too -- the drainer may itself be net_poll_tick in the timer ISR. Losing a
 * round to contention costs nothing: the next release drains unconditionally. */
static int net_rxq_pop(uint16_t *len_out) {
    uint64_t fl;
    int got = 0;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    if (spin_trylock(&g_net_rxq_lock)) {
        if (g_net_rxq_tail != g_net_rxq_head) {
            uint16_t n = g_net_rxq[g_net_rxq_tail].len;
            memcpy(g_net_rx_stage, g_net_rxq[g_net_rxq_tail].data, (size_t)n);
            g_net_rxq_tail = (g_net_rxq_tail + 1u) % NET_RXQ_N;
            *len_out = n;
            got = 1;
        }
        spin_unlock(&g_net_rxq_lock);
    }
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");
    return got;
}

/* Run whatever was deferred. MUST be called with g_net_lock held: everything it
 * touches is lwIP core. Bounded by NET_RXQ_N frames per round and
 * NET_DRAIN_ROUNDS rounds -- RX work originates at the NIC, not inside lwIP, so
 * a drain cannot feed itself; the round cap is belt-and-braces, not load-bearing. */
static void net_drain_locked(void) {
    for (int round = 0; round < NET_DRAIN_ROUNDS; round++) {
        int did = 0;
        for (uint32_t i = 0; i < NET_RXQ_N; i++) {
            uint16_t n = 0;
            if (!net_rxq_pop(&n))
                break;
            if (fw_frame(g_net_rx_stage, n, FW_IN))      /* DDR-1240 */
                pradyos_netif_rx(g_net_rx_stage, n);
            did = 1;
        }
        /* Exchange, not test-and-clear: a set racing with this drain must not be
         * swallowed -- it either lands before the exchange (serviced now) or
         * after it (serviced by the next release). */
        if (__atomic_exchange_n(&g_net_timer_pending, 0u, __ATOMIC_ACQ_REL)) {
            sys_check_timeouts();
            netif_poll_all();
            did = 1;
        }
        if (!did)
            break;
    }
    fw_release(virtio_net_tx);                   /* DDR-1240 P2 */
}

/* DDR-1239 A2: empty the queue of received frames if nobody is in lwIP. Called
 * with interrupts off, from the network interrupt and after a release. It never
 * waits for the lock: whoever holds it looks at the queue again after releasing it
 * (D2), so a frame that comes in the meantime is not left for the tick. The fence
 * keeps that look behind the release. */
#define NET_KICK_ROUNDS 4
static void net_rx_kick(void) {
    for (int round = 0; round < NET_KICK_ROUNDS; round++) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_net_rxq_head, __ATOMIC_RELAXED) ==
                __atomic_load_n(&g_net_rxq_tail, __ATOMIC_RELAXED) ||
            !spin_trylock(&g_net_lock))
            return;
        net_drain_locked();
        spin_unlock(&g_net_lock);
    }
}

/* The only correct way to release g_net_lock: drain, THEN unlock, then look again. */
static void net_unlock(uint64_t fl) {
    net_drain_locked();
    spin_unlock(&g_net_lock);
    net_rx_kick();
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");
}

/* DDR-988 sec.9: synchronous injection, for kernel self-tests that are NOT
 * interrupts. net_fuzz_test() used the ISR wrapper; once that wrapper became a
 * 16-slot enqueue, 613 of its 768 frames were dropped on the floor and never
 * reached lwIP -- smoke-net-fuzz still passed while testing almost nothing.
 * A self-test has a thread and can afford to wait, so it takes the lock and
 * calls the raw injector. Per sec.8 the lock is taken PER FRAME, never held
 * across the loop. */
static void net_inject_locked(const uint8_t *frame, uint32_t len) {
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    pradyos_netif_rx(frame, len);
    net_unlock(fl);
}

/* DDR-987 sec.8: one pump iteration under the lock, RELEASED between iterations.
 * net_init() used to hold g_net_lock across net_loopback_tcp_test()'s 200-round
 * loop and net_fuzz_test()'s 256-round loop. Under TCG that is hundreds of ms,
 * and every OTHER cpu's timer ISR spins on the lock with interrupts off for the
 * whole time -- so its per-cpu tick counter freezes and virtio-blk's tick-bounded
 * completion wait expires. That is a regression this lock introduced, not a
 * pre-existing one: the old `cli` never blocked another cpu. */
static void net_pump_locked(void) {
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    netif_poll_all();
    sys_check_timeouts();
    net_unlock(fl);
}

static void net_timeouts_locked(void) {
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    sys_check_timeouts();
    net_unlock(fl);
}

/* DDR-988 sec.3: the RX interrupt never WAITS for lwIP. It queues the frame. Then,
 * since DDR-1239 A2, it empties the queue itself if the lock is free; if not, the
 * holder does. */
static void pradyos_netif_rx_isr(const uint8_t *frame, uint32_t len) {
    net_rxq_push(frame, len);
    if (g_net_ready)
        net_rx_kick();                           /* DDR-1239 A2 */
}

static void pradyos_netif_rx(const uint8_t *frame, uint32_t len) {
    if (len < 14 || len > 1514)
        return;                                  /* not a plausible Ethernet frame */
    /* DDR-1262 3.7: lwIP looks at the first fields of a header before it checks that the frame is
     * long enough to have one. Eight zero bytes stand behind the frame, not an older one's. */
    static const uint8_t zero[8];
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(len + sizeof zero), PBUF_POOL);
    if (!p)
        return;                                  /* out of pbufs: drop */
    if (pbuf_take(p, frame, (u16_t)len) != ERR_OK ||
        pbuf_take_at(p, zero, sizeof zero, (u16_t)len) != ERR_OK) {
        pbuf_free(p);
        return;
    }
    pbuf_realloc(p, (u16_t)len);
    if (g_netif.input(p, &g_netif) != ERR_OK)    /* = netif_input -> ethernet_input */
        pbuf_free(p);
}

/* ---- loopback UDP echo gate (smoke-net-lo, ADR-025 §D10) ------------------ */
static void lo_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                    const ip_addr_t *addr, u16_t port) {
    (void)arg; (void)pcb; (void)addr; (void)port;
    kputs("PRADYOS_NET_LO_OK\r\n");
    pbuf_free(p);
}

static void net_loopback_test(void) {
    /* DDR-987 sec.8: net_init() no longer holds the lock across this test, so
     * each lwIP burst takes it here. Setup and send are bounded; the pump is
     * separate so the lock is never held across a poll loop. */
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    struct udp_pcb *rx = udp_new();
    if (!rx) { net_unlock(fl); return; }
    udp_bind(rx, IP_ADDR_ANY, 7);
    udp_recv(rx, lo_recv, NULL);

    struct udp_pcb *tx = udp_new();
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, 4, PBUF_RAM);
    int sent = 0;
    if (tx && p) {
        memcpy(p->payload, "ping", 4);
        ip_addr_t lo;
        IP_ADDR4(&lo, 127, 0, 0, 1);
        udp_sendto(tx, p, &lo, 7);
        sent = 1;
    }
    net_unlock(fl);
    if (sent)
        net_pump_locked();                       /* DDR-987 sec.8: deliver the queued loopback pbuf */
    fl = spin_lock_irqsave(&g_net_lock);
    if (p) pbuf_free(p);
    if (tx) udp_remove(tx);
    net_unlock(fl);
    /* rx pcb stays bound so later loopback traffic still echoes. */
}

/* ---- TCP echo server on 0.0.0.0:8007 (smoke-net, ADR-025 §D10) ------------ */
static err_t tcp_echo_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    (void)arg;
    if (p == NULL) {                              /* peer closed */
        tcp_close(tpcb);
        return ERR_OK;
    }
    if (err != ERR_OK) {
        pbuf_free(p);
        return err;
    }
    kputs("PRADYOS_NET_TCP_OK\r\n");              /* data made it through the real netif */
    tcp_recved(tpcb, p->tot_len);
    for (struct pbuf *q = p; q != NULL; q = q->next)
        tcp_write(tpcb, q->payload, q->len, TCP_WRITE_FLAG_COPY);   /* echo */
    tcp_output(tpcb);
    pbuf_free(p);
    return ERR_OK;
}

static err_t tcp_echo_accept(void *arg, struct tcp_pcb *newpcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || newpcb == NULL)
        return ERR_VAL;
    kputs("PRADYOS_NET_TCP_READY\r\n");
    tcp_recv(newpcb, tcp_echo_recv);
    return ERR_OK;
}

/* DDR-1239 P2: IPv4 on every address as before, and IPv6 on ::1 only. With
 * IP_ANY_TYPE one listener would take both, and turning IPv6 on would open the
 * port to the network over it. */
static const ip_addr_t g_lo6 = IPADDR6_INIT_HOST(0, 0, 0, 1);

static void tcp_echo_listen(const ip_addr_t *at) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IP_GET_TYPE(at));
    if (!pcb) return;
    if (tcp_bind(pcb, at, 8007) != ERR_OK) { tcp_close(pcb); return; }
    struct tcp_pcb *lpcb = tcp_listen(pcb);       /* listen() frees the old pcb on success */
    if (!lpcb) { tcp_close(pcb); return; }
    /* DDR-1271: its connections inherit this, so an outgoing one can push them out. */
    tcp_setprio(lpcb, TCP_PRIO_MIN);
    tcp_accept(lpcb, tcp_echo_accept);
}

static void tcp_echo_init(void) {
    tcp_echo_listen(IP4_ADDR_ANY);
    tcp_echo_listen(&g_lo6);
}

/* ---- loopback TCP echo client gate (smoke-net-tcp-lo, DDR-753) ------------
 * Drives the TCP CLIENT path end-to-end over 127.0.0.1: connect (3-way
 * handshake) -> write "ping" -> the :8007 echo server echoes -> verify. All
 * delivery is synchronous via netif_poll_all (loopback), so a bounded pump loop
 * converges without timers; the cap guarantees no hang. */
static volatile int g_tcp_lo_echoed;

static err_t tcp_lo_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    if (p == NULL) { tcp_close(pcb); return ERR_OK; }
    if (err == ERR_OK) {
        char b[8];
        u16_t n = pbuf_copy_partial(p, b, sizeof b, 0);
        if (n >= 4 && b[0] == 'p' && b[1] == 'i' && b[2] == 'n' && b[3] == 'g')
            g_tcp_lo_echoed = 1;
        tcp_recved(pcb, p->tot_len);
    }
    pbuf_free(p);
    return ERR_OK;
}

static err_t tcp_lo_connected(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    if (err != ERR_OK) return err;
    tcp_write(pcb, "ping", 4, TCP_WRITE_FLAG_COPY);
    tcp_output(pcb);
    return ERR_OK;
}

static void net_loopback_tcp_test(const ip_addr_t *lo, const char *ok, const char *bad) {
    /* DDR-987 sec.8: bounded setup under the lock; the 200-round pump below runs
     * OUTSIDE it, one locked burst per iteration. Holding across the whole loop
     * froze every other cpu's timer ISR on this lock. */
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    g_tcp_lo_echoed = 0;
    struct tcp_pcb *pcb = tcp_new_ip_type(IP_GET_TYPE(lo));
    if (!pcb) { net_unlock(fl); return; }
    tcp_recv(pcb, tcp_lo_recv);
    if (tcp_connect(pcb, lo, 8007, tcp_lo_connected) != ERR_OK) {
        tcp_close(pcb);
        net_unlock(fl);
        return;
    }
    net_unlock(fl);
    for (int i = 0; i < 200 && !g_tcp_lo_echoed; i++) {
        net_pump_locked();                       /* DDR-987 sec.8: short burst, not a long hold */
    }
    kputs(g_tcp_lo_echoed ? ok : bad);
    /* pcb stays resident (one bounded PCB), like the UDP rx pcb. */
}

/* ---- fuzz / hardening self-test (smoke-net-fuzz, ADR-025 §D6/§D10) --------
 * SLIRP can't inject raw L2 frames, so we exercise the receive path in-kernel:
 * synthesise malformed/truncated frames and a bounded SYN flood and feed them
 * straight into the netif input. The pass criterion is survival — no panic, no
 * unbounded allocation — proving length-before-field validation (ADR-025 §D6)
 * and the bounded TCP PCB pool hold under hostile input. Runs once with IRQs
 * masked (same context as RX), so lwIP is never re-entered concurrently. */
static uint16_t csum16(const uint8_t *d, int len, uint32_t seed) {
    uint32_t s = seed;
    for (int i = 0; i + 1 < len; i += 2) s += (uint32_t)(d[i] << 8) | d[i + 1];
    if (len & 1) s += (uint32_t)d[len - 1] << 8;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~s;
}

/* Build an Ethernet+IPv4+TCP segment with `data` bytes to OUR
 * leased address (DDR-1141 sec.2.2) from a varying source. It hardcoded 10.0.2.15; on any other lease every segment
 * died at the IP layer before TCP parsing and the flood quietly tested less. */
static int build_seg(uint8_t *f, uint16_t sport, uint8_t srclast, uint32_t dst, uint16_t dport,
                     uint32_t seq, uint32_t ack, uint8_t flags, int data) {
    uint8_t mac[6];
    virtio_net_mac(mac);
    /* Ethernet */
    memcpy(f, mac, 6);                       /* dst = us (unicast) */
    f[6] = 0x52; f[7] = 0x55; f[8] = 0x0a; f[9] = 0x00; f[10] = 0x02; f[11] = 0x02;
    f[12] = 0x08; f[13] = 0x00;              /* IPv4 */
    uint8_t *ip = f + 14;
    ip[0] = 0x45; ip[1] = 0x00; ip[2] = (uint8_t)((40 + data) >> 8); ip[3] = (uint8_t)(40 + data); /* ver/ihl, tos, total len */
    ip[4] = sport; ip[5] = 0x13; ip[6] = 0x00; ip[7] = 0x00;/* id, flags/frag */
    ip[8] = 64; ip[9] = 6; ip[10] = 0; ip[11] = 0;          /* ttl, proto=TCP, csum */
    ip[12] = 10; ip[13] = 0; ip[14] = 2; ip[15] = srclast;  /* src 10.0.2.x */
    ip[16] = (uint8_t)(dst >> 24); ip[17] = (uint8_t)(dst >> 16);   /* dst = lease */
    ip[18] = (uint8_t)(dst >> 8);  ip[19] = (uint8_t)dst;
    uint16_t ic = csum16(ip, 20, 0); ip[10] = ic >> 8; ip[11] = ic & 0xff;
    uint8_t *tcp = ip + 20;
    tcp[0] = sport >> 8; tcp[1] = sport & 0xff;             /* sport */
    tcp[2] = dport >> 8; tcp[3] = dport & 0xff;
    for (int i = 0; i < 4; i++) {
        tcp[4 + i] = (uint8_t)(seq >> (24 - 8 * i));
        tcp[8 + i] = (uint8_t)(ack >> (24 - 8 * i));
    }
    tcp[12] = 0x50; tcp[13] = flags;                        /* dataoff=5 */
    tcp[14] = 0xfa; tcp[15] = 0xf0;                         /* window */
    tcp[16] = tcp[17] = 0; tcp[18] = tcp[19] = 0;           /* csum, urg */
    /* TCP checksum over pseudo-header (src,dst,proto,len) + segment. */
    uint32_t pseudo = (10u << 8 | 0) + (2u << 8 | srclast)
                    + (dst >> 16) + (dst & 0xffffu)
                    + 6u + 20u + (uint32_t)data;
    memset(tcp + 20, 'x', (size_t)data);
    uint16_t tc = csum16(tcp, 20 + data, pseudo); tcp[16] = tc >> 8; tcp[17] = tc & 0xff;
    return 54 + data;
}

static void net_fuzz_test(void) {
    static uint8_t f[1600];
    /* 1) Malformed/truncated frames of varying length and content: lengths span
     *    the RX bounds (the <14 and >1514 guards) and the IP/TCP header edges. */
    for (int i = 0; i < 512; i++) {
        unsigned r = pradyos_lwip_rand();
        uint32_t len = r % 1600;                 /* incl. degenerate 0..13 and >1514 */
        for (uint32_t j = 0; j < len && j < sizeof f; j++)
            f[j] = (uint8_t)(pradyos_lwip_rand() >> ((j & 3) * 8));
        if (len >= 14) { f[12] = 0x08; f[13] = 0x00; }   /* bias some toward IPv4 */
        net_inject_locked(f, len);               /* DDR-988 sec.9: NOT the ISR path */
        /* DDR-1240: the filter gets the same bytes, for both versions of IP. lwIP
         * gets them directly, so this test sends it no less than before. */
        for (int six = 0; six < 2; six++) {
            if (len >= 15) {
                f[12] = six ? 0x86 : 0x08; f[13] = six ? 0xdd : 0x00;
                f[14] = (uint8_t)((six ? 0x60 : 0x40) | (f[14] & 15));
            }
            uint64_t fl = spin_lock_irqsave(&g_net_lock);
            (void)fw_frame(f, len, FW_IN);
            net_unlock(fl);
        }
    }
    /* 2) SYN flood from distinct src ports/IPs to a CLOSED port: every segment
     *    is fully parsed + checksum-verified, then answered with RST and freed —
     *    no PCB is allocated, so memory stays bounded under flood (and no state
     *    lingers to disturb the :8007 echo gate). Survival is the pass criterion. */
    uint32_t dst = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&g_netif)));
    if (!dst) {
        kputs("[net] fuzz: no lease -- SYN flood skipped (it needs an address to target)\r\n");
        kputs("PRADYOS_NET_FUZZ_OK\r\n");
        return;
    }
    for (int i = 0; i < 256; i++) {
        int n = build_seg(f, (uint16_t)(0x8000 + i), (uint8_t)(100 + (i & 0x3f)), dst,
                          9999, (uint32_t)i << 24 | 0x420001u, 0, TCP_SYN, 0);  /* 9999: closed */
        net_inject_locked(f, (uint32_t)n);        /* DDR-988 sec.9 */
        if ((i & 0x1f) == 0) net_timeouts_locked();      /* DDR-987 sec.8 */
    }
    net_timeouts_locked();                       /* DDR-987 sec.8 */
    kputs("PRADYOS_NET_FUZZ_OK\r\n");
}


/* ---- DDR-1141: DHCP lease + DNS resolution ---------------------------------
 * Addresses cross this file as uint32 with the first octet in the MOST
 * significant byte -- the same "host_be" convention SYS_SOCK_CONNECT uses. */
static volatile uint32_t g_lease_ip, g_lease_mask, g_lease_gw, g_lease_srv;
static volatile uint32_t g_dhcp_dns;       /* captured at bind; DNS slot 0 is reused per query */
static volatile int g_lease_printed;

static uint32_t v4_host(const ip4_addr_t *a) { return lwip_ntohl(ip4_addr_get_u32(a)); }

static void kline_ip(kline *k, uint32_t a) {
    kline_d(k, a >> 24); kline_c(k, '.'); kline_d(k, (a >> 16) & 0xffu); kline_c(k, '.');
    kline_d(k, (a >> 8) & 0xffu); kline_c(k, '.'); kline_d(k, a & 0xffu);
}

/* DDR-1239 P2. lwIP makes the last 64 bits of every IPv6 address from the MAC
 * address, which shows the same number to every server from every network. Here
 * they are random at each boot. An address lwIP derives from a router's prefix
 * takes them from this one. Without a random source the machine has no IPv6
 * address on the network, and says so. Called under g_net_lock. */
static void net_ip6_start(void) {
    uint32_t id[2];
    if (rng_bytes(id, sizeof id) < 0) {
        kputs("[net] IPv6: no random source, so no address on the network\r\n");
        return;
    }
    id[0] &= PP_HTONL(~0x02000000u);             /* not a number made from a MAC */
    netif_ip6_addr_set_parts(&g_netif, 0, PP_HTONL(0xfe800000u), 0, id[0], id[1]);
    netif_ip6_addr_set_state(&g_netif, 0, IP6_ADDR_TENTATIVE);   /* ask first */
}

static void kline_ip6(kline *k, const ip6_addr_t *a) {
    for (int i = 0; i < 8; i++) {
        uint32_t w = lwip_ntohl(a->addr[i / 2]);
        uint32_t g = (i & 1) ? (w & 0xffffu) : (w >> 16);
        if (i) kline_c(k, ':');
        for (int sh = 12; sh >= 0; sh -= 4)
            if (sh == 0 || (g >> sh) != 0)
                kline_c(k, "0123456789abcdef"[(g >> sh) & 15u]);
    }
}

/* The first address that works beyond the local network, once. */
static void net_ip6_report(struct netif *n) {
    static int printed;
    for (int i = 1; !printed && i < LWIP_IPV6_NUM_ADDRESSES; i++) {
        if (!ip6_addr_isvalid(netif_ip6_addr_state(n, i)))
            continue;
        printed = 1;
        kline k; kline_init(&k);
        kline_s(&k, "[net] IPv6 up ");
        kline_ip6(&k, netif_ip6_addr(n, i));
        kline_s(&k, "/64\r\n");
        kline_emit(&k);
    }
}

/* Runs inside lwIP (under g_net_lock) whenever the netif's address changes.
 * Every field printed comes from the lease; none is a literal. On QEMU's default
 * slirp network the lease IS 10.0.2.15/24, so smoke-net-lo's substring
 * "[net] lwIP up 10.0.2.15/24" still matches -- as data now, not a constant. */
static void net_status_cb(struct netif *n) {
    net_ip6_report(n);
    if (!netif_is_up(n) || ip4_addr_isany_val(*netif_ip4_addr(n)) || !dhcp_supplied_address(n))
        return;
    g_lease_ip   = v4_host(netif_ip4_addr(n));
    g_lease_mask = v4_host(netif_ip4_netmask(n));
    g_lease_gw   = v4_host(netif_ip4_gw(n));
    const ip_addr_t *d = dns_getserver(0);
    g_dhcp_dns   = (d && IP_IS_V4(d)) ? v4_host(ip_2_ip4(d)) : 0u;
    struct dhcp *dh = netif_dhcp_data(n);
    g_lease_srv  = (dh && IP_IS_V4(&dh->server_ip_addr)) ? v4_host(ip_2_ip4(&dh->server_ip_addr)) : 0u;
    if (g_lease_printed)
        return;
    g_lease_printed = 1;
    unsigned prefix = 0;
    for (uint32_t m = g_lease_mask; m & 0x80000000u; m <<= 1) prefix++;
    kline k; kline_init(&k);
    kline_s(&k, "[net] lwIP up "); kline_ip(&k, g_lease_ip);
    kline_c(&k, '/'); kline_d(&k, prefix);
    kline_s(&k, " gw="); kline_ip(&k, g_lease_gw);
    kline_s(&k, " dns="); kline_ip(&k, g_dhcp_dns);
    kline_s(&k, " via dhcp\r\n");
    kline_emit(&k);
}

int net_dhcp_lease(uint32_t *ip, uint32_t *server) {
    if (!g_lease_printed) return -1;
    *ip = g_lease_ip; *server = g_lease_srv;
    return 0;
}
uint32_t pdns_default_server(void) { return g_dhcp_dns; }

/* One query in flight at a time. The lwIP callback carries a GENERATION, so an
 * answer to a query the caller has already abandoned (its deadline passed) is
 * dropped instead of being written into the NEXT caller's result. */
static volatile uint32_t g_dns_gen;
static volatile int g_dns_busy, g_dns_state;   /* state: 0 pending, 1 ok, -1 failed */
static struct netaddr g_dns_result;

/* DDR-1239 P3: between lwIP's address and ours. The caller has refused the kinds
 * that need an interface (netaddr_ok), so there is no zone to set. */
static void addr_to_lwip(ip_addr_t *ip, const struct netaddr *a) {
    if (netaddr_is_v4(a)) {
        IP_ADDR4(ip, a->b[12], a->b[13], a->b[14], a->b[15]);
        return;
    }
    uint32_t w[4];
    memcpy(w, a->b, sizeof w);
    IP_ADDR6(ip, w[0], w[1], w[2], w[3]);
}

static struct netaddr addr_from_lwip(const ip_addr_t *ip) {
    if (IP_IS_V4(ip))
        return netaddr_v4(v4_host(ip_2_ip4(ip)));
    struct netaddr a;
    memcpy(a.b, ip_2_ip6(ip)->addr, sizeof a.b);
    return a;
}

static void pdns_found(const char *name, const ip_addr_t *ip, void *arg) {
    (void)name;
    if ((uint32_t)(uintptr_t)arg != g_dns_gen || g_dns_state != 0)
        return;                                    /* abandoned or already answered */
    if (ip) {
        g_dns_result = addr_from_lwip(ip);
        g_dns_state = 1;
    } else {
        g_dns_state = -1;
    }
}

/* ---- DDR-1240: the firewall for sys_socket.c ----------------------------- */
int pfw_may_connect(const struct netaddr *to, int proto, uint16_t port) {
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    int ok = fw_may_connect(to, proto, port);
    net_unlock(fl);
    return ok;
}

/* Complete or not at all: -1, and nothing has changed. */
int pfw_replace(const struct fw_rule *r, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (!fw_valid(&r[i]))
            return -1;                           /* FW10: break */
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    fw_replace(r, n);
    net_unlock(fl);
    return 0;
}

uint32_t pfw_copy(struct fw_rule *out) {
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    uint32_t n = fw_copy(out);
    net_unlock(fl);
    return n;
}

void pfw_drops(uint64_t out[2]) {
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    fw_drops(out);
    net_unlock(fl);
}

/* 1 = answered now (cache or literal; *out set), 0 = in flight (poll with *gen),
 * -1 = another query is in flight, -2 = lwIP refused the name, -3 = no network. */
int pdns_start(const char *name, uint32_t server, int v6, struct netaddr *out, uint32_t *gen) {
    if (!g_net_ready)
        return -3;
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    if (g_dns_busy) { net_unlock(fl); return -1; }
    g_dns_busy = 1;
    g_dns_state = 0;
    *gen = ++g_dns_gen;
    ip_addr_t srv;
    IP_ADDR4(&srv, (server >> 24) & 0xffu, (server >> 16) & 0xffu,
             (server >> 8) & 0xffu, server & 0xffu);
    dns_setserver(0, &srv);
    ip_addr_t addr;
    err_t e = dns_gethostbyname_addrtype(name, &addr, pdns_found, (void *)(uintptr_t)*gen,
                                         v6 ? LWIP_DNS_ADDRTYPE_IPV6 : LWIP_DNS_ADDRTYPE_IPV4);
    int rc;
    if (e == ERR_OK && (v6 != 0) == (IP_IS_V6(&addr) != 0)) {
        *out = addr_from_lwip(&addr); g_dns_busy = 0; rc = 1;
    }
    else if (e == ERR_INPROGRESS)        { rc = 0; }
    else                                 { g_dns_busy = 0; rc = -2; }
    net_unlock(fl);
    return rc;
}

/* 0 = still pending, 1 = answered (*out set), -2 = failed / superseded. */
int pdns_poll(uint32_t gen, struct netaddr *out) {
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    int rc;
    if (gen != g_dns_gen)        rc = -2;
    else if (g_dns_state == 0)   rc = 0;
    else {
        rc = (g_dns_state == 1) ? 1 : -2;
        if (rc == 1) *out = g_dns_result;
        g_dns_busy = 0;
    }
    net_unlock(fl);
    return rc;
}

void pdns_abandon(uint32_t gen) {
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    if (gen == g_dns_gen) { g_dns_gen++; g_dns_busy = 0; }
    net_unlock(fl);
}

/* ---- proxy sockets for ring-3 (ADR-027) ----------------------------------
 * The kernel owns the TCP connection; ring 3 holds only a slot index. lwIP is
 * touched here from the SYS_SOCK_* handlers (which run IF=0, so an RX/PIT IRQ
 * cannot reenter the stack mid-call) and from the recv callback (IRQ context,
 * which only buffers into the ring). Rings are PMM-pool pages, not BSS. */
#define PSOCK_N     8
#define PSOCK_RING  4096u          /* power of two */
#define PSOCK_MASK  (PSOCK_RING - 1u)
enum { PS_CLOSED = 0, PS_CONNECTING, PS_OPEN, PS_CLOSING, PS_ERR };

struct proxy_sock {
    struct tcp_pcb *pcb;
    uint8_t *rx;                   /* PSOCK_RING-byte ring from the PMM pool */
    uint16_t head, tail;           /* head: producer (IRQ); tail: consumer (syscall) */
    volatile uint8_t state;
    uint8_t used;
    /* DDR-987 sec.10. The owner lives HERE, not in sys_socket.c, so that the
     * authority check and the operation happen under one lock. Previously
     * sock_denied() read g_sock_owner[slot] unlocked and the syscall called
     * psock_* afterwards, so another cpu could close and reuse the slot in
     * between and the operation landed on a different connection. `gen` is
     * monotonic and rides in the handle, so even the SAME owner reconnecting
     * cannot be reached through a stale handle. */
    uint32_t owner;                /* pid that claimed the slot; 0 = unowned */
    uint32_t gen;                  /* generation of this claim; 0 = never live */
    /* DDR-1070: the destination this slot was opened to, kept so a refusal on
     * the I/O path can be audited with a real AETHER_DEST_ID rather than with a
     * handle -- a handle is not a destination, and the write refusal has to
     * join up with the connect record for the same conversation (sec.5.2).
     * Stored from psock_connect's own arguments rather than re-derived from
     * pcb->remote_ip, which would round-trip through lwIP's representation of a
     * value the caller handed us verbatim. */
    struct netaddr addr;           /* as the NSI took it */
    uint16_t port;
};

/* Handle = (gen << 3) | slot. PSOCK_N is 8, so the slot is exactly 3 bits and a
 * decode can never be out of range. g_psock_gen starts at 1, so a handle of 0 --
 * which user/capnettest.c passes deliberately -- carries gen 0 and matches no
 * live slot. Ring 3 treats the handle as opaque (agent_base.c only tests < 0). */
#define PSOCK_SLOT_BITS 3
#define PSOCK_H(g, sl)  ((int)(((g) << PSOCK_SLOT_BITS) | (uint32_t)(sl)))
#define PSOCK_SLOT(h)   ((int)((uint32_t)(h) & ((1u << PSOCK_SLOT_BITS) - 1u)))
#define PSOCK_GEN(h)    ((uint32_t)(h) >> PSOCK_SLOT_BITS)
static uint32_t g_psock_gen = 1;
static struct proxy_sock g_ps[PSOCK_N];

static uint16_t ps_avail(struct proxy_sock *s) { return (uint16_t)((s->head - s->tail) & PSOCK_MASK); }
static uint16_t ps_space(struct proxy_sock *s) { return (uint16_t)(PSOCK_MASK - ps_avail(s)); }

/* recv (IRQ context): buffer the whole pbuf or refuse it for later redelivery so
 * no byte is ever dropped (flow control via tcp_recved on accepted bytes). */
static err_t ps_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    struct proxy_sock *s = (struct proxy_sock *)arg;
    if (!s) { if (p) pbuf_free(p); return ERR_OK; }
    if (p == NULL) { s->state = PS_CLOSING; return ERR_OK; }   /* peer closed */
    if (err != ERR_OK) { pbuf_free(p); return err; }
    if (ps_space(s) < p->tot_len)
        return ERR_MEM;                          /* ring full: keep pbuf, retry later */
    for (struct pbuf *q = p; q; q = q->next) {
        const uint8_t *d = (const uint8_t *)q->payload;
        for (u16_t i = 0; i < q->len; i++) {
            s->rx[s->head] = d[i];
            s->head = (uint16_t)((s->head + 1) & PSOCK_MASK);
        }
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static void ps_err(void *arg, err_t err) {
    (void)err;
    struct proxy_sock *s = (struct proxy_sock *)arg;
    if (s) { s->pcb = NULL; s->state = PS_ERR; }  /* lwIP already freed the pcb */
}

static err_t ps_connected(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)pcb;
    struct proxy_sock *s = (struct proxy_sock *)arg;
    if (s) s->state = (err == ERR_OK) ? PS_OPEN : PS_ERR;
    return ERR_OK;
}

/* DDR-987 sec.10. Resolve a handle to its slot, with authority, UNDER THE LOCK.
 * Errno shape is load-bearing and matches the pre-existing DDR-731 contract that
 * user/capnettest.c gates on:
 *   - a handle naming a slot this caller does not own -> PSOCK_DENIED (-EPERM),
 *     INCLUDING an unused slot. capnettest passes handle 0 while owning nothing
 *     and requires exactly -EPERM, so "not yours" must outrank "not open".
 *   - a slot the caller DOES own but whose generation no longer matches, or that
 *     is closed -> PSOCK_STALE (-EBADF). That is a stale handle, not a denial.
 * Sovereign bypasses the owner test only; a stale handle still fails for it. */
#define PSOCK_DENIED (-2)
#define PSOCK_STALE  (-1)
/* DDR-988 sec.10: a genuine tcp_write() failure needs its OWN code. sec.10 had
 * psock_write return -1 for it, which IS PSOCK_STALE, so a caller could not
 * tell "your handle is dead" from "the send failed" -- and sys_sock_write
 * flattened both to -EIO, losing the -EBADF the read and close paths document
 * for a stale handle. */
#define PSOCK_EIO    (-3)

static int psock_resolve(int h, uint32_t owner, int sovereign,
                         struct proxy_sock **out) {
    if (h < 0)
        return PSOCK_STALE;
    struct proxy_sock *s = &g_ps[PSOCK_SLOT(h)];
    if (!sovereign && s->owner != owner)
        return PSOCK_DENIED;
    if (!s->used || s->gen != PSOCK_GEN(h))
        return PSOCK_STALE;
    *out = s;
    return 0;
}

/* Open a connection to host (big-endian a.b.c.d packed) : port. Returns slot. */
int psock_connect(const struct netaddr *a, uint16_t port, uint32_t owner) {
    if (!g_net_ready) return -1;

    /* DDR-987 sec.2: the scan-and-claim MUST be inside the lock. Unlocked, two
     * cpus could see the same !used slot, both set used=1, both tcp_new(), and
     * both return the same slot number -- one pcb leaked and two owners for one
     * proxy_sock. Page allocation stays outside so the hold covers only the
     * claim; the RX ring is attached under the lock below. Lock order is
     * net -> pmm, matching the existing net -> heap (kmalloc reaches pmm). */
    uint8_t *rxpage = (uint8_t *)(uintptr_t)pmm_alloc_page();
    if (!rxpage) return -1;

    uint64_t fl;
    fl = spin_lock_irqsave(&g_net_lock);            /* DDR-987 */
    int slot = -1;
    for (int i = 0; i < PSOCK_N; i++) if (!g_ps[i].used) { slot = i; break; }
    if (slot < 0) {
        net_unlock(fl);
        pmm_free_page((uint64_t)(uintptr_t)rxpage);
        return -1;
    }
    struct proxy_sock *s = &g_ps[slot];
    s->rx = rxpage;
    s->head = s->tail = 0;
    s->used = 1;
    s->state = PS_CONNECTING;
    s->owner = owner;                 /* DDR-987 sec.10: claimed under the lock */
    s->gen   = g_psock_gen++;         /* monotonic; never reuses a live handle */
    s->addr = *a; s->port = port;   /* DDR-1070: audit identity of the peer */
    s->pcb = tcp_new_ip_type(netaddr_is_v4(a) ? IPADDR_TYPE_V4 : IPADDR_TYPE_V6);
    if (!s->pcb) {
        s->rx = 0; s->used = 0; s->state = PS_CLOSED; s->owner = 0;
        s->addr = netaddr_v4(0); s->port = 0;                    /* DDR-1070 */
        net_unlock(fl);        /* DDR-987 */
        pmm_free_page((uint64_t)(uintptr_t)rxpage);     /* free the page AFTER release */
        return -1;
    }
    tcp_arg(s->pcb, s);
    tcp_recv(s->pcb, ps_recv);
    tcp_err(s->pcb, ps_err);
    ip_addr_t ip;
    addr_to_lwip(&ip, a);
    err_t e = tcp_connect(s->pcb, &ip, port, ps_connected);
    if (e != ERR_OK) {
        /* DDR-987 sec.9: lwIP's contract is that a FAILED tcp_connect() did not
         * enqueue the attempt and the caller still owns the pcb -- only ERR_OK
         * transfers it to the stack (then the connected/err callback owns it).
         * The old path just set PS_ERR and returned, leaking the pcb, the slot
         * (used stayed 1) and the RX page. Roll the whole claim back under the
         * lock; free the page after release, as everywhere else here. */
        tcp_abort(s->pcb);
        s->pcb = 0; s->rx = 0; s->used = 0; s->state = PS_CLOSED; s->owner = 0;
        s->addr = netaddr_v4(0); s->port = 0;                    /* DDR-1070 */
        net_unlock(fl);
        pmm_free_page((uint64_t)(uintptr_t)rxpage);
        return -1;
    }
    int handle = PSOCK_H(s->gen, slot);             /* DDR-987 sec.10 */
    net_unlock(fl);        /* DDR-987 */
    return handle;
}

int psock_state(int h, uint32_t owner, int sovereign) {
    struct proxy_sock *s;
    uint64_t fl = spin_lock_irqsave(&g_net_lock);   /* DDR-987 sec.10 */
    int rc = psock_resolve(h, owner, sovereign, &s);
    if (rc == 0) rc = (int)s->state;
    net_unlock(fl);
    return rc;
}

/* Drain up to len bytes into kbuf. Returns bytes copied (0 if the ring is empty);
 * the caller distinguishes EOF/timeout via psock_state(). */
/* DDR-1070: the peer this handle is connected to, for the audit record on a
 * privacy-refused I/O. Goes through psock_resolve under the lock, so it can
 * never report a retired slot's destination (resolve requires `used` and a
 * matching generation) and it applies the same ownership rule as every other
 * operation. Returns 0 and fills the two out-params, or the psock error code. */
int psock_dest(int h, uint32_t owner, int sovereign,
               struct netaddr *out, uint16_t *port_out) {
    struct proxy_sock *s;
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    int rc = psock_resolve(h, owner, sovereign, &s);
    if (rc == 0) { *out = s->addr; *port_out = s->port; }
    net_unlock(fl);
    return rc;
}

int psock_read(int h, uint32_t owner, int sovereign, uint8_t *kbuf, int len) {
    struct proxy_sock *s;
    uint64_t fl;
    fl = spin_lock_irqsave(&g_net_lock);            /* DDR-987 */
    /* DDR-987 sec.10: authority AND liveness resolved under the same lock that
     * guards the operation, so a close+reuse on another cpu cannot slip between. */
    int rc = psock_resolve(h, owner, sovereign, &s);
    if (rc != 0 || !s->rx) {
        net_unlock(fl);
        return (rc != 0) ? rc : PSOCK_STALE;
    }
    int n = 0;
    while (n < len && s->tail != s->head) {
        kbuf[n++] = s->rx[s->tail];
        s->tail = (uint16_t)((s->tail + 1) & PSOCK_MASK);
    }
    net_unlock(fl);        /* DDR-987 */
    return n;
}

int psock_write(int h, uint32_t owner, int sovereign, const uint8_t *kbuf, int len) {
    struct proxy_sock *s;
    uint64_t fl;
    fl = spin_lock_irqsave(&g_net_lock);            /* DDR-987 */
    int rc = psock_resolve(h, owner, sovereign, &s);   /* DDR-987 sec.10 */
    if (rc != 0) {
        net_unlock(fl);
        return rc;
    }
    if (s->state != PS_OPEN || !s->pcb) {
        net_unlock(fl);
        return PSOCK_STALE;
    }
    u16_t snd = tcp_sndbuf(s->pcb);
    if (len > (int)snd) len = (int)snd;
    err_t e = ERR_OK;
    if (len > 0) {
        e = tcp_write(s->pcb, kbuf, (u16_t)len, TCP_WRITE_FLAG_COPY);
        if (e == ERR_OK) tcp_output(s->pcb);
    }
    net_unlock(fl);        /* DDR-987 */
    return (e == ERR_OK) ? len : PSOCK_EIO;   /* DDR-988 sec.10 */
}

int psock_close(int h, uint32_t owner, int sovereign) {
    struct proxy_sock *s;
    uint64_t fl;
    fl = spin_lock_irqsave(&g_net_lock);            /* DDR-987 */
    /* DDR-987 sec.9 + sec.10: resolve authority AND generation inside the lock.
     * sec.9 stopped cpu A tearing down cpu C's replacement socket after a
     * close+reuse; sec.10 additionally stops it when C is the same owner. */
    int rc = psock_resolve(h, owner, sovereign, &s);
    if (rc != 0) {
        net_unlock(fl);
        return rc;
    }
    if (s->pcb) {
        tcp_arg(s->pcb, NULL);
        tcp_recv(s->pcb, NULL);
        tcp_err(s->pcb, NULL);
        if (tcp_close(s->pcb) != ERR_OK)
            tcp_abort(s->pcb);                   /* force teardown on a busy pcb */
        s->pcb = NULL;
    }
    /* DDR-987 sec.2: detach the ring and retire the slot UNDER the lock, then
     * free the page after release. Previously the page was freed after unlock
     * while s->used was still 1, so a concurrent psock_read could copy out of a
     * page already returned to the PMM. */
    uint8_t *rxpage = s->rx;
    /* DDR-988 sec.10: do NOT clear s->owner here. Clearing it left the slot
     * owned by nobody, so the caller that had just closed the handle failed the
     * OWNER check before ever reaching the generation check, and got
     * PSOCK_DENIED (-EPERM) for its own stale handle where the header promises
     * PSOCK_STALE (-EBADF). Retaining the retired owner until the slot is
     * reallocated gives exactly the documented split at no extra state: the
     * previous owner matches, then trips !used -> STALE; an unrelated caller
     * still mismatches -> DENIED. Safe because psock_reap_owner gates on `used`
     * (a retired slot is never re-closed) and psock_connect overwrites owner
     * when it reallocates. The connect-rollback sites above still clear it:
     * there the caller never received a handle at all. */
    s->rx = 0; s->used = 0; s->state = PS_CLOSED;
    net_unlock(fl);        /* DDR-987 */
    if (rxpage) pmm_free_page((uint64_t)(uintptr_t)rxpage);
    return 0;
}

/* DDR-987 sec.10 + DDR-731 exit reap. Owned by the port now that `owner` lives
 * on the slot: close every slot this pid holds. Each close re-enters the lock,
 * which is correct -- the lock is not held across the loop, so an ISR waiting on
 * it is never blocked for more than one teardown (sec.8's rule). */
void psock_reap_owner(uint32_t pid) {
    for (int i = 0; i < PSOCK_N; i++) {
        uint64_t fl = spin_lock_irqsave(&g_net_lock);
        int live = (g_ps[i].used && g_ps[i].owner == pid);
        int h = live ? PSOCK_H(g_ps[i].gen, i) : -1;
        net_unlock(fl);
        if (live)
            psock_close(h, pid, 0);
    }
}

/* ---- the stack's limits (smoke-net-fuzz, DDR-1271) ------------------------ */
#define LIM_PORT  0x9000u                 /* the senders' ports: LIM_PORT + i */
#define LIM_SYNS  64

static void lim_line(const char *arm, const char *what, uint32_t n, uint32_t m, int ok) {
    kline l;
    kline_init(&l);
    kline_s(&l, arm);
    kline_s(&l, ok ? " ok=1 " : " ok=0 ");
    kline_s(&l, what);
    kline_s(&l, "=");
    kline_d(&l, n);
    kline_s(&l, " of=");
    kline_d(&l, m);
    kline_s(&l, " .\r\n");
    kline_emit(&l);
}

/* A connection that this test opened from outside, or 0. */
static struct tcp_pcb *lim_pcb(void) {
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
        if (p->local_port == 8007 && p->remote_port >= LIM_PORT
            && p->remote_port < LIM_PORT + LIM_SYNS)
            return p;
    return 0;
}

static void net_limit_test(void) {
    static uint8_t f[64];
    uint32_t dst = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&g_netif)));
    if (!dst) {
        kputs("[net] limits: no lease -- skipped\r\n");
        return;
    }
    for (uint32_t i = 0; i < LIM_SYNS; i++)
        net_inject_locked(f, (uint32_t)build_seg(f, (uint16_t)(LIM_PORT + i), (uint8_t)(100 + i), dst,
                                                 8007, 1000, 0, TCP_SYN, 0));
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    uint32_t conns = 0;
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
        conns++;
    lim_line("PRADYOS_NET_L1", "conns", conns, MEMP_NUM_TCP_PCB,
             lim_pcb() && conns <= MEMP_NUM_TCP_PCB);

    struct tcp_pcb *out = tcp_new();
    lim_line("PRADYOS_NET_L2", "out", out != 0, 1, out != 0);
    if (out)
        tcp_abort(out);

    struct tcp_pcb *p = lim_pcb();
    uint32_t waiting = 0;
    if (p) {
        uint16_t port = p->remote_port;
        uint8_t last = (uint8_t)(100 + port - LIM_PORT);
        uint32_t seq = p->rcv_nxt, ack = p->snd_nxt;
        pradyos_netif_rx(f, (uint32_t)build_seg(f, port, last, dst, 8007, seq, ack, TCP_ACK, 0));
        for (uint32_t i = 0; i < 40; i++)
            pradyos_netif_rx(f, (uint32_t)build_seg(f, port, last, dst, 8007, seq + 2 + 2 * i, ack,
                                                    TCP_ACK, 1));
        for (struct tcp_seg *s = p->ooseq; s; s = s->next)
            waiting += pbuf_clen(s->p);
    }
    lim_line("PRADYOS_NET_L3", "waiting", waiting, 8, waiting >= 1 && waiting <= 8);

    uint32_t before = lwip_stats.memp[MEMP_SYS_TIMEOUT]->used;
    g_now_add += 2000;
    g_mem_refuse = 1;
    sys_check_timeouts();
    g_mem_refuse = 0;
    uint32_t after = lwip_stats.memp[MEMP_SYS_TIMEOUT]->used;
    lim_line("PRADYOS_NET_L4", "timers", after, before, before >= 5 && after == before);

    while ((p = lim_pcb()) != 0)
        tcp_abort(p);
    net_unlock(fl);
}

/* ---- holes that are known by name (smoke-net-fuzz, DDR-1272) -------------- */
#define HOLE_PORT 8009                    /* it takes data and never makes room for more */
#define HOLE_PEER 0xa000u
static uint8_t g_hole_f[1514];

static err_t hole_recv(void *arg, struct tcp_pcb *p, struct pbuf *q, err_t err) {
    (void)arg; (void)p; (void)err;
    if (q)
        pbuf_free(q);
    return ERR_OK;
}
static err_t hole_accept(void *arg, struct tcp_pcb *p, err_t err) {
    (void)arg; (void)err;
    if (p)
        tcp_recv(p, hole_recv);
    return ERR_OK;
}
static struct tcp_pcb *hole_pcb(uint16_t peer) {
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
        if (p->local_port == HOLE_PORT && p->remote_port == peer)
            return p;
    return 0;
}
static void hole_seg(uint16_t peer, uint32_t seq, uint8_t flags, uint32_t n) {
    struct tcp_pcb *p = hole_pcb(peer);
    uint32_t dst = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&g_netif)));
    pradyos_netif_rx(g_hole_f, (uint32_t)build_seg(g_hole_f, peer, 99, dst, HOLE_PORT, seq, p ? p->snd_nxt : 0, flags, (int)n));
}
/* The larger one of the window that the stack keeps and the one it told the other side. */
static uint32_t hole_window(const struct tcp_pcb *p) {
    return p->rcv_wnd > p->rcv_ann_wnd ? p->rcv_wnd : p->rcv_ann_wnd;
}
/* `n` bytes in order, in pieces of 1,000. */
static uint32_t hole_fill(uint16_t peer, uint32_t seq, uint32_t n) {
    for (uint32_t k; n; n -= k, seq += k) {
        k = n < 1000 ? n : 1000;
        hole_seg(peer, seq, TCP_ACK, k);
    }
    return seq;
}

static u16_t g_hole_id, g_hole_port;      /* the last question to the name server */
static u32_t g_hole_got;                  /* and what the stack made of the answer */
static err_t hole_out(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    uint8_t h[30];
    (void)n; (void)to;
    if (pbuf_copy_partial(p, h, sizeof h, 0) == sizeof h && h[0] == 0x45 && h[9] == 17) {
        g_hole_port = (u16_t)(h[20] << 8 | h[21]);
        g_hole_id = (u16_t)(h[28] << 8 | h[29]);
    }
    return ERR_OK;
}
static void hole_found(const char *name, const ip_addr_t *a, void *arg) {
    (void)name; (void)arg;
    g_hole_got = a ? lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(a))) : 1;
}
/* An answer to the question for "a.hole", with `more` labels of seven zero bytes each behind the name; below zero
 * it is an answer to the question for "a". */
static void hole_answer(uint32_t server, uint32_t dst, int more) {
    static const uint8_t name[] = "\1a\4hole", rest[] = { 0, 0, 1, 0, 1, 0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4, 10, 9, 8 };
    uint8_t *f = g_hole_f, *ip = f + 14, *d = ip + 28;
    uint32_t n = 12;
    memset(f, 0, 200);
    virtio_net_mac(f);
    f[12] = 8;
    d[0] = (uint8_t)(g_hole_id >> 8); d[1] = (uint8_t)g_hole_id;
    d[2] = 0x81; d[3] = 0x80; d[5] = 1; d[7] = 1;
    memcpy(d + n, name, 7);
    for (n += more < 0 ? 2 : 7; more > 0; more--, n += 8)
        d[n] = 7;
    memcpy(d + n, rest, sizeof rest);
    n += sizeof rest;
    d[n++] = 7;                                  /* 10.9.8.7, and it does not keep (TTL 0) */
    ip[0] = 0x45; ip[2] = (uint8_t)((n + 28) >> 8); ip[3] = (uint8_t)(n + 28); ip[8] = 64; ip[9] = 17;
    for (int i = 0; i < 4; i++) {
        ip[12 + i] = (uint8_t)(server >> (24 - 8 * i));
        ip[16 + i] = (uint8_t)(dst >> (24 - 8 * i));
    }
    uint16_t c = csum16(ip, 20, 0);
    ip[10] = (uint8_t)(c >> 8); ip[11] = (uint8_t)c;
    ip[21] = 53; ip[22] = (uint8_t)(g_hole_port >> 8); ip[23] = (uint8_t)g_hole_port;
    ip[24] = (uint8_t)((n + 8) >> 8); ip[25] = (uint8_t)(n + 8);      /* no UDP checksum */
    pradyos_netif_rx(f, 42 + n);
}

static void net_hole_test(void) {
    uint32_t dst = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&g_netif)));
    uint32_t server = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(dns_getserver(0))));
    if (!dst || !server) {
        kputs("[net] holes: no lease -- skipped\r\n");
        return;
    }
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    struct tcp_pcb *l = tcp_new(), *p;
    if (l && tcp_bind(l, IP_ADDR_ANY, HOLE_PORT) == ERR_OK && (p = tcp_listen(l)) != 0) {
        l = p;
        tcp_accept(l, hole_accept);
    }
    for (uint16_t i = 0; i < 3; i++)
        hole_seg((uint16_t)(HOLE_PEER + i), 1000, TCP_SYN, 0);

    /* H1: a piece that ends one byte behind the window waits, then the gap before it is filled. */
    uint32_t left = 99999, room = 0;
    hole_seg(HOLE_PEER, 1001, TCP_ACK, 0);
    if ((p = hole_pcb(HOLE_PEER)) != 0) {
        room = p->rcv_wnd;
        hole_seg(HOLE_PEER, 1001 + room - 999, TCP_ACK, 1000);
        hole_fill(HOLE_PEER, 1001, room - 999);
        left = hole_window(p);
    }
    lim_line("PRADYOS_NET_H1", "left", left, room, left == 0 && room >= 8000);

    /* H2: a piece that fills the last 1,000 bytes lies over a waiting one that ends the connection. */
    left = 99999;
    hole_seg(HOLE_PEER + 1, 1001, TCP_ACK, 0);
    if ((p = hole_pcb(HOLE_PEER + 1)) != 0) {
        room = p->rcv_wnd;
        uint32_t seq = hole_fill(HOLE_PEER + 1, 1001, room - 1000);
        hole_seg(HOLE_PEER + 1, seq + 10, TCP_ACK | TCP_FIN, 1);
        hole_seg(HOLE_PEER + 1, seq, TCP_ACK, 1000);
        left = hole_window(p);
    }
    lim_line("PRADYOS_NET_H2", "left", left, 1000, left < 1000 && room >= 8000);

    /* H3: the third step of opening a connection, far outside the window; then the right one. */
    int early = -1, late = -1;
    hole_seg(HOLE_PEER + 2, 0x10001001u, TCP_ACK, 0);
    if ((p = hole_pcb(HOLE_PEER + 2)) != 0) {
        early = p->state == ESTABLISHED;
        hole_seg(HOLE_PEER + 2, 1001, TCP_ACK, 0);
        late = (p = hole_pcb(HOLE_PEER + 2)) != 0 && p->state == ESTABLISHED;
    }
    lim_line("PRADYOS_NET_H3", "early", (uint32_t)early, 0, early == 0 && late == 1);

    /* H4: answers to a longer and to a shorter question, then the right one. */
    netif_output_fn out = g_netif.output;
    ip_addr_t a;
    g_netif.output = hole_out;
    g_hole_got = 0;
    uint32_t wrong = 1, right = 0;
    if (dns_gethostbyname("a.hole", &a, hole_found, 0) == ERR_INPROGRESS && g_hole_port) {
        hole_answer(server, dst, 2);
        hole_answer(server, dst, -1);
        wrong = g_hole_got;
        g_hole_got = 0;
        hole_answer(server, dst, 0);
        right = g_hole_got;
    }
    g_netif.output = out;
    lim_line("PRADYOS_NET_H4", "wrong", wrong, right, wrong == 0 && right == 0x0a090807u);

    /* H5: an ARP message that ends after six bytes, in a buffer that held a whole one. */
    uint8_t *f = g_hole_f;
    static const uint8_t arp[] = { 0, 1, 8, 0, 6, 4, 0, 2, 0x52, 0x55, 9, 9, 9, 9 };
    ip4_addr_t who;
    const ip4_addr_t *w;
    struct eth_addr *e;
    memset(f, 0, 60);
    virtio_net_mac(f);
    f[12] = 0x88; f[13] = 0xb5;                  /* a protocol that nobody takes */
    memcpy(f + 14, arp, sizeof arp);
    f[28] = 10; f[30] = 2; f[31] = 98;
    virtio_net_mac(f + 32);
    for (int i = 0; i < 4; i++)
        f[38 + i] = (uint8_t)(dst >> (24 - 8 * i));
    pradyos_netif_rx(f, 42);
    f[12] = 8; f[13] = 6;
    pradyos_netif_rx(f, 20);
    IP4_ADDR(&who, 10, 0, 2, 98);
    int shorted = etharp_find_addr(&g_netif, &who, &e, &w) >= 0;
    pradyos_netif_rx(f, 42);
    int whole = etharp_find_addr(&g_netif, &who, &e, &w) >= 0;
    lim_line("PRADYOS_NET_H5", "short", (uint32_t)shorted, (uint32_t)whole, !shorted && whole);

    for (uint16_t i = 0; i < 3; i++)
        if ((p = hole_pcb((uint16_t)(HOLE_PEER + i))) != 0)
            tcp_abort(p);
    if (l)
        tcp_close(l);

    /* H6: no assertion of lwIP failed since the start, and one that fails is counted. */
    uint32_t before = g_asserts;
    g_assert_quiet = 1;
    LWIP_ASSERT("on purpose", before == g_asserts + 1);
    g_assert_quiet = 0;
    lim_line("PRADYOS_NET_H6", "failed", before, g_asserts, before == 0 && g_asserts == 1);
    net_unlock(fl);
}

/* ---- the limit for ICMP error answers (smoke-net-fuzz, DDR-1276) ---------- */
/* 40 datagrams for a port that nobody has; the answers that lwIP counts. They do not leave the machine. */
static uint32_t icmp_burst(uint32_t dst) {
    uint8_t *f = g_hole_f, *ip = f + 14;
    memset(f, 0, 60);
    virtio_net_mac(f);
    f[12] = 8;
    ip[0] = 0x45; ip[3] = 28; ip[8] = 64; ip[9] = 17;
    ip[12] = 10; ip[14] = 2; ip[15] = 77;
    for (int i = 0; i < 4; i++)
        ip[16 + i] = (uint8_t)(dst >> (24 - 8 * i));
    uint16_t c = csum16(ip, 20, 0);
    ip[10] = (uint8_t)(c >> 8); ip[11] = (uint8_t)c;
    ip[20] = 0x9c; ip[22] = 0x9c; ip[23] = 1; ip[25] = 8;         /* port 39937, no UDP checksum */
    netif_output_fn out = g_netif.output;
    uint32_t before = lwip_stats.icmp.xmit;
    g_netif.output = hole_out;
    for (int i = 0; i < 40; i++)
        pradyos_netif_rx(f, 60);
    g_netif.output = out;
    return (lwip_stats.icmp.xmit - before) & 0xffff;              /* lwIP counts in 16 bits */
}

static void net_icmp_test(void) {
    uint32_t dst = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&g_netif)));
    if (!dst) {
        kputs("[net] icmp: no lease -- skipped\r\n");
        return;
    }
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    for (int i = 0; i < 2; i++) {
        g_now_add += 1000;
        uint32_t n = icmp_burst(dst);
        lim_line(i ? "PRADYOS_NET_L6" : "PRADYOS_NET_L5", "answers", n, ICMP_PER_S, n == ICMP_PER_S);
    }
    lim_line("PRADYOS_NET_L7", "lines", g_icmp_lines, 1, g_icmp_lines == 1);
    net_unlock(fl);
}

/* ---- numbers that nobody can guess (smoke-net-random, DDR-1275) ----------- */
#define NUM_PORT 0xb000u

/* The start number that a connection from 10.0.2.`last`, port `port`, gets. */
static uint32_t num_isn(uint16_t port, uint8_t last, int *ok) {
    uint32_t dst = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&g_netif)));
    pradyos_netif_rx(g_hole_f, (uint32_t)build_seg(g_hole_f, port, last, dst, 8007, 1000, 0, TCP_SYN, 0));
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
        if (p->local_port == 8007 && p->remote_port == port) {
            uint32_t isn = p->lastack;
            tcp_abort(p);
            return isn;
        }
    *ok = 0;
    return 0;
}

static uint32_t num_kinds(const uint32_t v[8]) {          /* how many different first bytes */
    uint32_t n = 0;
    for (int i = 0; i < 8; i++) {
        int seen = 0;
        for (int j = 0; j < i; j++)
            seen |= v[i] >> 24 == v[j] >> 24;
        n += !seen;
    }
    return n;
}

static void net_number_test(void) {
    uint32_t v[8], n;
    int ok = 1;
    if (!ip4_addr_get_u32(netif_ip4_addr(&g_netif))) {
        kputs("[net] numbers: no lease -- skipped\r\n");
        return;
    }
    uint64_t fl = spin_lock_irqsave(&g_net_lock);
    for (uint32_t i = 0; i < 8; i++)
        v[i] = num_isn((uint16_t)(NUM_PORT + i), 97, &ok);
    n = num_kinds(v);
    lim_line("PRADYOS_NET_N1", "ports", n, 8, ok && n >= 3);

    for (uint32_t i = 0; i < 8; i++)
        v[i] = num_isn(NUM_PORT, (uint8_t)(100 + i), &ok);
    n = num_kinds(v);
    lim_line("PRADYOS_NET_N2", "hosts", n, 8, ok && n >= 3);

    n = num_isn(NUM_PORT, 97, &ok);
    g_now_add += 100;                                     /* a tenth of a second later */
    n = num_isn(NUM_PORT, 97, &ok) - n;
    lim_line("PRADYOS_NET_N3", "later", n, 25000, ok && n >= 25000 && n < 1u << 20);

    n = 0;
    for (int i = 0; i < 8; i++) {
        uint32_t s = LWIP_RAND();                         /* the old generator: each value is its state */
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        n += LWIP_RAND() == s;
    }
    lim_line("PRADYOS_NET_N4", "guessed", n, 8, n == 0);

    ip_addr_t a, b;                                       /* two hosts of one network */
    IP_ADDR6(&a, lwip_htonl(0xfe800000u), 0, 0, lwip_htonl(1));
    b = a;
    for (uint32_t i = 0; i < 8; i++) {
        ip_2_ip6(&b)->addr[3] = lwip_htonl(100 + i);
        v[i] = pradyos_lwip_isn(&a, 8007, &b, NUM_PORT);
    }
    n = num_kinds(v);
    lim_line("PRADYOS_NET_N6", "hosts6", n, 8, n >= 3);

    num_block(NUM_TEST, "", 0, v);
    net_unlock(fl);
    kline l;
    kline_init(&l);
    kline_s(&l, "PRADYOS_NET_N5 start=");
    kline_x(&l, v[0]);
    kline_s(&l, " src=");
    kline_d(&l, aslr_source());                           /* 1 device or RDSEED, 2 RDRAND, 3 TSC */
    kline_s(&l, " .\r\n");
    kline_emit(&l);
}

/* ---- entry points (declared in pradyos_net.h) ---------------------------- */

void net_init(void) {
    if (!virtio_net_up())
        return;                                  /* no NIC: skip the stack */
    /* Mask interrupts across init: after virtio_net_set_rx / g_net_ready, an RX or
     * PIT IRQ would otherwise re-enter lwIP (NO_SYS, not reentrant) mid-setup. */
    uint64_t fl;
    fl = spin_lock_irqsave(&g_net_lock);            /* DDR-987 */
    num_init();                                  /* DDR-1275: before anything asks for a number */
    lwip_init();                                 /* also creates the 127.0.0.1 loopif */
    /* DDR-1262 3.7: nobody routes on the loopback interface, and lwIP's question for one carries the
     * hardware address this interface does not have: six bytes of heap that were never written. */
    struct netif *loopif = netif_find("lo0");
    if (loopif)
        loopif->rs_count = 0;
    /* DDR-1141: no static address and NO fallback. A wrong address that looks
     * configured is worse than an unconfigured interface that says so. */
    netif_add(&g_netif, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4, NULL,
              pradyos_netif_init, netif_input);
    netif_set_status_callback(&g_netif, net_status_cb);
    netif_set_default(&g_netif);
    net_ip6_start();
    netif_set_up(&g_netif);
    virtio_net_set_rx(pradyos_netif_rx_isr);     /* DDR-988 sec.3: RX IRQ -> deferred queue */
    tcp_echo_init();                             /* TCP echo on :8007 (smoke-net) */
    int dr = dhcp_start(&g_netif);
    g_net_ready = 1;
    kputs(dr == ERR_OK ? "[net] lwIP init; dhcp discover sent\r\n"
                       : "[net] lwIP init; dhcp_start FAILED\r\n");
    /* DDR-987 sec.8: release BEFORE the self-tests. Holding across their pump
     * loops stalls every other cpu's timer ISR on this lock (see net_pump_locked).
     * The tests take the lock themselves, one iteration at a time. */
    net_unlock(fl);        /* DDR-987 */
    /* DDR-1141 sec.2.1: wait for the lease, BOUNDED. Interrupts are on here
     * (main.c enables them before net_init), so RX and timers run between
     * pumps; one pump per interrupt, lock released in between (DDR-987 sec.8). */
    uint64_t dl = g_ticks + 500;                 /* 5 s at 100 Hz */
    while (!g_lease_printed && g_ticks < dl) {
        net_pump_locked();
        __asm__ volatile("hlt");
    }
    if (!g_lease_printed)
        kputs("[net] dhcp: no lease within 5 s -- interface unconfigured\r\n");
    net_loopback_test();
    ip_addr_t lo;
    IP_ADDR4(&lo, 127, 0, 0, 1);
    net_loopback_tcp_test(&lo, "PRADYOS_NET_TCP_LO_OK\r\n",      /* DDR-753 */
                          "PRADYOS_NET_TCP_LO_FAIL\r\n");
    net_loopback_tcp_test(&g_lo6, "PRADYOS_NET_TCP6_LO_OK\r\n",  /* DDR-1239 P2 */
                          "PRADYOS_NET_TCP6_LO_FAIL\r\n");
    net_fuzz_test();                             /* malformed-frame + SYN-flood hardening */
    net_limit_test();                            /* DDR-1271: the stack's limits hold */
    net_hole_test();                             /* DDR-1272: holes that are known by name */
    net_icmp_test();                             /* DDR-1276: the limit for ICMP error answers */
    net_number_test();                           /* DDR-1275: numbers that nobody can guess */
}

/* Called from the PIT tick handler. NOTE the real cadence: idt.c gates this on
 * (g_ticks % 10) == 0 and the PIT is 100 Hz, so lwIP is polled at ~10 Hz --
 * one opportunity per ~100 ms. DDR-987 sec.11 said 100 Hz / 10 ms in both its
 * text and this comment; both were wrong, and the error mattered, because it
 * understated the cost of a lost opportunity by 10x (DDR-988 sec.6). */
void net_poll_tick(void) {
    if (!g_net_ready)
        return;
    /* DDR-988. Publish the request BEFORE trying to serve it. If we get the lock
     * we run it inline via the drain; if we do not, the flag is already visible
     * to whichever cpu releases the lock next, and that release drains it. So a
     * contended tick is DEFERRED, never dropped -- which is what DDR-987 sec.11
     * got wrong: it assumed the holder was doing the timer work, and most
     * holders (psock_read/write/close, RX) do not run timers at all.
     *
     * Still a trylock, for the reason sec.11 was right about: this runs in the
     * timer ISR, and a cpu that blocks here spins with interrupts off and cannot
     * take its own next timer interrupt -- its per-cpu tick counter freezes and
     * virtio-blk's tick-bounded deadline expires ([vblk] compl wait timeout,
     * dest_dticks=0). That is the regression that reddened 23432af. */
    __atomic_store_n(&g_net_timer_pending, 1u, __ATOMIC_RELEASE);
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    if (spin_trylock(&g_net_lock)) {
        net_drain_locked();
        spin_unlock(&g_net_lock);
        net_rx_kick();                     /* DDR-1239 A2 */
    } else {
        NET_CNT_INC(g_net_tick_skipped);   /* deferred, not lost (R17 denominator) */
    }
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");
}

/* DDR-1239 A1, probe "netring": send from a CPU that does not take the network
 * interrupt, then look at the driver's two lists. The ethertype is the one kept
 * for experiments, so nobody answers. */
#define NETRING_FRAMES 20000u
static int net_ring_wait(void) {               /* 5 s for the device to give all back */
    for (uint64_t end = g_ticks + 500; g_ticks < end; yield())
        if (virtio_net_tx_idle())
            return 1;
    return 0;
}

static void net_ring_thread(void *arg) {
    (void)arg;
    uint8_t f[60];
    memset(f, 0, sizeof f);
    memset(f, 0xFF, 6);
    virtio_net_mac(f + 6);
    f[12] = 0x88; f[13] = 0xB5;
    current_thread->pin_cpu = 1;
    yield();
    uint32_t cpu = this_cpu()->cpu_idx, sent = 0, full = 0;
    int idle = net_ring_wait(), before = netbuf_check();
    for (uint64_t end = g_ticks + 3000; sent < NETRING_FRAMES && g_ticks < end; ) {
        uint64_t fl = spin_lock_irqsave(&g_net_lock);
        int r = virtio_net_tx(f, sizeof f);
        net_unlock(fl);
        if (r == 0) {
            sent++;
        } else {
            full++;
            yield();
        }
    }
    idle &= net_ring_wait();
    int after = netbuf_check(), desc = virtio_net_tx_check();
    kline k;
    kline_init(&k);
    kline_s(&k, "PRADYOS_NETRING desc="); kline_s(&k, idle && desc ? "ok" : "bad");
    kline_s(&k, " bufs="); kline_s(&k, before > 0 && after == before ? "ok" : "bad");
    kline_s(&k, " sent="); kline_d(&k, sent);
    kline_s(&k, " other_cpu="); kline_d(&k, cpu != 0);
    kline_s(&k, "\r\n");
    kline_emit(&k);
    kline_init(&k);
    kline_s(&k, "[netring] idle="); kline_d(&k, (uint64_t)idle);
    kline_s(&k, " before="); kline_d(&k, (uint64_t)(before < 0 ? 9999 : before));
    kline_s(&k, " after="); kline_d(&k, (uint64_t)(after < 0 ? 9999 : after));
    kline_s(&k, " full="); kline_d(&k, full);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}

void net_ring_selftest(void) {
    struct percpu *pc = percpu_get(1);         /* with one CPU there is nothing to show */
    struct tcb *t = 0;
    if (g_net_ready && pc && pc->present)
        t = sched_create_blocked(net_ring_thread, 0, "netring");
    if (t)
        sched_unblock(t);
    else
        kputs("PRADYOS_NETRING no second CPU or no network\r\n");
}
