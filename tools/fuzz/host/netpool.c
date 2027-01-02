/* tools/fuzz/host/netpool.c -- lwIP's pools (core/memp.c) for the host target `net` (DDR-1264 5.1). The limits are the
 * kernel's, from the same list; but every entry is a heap block of its own, so that the address checks see one byte
 * too far. In the kernel the entries of a pool lie side by side. */
#include "host.h"
#include "lwip/opt.h"
#include "lwip/memp.h"
#include "lwip/stats.h"
#include "lwip/pbuf.h"
#include "lwip/raw.h"
#include "lwip/udp.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/ip4_frag.h"
#include "lwip/ip6_frag.h"
#include "lwip/etharp.h"
#include "lwip/timeouts.h"
#include "lwip/dns.h"
#include "lwip/mld6.h"
#include "lwip/priv/nd6_priv.h"
#include "netif/ppp/ppp_opts.h"                            /* the number of its timers: 0 */

static const struct { u32 num; size_t size; } g_pool[MEMP_MAX] = {
#define LWIP_MEMPOOL(name, num, size, desc) { (num), (size) },
#include "lwip/priv/memp_std.h"
};
static struct stats_mem g_st[MEMP_MAX];

void memp_init(void) {
    for (int i = 0; i < MEMP_MAX; i++)
        lwip_stats.memp[i] = &g_st[i];
}
void *memp_malloc(memp_t t) {
    if (g_st[t].used >= g_pool[t].num)
        return 0;
    g_st[t].used++;
    return stand_take(g_pool[t].size);
}
void memp_free(memp_t t, void *p) {
    if (!p)
        return;
    if (!g_st[t].used)
        host_finding("more entries given back to a pool than taken");
    g_st[t].used--;
    stand_give(p);
}
