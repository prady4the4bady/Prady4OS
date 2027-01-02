/* third_party/lwip-port/lwipopts.h — PRADYOS lwIP configuration (NET-B, ADR-025).
 *
 * lwIP runs in the kernel, single-threaded, NO_SYS. Every security-relevant knob
 * is set explicitly (not defaulted). Connections, segments, timers and receive
 * buffers come from pools of a fixed size (ADR-025 D4, DDR-1271): with
 * MEMP_MEM_MALLOC on, lwIP ignores every MEMP_NUM_* below, and a timer that gets
 * no memory once never runs again. Data to be sent comes from the kernel heap
 * through pradyos_lwip_{malloc,free,calloc} (lwip-port shim).
 */
#ifndef PRADYOS_LWIPOPTS_H
#define PRADYOS_LWIPOPTS_H

/* --- system / threading ------------------------------------------------- */
#define NO_SYS                      1
#define SYS_LIGHTWEIGHT_PROT        0   /* DDR-987: lwIP still has no internal locking;
                                         * serialization is now g_net_lock in
                                         * lwip_port.c, NOT "single core" -- that
                                         * assumption died with ADR-029..031 and
                                         * cost us OPEN-1 / OPEN-12. */
#define LWIP_NETCONN                0
#define LWIP_SOCKET                 0
#define LWIP_TIMERS                 1

/* --- memory: fixed pools, and the kernel heap for data to be sent -------- */
#define MEM_LIBC_MALLOC             1
#define MEMP_MEM_MALLOC             0   /* DDR-1271: the counts below hold */
void *pradyos_lwip_malloc(unsigned long size);
void  pradyos_lwip_free(void *p);
void *pradyos_lwip_calloc(unsigned long n, unsigned long size);
#define mem_clib_malloc(s)          pradyos_lwip_malloc(s)
#define mem_clib_free(p)            pradyos_lwip_free(p)
#define mem_clib_calloc(n, s)       pradyos_lwip_calloc((n), (s))
#define MEM_ALIGNMENT               8
#define MEM_SIZE                    (256 * 1024)   /* cap when LIBC_MALLOC is off */

/* --- pool count caps (determinism; ADR-025 §D4) ------------------------- */
#define MEMP_NUM_TCP_PCB            16
#define MEMP_NUM_TCP_PCB_LISTEN     8
#define MEMP_NUM_UDP_PCB            8
#define MEMP_NUM_RAW_PCB            4
#define PBUF_POOL_SIZE              128
#define PBUF_POOL_BUFSIZE           1536 /* a whole frame in one buffer */
#define TCP_OOSEQ_MAX_PBUFS         8    /* pieces out of order, per connection: each holds a receive buffer */
#define MEMP_NUM_TCP_SEG            (MEMP_NUM_TCP_PCB * (TCP_SND_QUEUELEN + TCP_OOSEQ_MAX_PBUFS))

/* --- protocols ---------------------------------------------------------- */
#define LWIP_IPV4                   1
#define LWIP_IPV6                   1   /* DDR-1239 P2 */
#define LWIP_IPV6_FORWARD           0   /* a host, not a router */
#define LWIP_IPV6_DHCP6             0
#define LWIP_IPV6_AUTOCONFIG        1   /* an address from the router's prefix */
#define LWIP_IPV6_DUP_DETECT_ATTEMPTS 1 /* ask before using an address */
#define LWIP_ND6_RDNSS_MAX_DNS_SERVERS 0 /* name servers come from DHCP only */
#define LWIP_ARP                    1
#define LWIP_ETHERNET               1
#define LWIP_DHCP                   1   /* DDR-1141: no static address, no fallback */
#define LWIP_ACD                    0   /* DDR-1141 sec.2.1: no conflict probing (slirp cannot conflict) */
#define LWIP_DHCP_DOES_ACD_CHECK    0
#define LWIP_AUTOIP                 0
#define LWIP_ICMP                   1
#define LWIP_RAW                    1
#define LWIP_UDP                    1
#define LWIP_TCP                    1
#define LWIP_DNS                    1   /* DDR-1141: SYS_DNS_RESOLVE, policy-checked */
#define DNS_MAX_SERVERS             2
#define LWIP_DHCP_PROVIDE_DNS_SERVERS 1
#define LWIP_IGMP                   0
#define LWIP_NETIF_LOOPBACK         1   /* smoke-net-lo */
#define LWIP_HAVE_LOOPIF            1
#define LWIP_NETIF_HOSTNAME         0

/* --- TCP tuning (ADR-025 §D4/§D6) --------------------------------------- */
#define TCP_MSS                     1460
#define TCP_SND_BUF                 (8 * 1024)
#define TCP_WND                     (8 * 1024)
#define LWIP_TCP_SACK_OUT           1
#define LWIP_TCP_KEEPALIVE          1

/* --- security hardening (ADR-025 §D6) ----------------------------------- */
#define LWIP_BROADCAST_PING         0
#define LWIP_MULTICAST_PING         0
#define CHECKSUM_CHECK_IP           1
#define CHECKSUM_CHECK_TCP          1
#define CHECKSUM_CHECK_UDP          1
#define CHECKSUM_CHECK_ICMP         1
#define CHECKSUM_CHECK_ICMP6        1
#define CHECKSUM_GEN_IP             1
#define CHECKSUM_GEN_TCP            1
#define CHECKSUM_GEN_UDP            1
#define CHECKSUM_GEN_ICMP           1
#define CHECKSUM_GEN_ICMP6          1
/* DDR-1275: questions to name servers, ports, DHCP; and the start number of a connection, which
 * lwIP takes from a counter that everybody knows unless the hook is there. */
unsigned int pradyos_lwip_rand(void);
#define LWIP_RAND()                 (pradyos_lwip_rand())
/* DDR-1276: patches/0002 asks this before each ICMP error answer. */
int pradyos_icmp_may_answer(void);
unsigned int pradyos_lwip_isn(const void *local, unsigned short lport,
                              const void *remote, unsigned short rport);
#define LWIP_HOOK_TCP_ISN(l, lp, r, rp) pradyos_lwip_isn((l), (lp), (r), (rp))

/* --- callbacks / stats -------------------------------------------------- */
#define LWIP_NETIF_STATUS_CALLBACK  1
#define LWIP_NETIF_LINK_CALLBACK    1
#define LWIP_STATS                  1
#define MEMP_STATS                  1   /* DDR-1271: the test counts the timers */
#define LWIP_STATS_DISPLAY          0

/* --- freestanding header control ---------------------------------------- */
#define LWIP_NO_STDINT_H            0   /* compiler-provided stdint.h is fine */
#define LWIP_NO_STDDEF_H            0
#define LWIP_NO_INTTYPES_H          1   /* no <inttypes.h> freestanding; cc.h defines *_F */
#define LWIP_NO_LIMITS_H            0
#define LWIP_NO_CTYPE_H             1
#define LWIP_DEBUG                  0
/* LWIP_NOASSERT stays undefined: lwIP asks whether it is defined, not for its value, so "0" turned every assertion off (DDR-1272). */

#endif /* PRADYOS_LWIPOPTS_H */
