/* Destinations, and a bounded, append-only list of them (DDR-734). The machine
 * has one list (sys_socket.c) and so has every network namespace (cred.c,
 * DDR-1225 P4a). No lock here: a namespace's list is under cred.c's g_host_lk. */
#ifndef PRADYOS_NETLIST_H
#define PRADYOS_NETLIST_H

#include <stdint.h>
#include "string.h"

#define NET_ALLOW_MAX 8

/* DDR-1239 P3: an address, in network order. An IPv4 address is ::ffff:a.b.c.d,
 * so that there is one kind of list and one comparison. */
struct netaddr { uint8_t b[16]; };

static inline struct netaddr netaddr_v4(uint32_t host_be) {     /* a.b.c.d, a on top */
    struct netaddr a;
    memset(a.b, 0, 10);
    a.b[10] = a.b[11] = 0xff;
    for (int i = 0; i < 4; i++)
        a.b[12 + i] = (uint8_t)(host_be >> (24 - 8 * i));
    return a;
}

static inline int netaddr_zero(const struct netaddr *a, int n) {   /* the first n bytes */
    for (int i = 0; i < n; i++)
        if (a->b[i])
            return 0;
    return 1;
}

static inline int netaddr_is_v4(const struct netaddr *a) {         /* PM2: 0 && */
    return netaddr_zero(a, 10) && a->b[10] == 0xff && a->b[11] == 0xff;
}

static inline uint32_t netaddr_host(const struct netaddr *a) {
    return (uint32_t)a->b[12] << 24 | (uint32_t)a->b[13] << 16 |
           (uint32_t)a->b[14] << 8 | a->b[15];
}

/* May a program name it as a destination at all? Not: no address (:: and
 * 0.0.0.0), multicast, link-local (it would need an interface), and ::a.b.c.d,
 * a withdrawn second way to write an IPv4 address. ::1 is this machine. */
static inline int netaddr_ok(const struct netaddr *a) {
    if (netaddr_is_v4(a))
        return netaddr_host(a) != 0;
    if (netaddr_zero(a, 12))
        return netaddr_host(a) == 1;
    return a->b[0] != 0xff && !(a->b[0] == 0xfe && (a->b[1] & 0xc0) == 0x80);
}

struct netlist {
    uint32_t n;                          /* entries in use */
    struct { struct netaddr addr; uint16_t port; } a[NET_ALLOW_MAX];  /* port 0 = any */
};

static inline int netlist_has(const struct netlist *l, const struct netaddr *a, uint16_t port) {
    for (uint32_t i = 0; i < l->n; i++)
        if (memcmp(l->a[i].addr.b, a->b, 16) == 0 &&
            (l->a[i].port == 0 || l->a[i].port == port))
            return 1;
    return 0;
}

/* 0, or -1 when it is full. */
static inline int netlist_add(struct netlist *l, const struct netaddr *a, uint16_t port) {
    if (l->n >= NET_ALLOW_MAX)
        return -1;
    l->a[l->n].addr = *a;
    l->a[l->n].port = port;
    l->n++;
    return 0;
}

#endif
