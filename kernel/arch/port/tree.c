/* kernel/arch/port/tree.c: the device tree, in which the machine describes itself (DDR-1260 P3, P5).
 * Wanted are how much memory there is, what the boot loader passes on, and how fast the counter is. Runs before
 * the MMU is on, so it reads byte by byte. */
#include "port.h"
#include "string.h"

uint32_t g_counter_rate __attribute__((section(".data")));
char g_bootargs[128] __attribute__((section(".data"))) = "";

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

uint64_t tree_read(const void *tree, uint64_t ram) {
    const uint8_t *t = tree;
    uint64_t end = 0;
    if (be32(t) != 0xD00DFEEDu)
        return 0;
    uint32_t size = be32(t + 4), at = be32(t + 8), names = be32(t + 12);
    int memory = 0, chosen = 0;
    if (size > 0x200000 || names >= size)
        return 0;
    while (at + 12 <= size) {
        uint32_t tag = be32(t + at);
        at += 4;
        if (tag == 1) {                                   /* a node: its name follows */
            const char *n = (const char *)t + at;
            memory = strncmp(n, "memory", 6) == 0;
            chosen = strcmp(n, "chosen") == 0;
            at += ((uint32_t)strlen(n) + 4) & ~3u;
        } else if (tag == 3) {                            /* a property: length, name, value */
            uint32_t len = be32(t + at), name = names + be32(t + at + 4);
            const uint8_t *v = t + at + 8;
            if (name >= size || len > size - at)
                return 0;
            if (memory && strcmp((const char *)t + name, "reg") == 0 && len >= 16) {
                uint64_t base = (uint64_t)be32(v) << 32 | be32(v + 4);
                uint64_t n = (uint64_t)be32(v + 8) << 32 | be32(v + 12);
                if (base == ram)
                    end = base + n;
            }
            if (len == 4 && strcmp((const char *)t + name, "timebase-frequency") == 0)
                g_counter_rate = be32(v);
            if (chosen && strcmp((const char *)t + name, "bootargs") == 0)
                for (uint32_t i = 0; i < len && i < sizeof g_bootargs - 1; i++)
                    g_bootargs[i] = (char)v[i];
            at += 8 + ((len + 3) & ~3u);
        } else if (tag == 9) {
            break;
        }
    }
    return end;
}
