/* A bounded, append-only list of destinations (DDR-734). The machine has one
 * (sys_socket.c) and so has every network namespace (cred.c, DDR-1225 P4a).
 * No lock here: a namespace's list is under cred.c's g_host_lk. */
#ifndef PRADYOS_NETLIST_H
#define PRADYOS_NETLIST_H

#include <stdint.h>

#define NET_ALLOW_MAX 8

struct netlist {
    uint32_t n;                          /* entries in use */
    struct { uint32_t host_be; uint16_t port; } a[NET_ALLOW_MAX];  /* port 0 = any */
};

static inline int netlist_has(const struct netlist *l, uint32_t host_be, uint16_t port) {
    for (uint32_t i = 0; i < l->n; i++)
        if (l->a[i].host_be == host_be && (l->a[i].port == 0 || l->a[i].port == port))
            return 1;
    return 0;
}

/* 0, or -1 when it is full. */
static inline int netlist_add(struct netlist *l, uint32_t host_be, uint16_t port) {
    if (l->n >= NET_ALLOW_MAX)
        return -1;
    l->a[l->n].host_be = host_be;
    l->a[l->n].port = port;
    l->n++;
    return 0;
}

#endif
