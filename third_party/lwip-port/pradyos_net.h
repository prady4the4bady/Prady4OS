/* third_party/lwip-port/pradyos_net.h — kernel-facing NET-B entry points.
 * Plain prototypes only (no lwIP headers) so kmain/idt can call them without
 * pulling the lwIP include surface into the general kernel build. */
#ifndef PRADYOS_NET_H
#define PRADYOS_NET_H
#include <stdint.h>
void net_init(void);       /* bring up lwIP over virtio-net (after virtio_net_init) */
void net_poll_tick(void);  /* drive lwIP timers; call from the PIT tick (~every 100 ms) */

/* Ring-3 proxy sockets (ADR-027). The kernel owns the lwIP PCB; ring 3 holds an
 * OPAQUE HANDLE. Plain ints/buffers only (no lwIP types) so the syscall layer
 * can call these without the lwIP include surface.
 *
 * DDR-988 sec.10: this comment used to say ring 3 holds "the returned slot
 * index", contradicting the DDR-987 sec.10 note two lines below it. A caller
 * that believed the stale half and indexed an array with the handle would
 * address the wrong slot -- the value is ((gen << 3) | slot), so handle 9 is
 * slot 1, not slot 9. Treat it as opaque; only psock_* may decode it.
 *
 * DDR-987 sec.10: every proxy-socket call carries the caller's identity, because
 * authority must be checked under the same lock as the operation.
 * Errors: -1 stale/closed handle (-EBADF), -2 not this caller's slot (-EPERM),
 *         -3 the operation itself failed (-EIO). */
struct netaddr;                                 /* kernel/netlist.h, DDR-1239 P3 */
int psock_connect(const struct netaddr *a, uint16_t port, uint32_t owner);
int psock_state(int h, uint32_t owner, int sovereign);
int psock_read(int h, uint32_t owner, int sovereign, uint8_t *kbuf, int len);
int psock_write(int h, uint32_t owner, int sovereign, const uint8_t *kbuf, int len);
int psock_close(int h, uint32_t owner, int sovereign);
/* DDR-1070: the peer (address, port) behind a handle, for auditing a
 * privacy-refused read/write with a real destination instead of a handle. */
int psock_dest(int h, uint32_t owner, int sovereign,
               struct netaddr *out, uint16_t *port_out);
void psock_reap_owner(uint32_t pid);

/* DDR-1141: the DHCP lease (0 once bound; ip/server first-octet-MSB) and the
 * DNS resolver. pdns_start: 1 answered now (*out), 0 in flight (poll *gen),
 * -1 busy, -2 name refused, -3 no network. pdns_poll: 0 pending, 1 ok (*out),
 * -2 failed or superseded. pdns_abandon: drop an in-flight query at deadline. */
int net_dhcp_lease(uint32_t *ip, uint32_t *server);
uint32_t pdns_default_server(void);
int pdns_start(const char *name, uint32_t server, int v6, struct netaddr *out, uint32_t *gen);
int pdns_poll(uint32_t gen, struct netaddr *out);
void pdns_abandon(uint32_t gen);
/* DDR-1240: the firewall. */
struct fw_rule;                                 /* kernel/fw.h */
int pfw_may_connect(const struct netaddr *to, int proto, uint16_t port);
int pfw_replace(const struct fw_rule *r, uint32_t n);   /* 0 | -1: one of them is no rule */
uint32_t pfw_copy(struct fw_rule *out);                 /* room for FW_RULES_MAX; how many */
void pfw_drops(uint64_t out[2]);                        /* in, out */
#endif
