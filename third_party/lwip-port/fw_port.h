/* DDR-1240: the firewall, for the port layer only. The caller holds g_net_lock. */
#ifndef PRADYOS_FW_PORT_H
#define PRADYOS_FW_PORT_H
#include <stdint.h>
#include "fw.h"
#include "netlist.h"
int      fw_frame(const uint8_t *frame, uint32_t len, int dir);          /* 1: let it through */
int      fw_shape(const uint8_t *frame, uint32_t len);                    /* 1: send it now */
void     fw_release(int (*send)(const void *, uint32_t));
int      fw_may_connect(const struct netaddr *to, int proto, uint16_t port);
int      fw_valid(const struct fw_rule *r);
void     fw_replace(const struct fw_rule *r, uint32_t n);                /* n <= FW_RULES_MAX, all valid */
uint32_t fw_copy(struct fw_rule *out);                                   /* room for FW_RULES_MAX; how many */
void     fw_drops(uint64_t out[2]);
#endif
