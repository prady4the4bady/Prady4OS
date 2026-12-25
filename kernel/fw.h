/* DDR-1240: the firewall's rules. One layout for the kernel and for programs. */
#ifndef PRADYOS_FW_H
#define PRADYOS_FW_H

#include <stdint.h>

#define FW_RULES_MAX 32
#define FW_RATE_MIN  8000u                       /* DDR-1240 4.1 */
#define FW_RATE_MAX  125000000u
enum { FW_IN = 1, FW_OUT = 2 };                  /* who opened the connection: they, we */
enum { FW_ALLOW = 1, FW_DROP = 2 };
enum { FW_ANY = 0, FW_PING = 1, FW_TCP = 6, FW_UDP = 17 };
enum { FW_OP_SET = 1, FW_OP_GET = 2, FW_OP_DROPS = 3 };

struct fw_rule {
    uint8_t  dir, action, proto;
    uint8_t  prefix;                             /* 0..128 bits of addr count */
    uint8_t  addr[16];                           /* the other side; IPv4 is ::ffff:a.b.c.d */
    uint16_t port_lo, port_hi;                   /* the service's port: ours (in), theirs (out) */
    uint32_t rate;                               /* bytes a second that go out; 0 = no limit */
    uint32_t zero;
    uint64_t hits;                               /* packets this rule decided; set by the kernel */
};
_Static_assert(sizeof(struct fw_rule) == 40, "one layout for the kernel and for programs");

#endif
