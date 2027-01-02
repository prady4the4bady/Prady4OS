/* tools/fuzz/host/t_aml.c -- the firmware's byte code (DDR-1264 4.1): load it, then run every method.
 * The interpreter keeps its names for ever, so its variables are reset here; that is why it is included. */
#include <stdlib.h>
#include <string.h>
#include "host.h"
int host_memcmp(const void *a, const void *b, size_t n);
#define memcmp host_memcmp
#include "../../../kernel/acpi/aml.c"

const char t_name[] = "aml";
const int  t_ops = 0;
const int  t_blocks = 2000;                                  /* its own limit counts steps, for each method */

void *kmalloc(size_t n);
void  kfree(void *p);

static u8   g_mem[65536 + 8];
static u64  g_time;
static long g_blocks;
static char *g_top;

void *aml_os_alloc(uint32_t n) {
    void *p = kmalloc(n);
    if (p) {
        memset(p, 0, n);
        g_blocks++;
    }
    return p;
}
void aml_os_free(void *p) {
    g_blocks -= p != 0;
    kfree(p);
}
static int bytes(u64 at, unsigned n, u64 *v, int write) {
    if (n != 1 && n != 2 && n != 4 && n != 8)
        host_finding("an access of a size that no bus has");
    memcpy(write ? (void *)(g_mem + at % 65536) : (void *)v, write ? (void *)v : (void *)(g_mem + at % 65536), n);
    return 0;
}
int aml_os_mem(uint64_t at, unsigned n, uint64_t *v, int write) { return bytes(at, n, v, write); }
int aml_os_io(uint64_t at, unsigned n, uint64_t *v, int write) { return bytes(at, n, v, write); }
int aml_os_pci(unsigned bus, unsigned dev, unsigned fn, uint64_t at, unsigned n, uint64_t *v, int write) {
    return bytes(bus * 7919 + dev * 256 + fn * 32 + at, n, v, write);
}
int aml_os_ec(uint64_t at, uint64_t *v, int write) { return bytes(at % 256, 1, v, write); }
int aml_os_lock(int take) { (void)take; return 0; }
void aml_os_sleep(uint64_t ms) { g_time += ms * 1000000; }
void aml_os_stall(uint64_t us) { g_time += us * 1000; }
uint64_t aml_os_ns(void) { return g_time += 1000; }
uint32_t aml_os_stack(void) {
    long used = g_top - (char *)__builtin_frame_address(0);
    return used > 200000 ? 0 : (u32)(204000 - used);       /* the checks make the frames larger */
}
void aml_os_say(const char *what, const struct aml_node *at, int err) { (void)strlen(what); (void)at; (void)err; }

static void all(void) {
    u32 steps = 0, n = 0;
    for (struct aml_node *at = aml_next(0); at && steps < 1000000 && n < 2000; at = aml_next(at), n++)
        if (at->obj) {
            static const u64 arg[7] = { 0, 1, 2, 0xFFFFFFFF, 4, 5, ~0ull };
            struct aml_obj *o = 0;
            if (!aml_call(at, arg, at->obj->type == AML_METHOD ? at->obj->a & 7 : 0, &o)) {
                u64 v;
                (void)aml_int(o, &v);
                for (u32 i = 0; i < 3; i++)
                    aml_drop(aml_at(o, i));
                (void)aml_is(at, "PNP0C0A");
            }
            aml_drop(o);
            steps += g_ops;
        }
}

void t_run(const struct input *in) {
    (void)in;
    g_top = __builtin_frame_address(0);
    g_root = 0;
    g_dead = 0;
    g_dropping = g_wide = g_calls = 0;
    g_ops = g_ops_max = g_live = g_live_max = 0;
    aml_nodes = aml_errors = 0;
    g_time = 0;
    g_blocks = 0;
    memset(g_mem, 0x5A, sizeof g_mem);
    if (g_size < 37 || aml_init())
        return;
    host_read(0, g_size);
    u32 len = g_size - 36;
    u8 *code = malloc(len);
    if (!code)
        abort();
    memcpy(code, g_disk + 36, len);
    (void)aml_load(code, len, g_disk[8] >= 2);
    all();
    long before = g_blocks;
    all();
    all();
    if (g_blocks > before + 200 && !stand_failed())
        host_finding("its memory grows with every round");
    free(code);
}
