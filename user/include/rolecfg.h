/* user/include/rolecfg.h -- DDR-1256: what aether_daemon.c writes and agent_role.h reads. */
#ifndef PRADYOS_ROLECFG_H
#define PRADYOS_ROLECFG_H
#define VALUE_MAX 256                          /* MEM_MAX_VAL, kernel/aether/agentmem.h */
#define NOTE_LEN  200                          /* the longest note */
#define NOTES     4                            /* so many of each kind are kept */
struct model { unsigned char addr[16]; unsigned port; char name[64]; };   /* cfg/model<n> */
#endif
