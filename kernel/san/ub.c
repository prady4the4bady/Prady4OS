/* kernel/san/ub.c — undefined behaviour in the test kernel built with SAN=ub (DDR-1262 part 2).
 *
 * Clang calls one of the functions below where a value breaks a rule of C, or runs a ud1 whose operand
 * is the kind. This file is compiled without the checks. */
#include "ub.h"
#include "console.h"
#include "kreloc.h"

#if SAN_UB
#pragma clang attribute push(__attribute__((no_sanitize("undefined"))), apply_to = function)

#define SITES 64

static struct { uint64_t ip; uint32_t kind, told; } g_site[SITES];

static const char k_name[][14] = {
    "none", "add", "subtract", "multiply", "negate", "divide", "shift", "index", "pointer", "bool",
    "builtin", "length", "null-argument",
};

/* A place gets one entry. No lock: this may run inside anything. */
static void note(uint32_t kind, uint64_t ip) {
    for (unsigned i = 0; i < SITES; i++) {
        uint64_t have = 0;
        if (__atomic_load_n(&g_site[i].ip, __ATOMIC_ACQUIRE) == ip)      /* SU9 */
            return;
        if (__atomic_compare_exchange_n(&g_site[i].ip, &have, ip, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_site[i].kind, kind, __ATOMIC_RELEASE);
            return;
        }
        if (have == ip)
            return;
    }
}

#define HERE ((uint64_t)(uintptr_t)__builtin_return_address(0) - 1)     /* in the call, not after it */
#define CALLED(name, kind) \
    void __ubsan_handle_##name##_minimal(void); \
    void __ubsan_handle_##name##_minimal(void) { note(kind, HERE); }

CALLED(add_overflow, UB_ADD)
CALLED(sub_overflow, UB_SUB)
CALLED(mul_overflow, UB_MUL)
CALLED(negate_overflow, UB_NEG)
CALLED(divrem_overflow, UB_DIV)
CALLED(shift_out_of_bounds, UB_SHIFT)
CALLED(out_of_bounds, UB_INDEX)
CALLED(pointer_overflow, UB_PTR)
CALLED(load_invalid_value, UB_BOOL)
CALLED(invalid_builtin, UB_BUILTIN)
CALLED(vla_bound_not_positive, UB_LEN)
CALLED(nonnull_arg, UB_NULLARG)

unsigned ub_count(void) {
    unsigned n = 0;
    while (n < SITES && g_site[n].ip)
        n++;
    return n;
}

int ub_wanted(unsigned i, int later) {
    if (i >= SITES || !g_site[i].ip)
        return UB_NONE;
    g_site[i].told = later ? 2 : 1;
    return (int)g_site[i].kind;
}

void ub_beat(void) {
    for (unsigned i = 0; i < SITES; i++) {
        uint32_t kind = __atomic_load_n(&g_site[i].kind, __ATOMIC_ACQUIRE);
        if (!kind || g_site[i].told == 1)
            continue;
        if (g_site[i].told == 2) {
            kputs("[san] B10 printed later .\r\n");
        } else {
            kputs("[san] BUG kind=");  kputs(k_name[kind]);
            kputs(" ip=");             kputhex(kaslr_unslide(g_site[i].ip));
            kputs(" .\r\n");
        }
        g_site[i].told = 1;
    }
}

/* ud1l kind(%eax), %eax */
int ub_trap_kind(uint64_t rip) {
    const uint8_t *c = (const uint8_t *)(uintptr_t)rip;
    return c[0] == 0x67 && c[1] == 0x0F && c[2] == 0xB9 && c[3] == 0x40 ? c[4] : 0;     /* SU13 */
}

int ub_report(uint64_t rip) {
    int k = ub_trap_kind(rip);
    if (!k)
        return 0;
    kputs("[san] BUG kind=");
    kputs(k == UBT_ACCESS ? "null-or-crooked" : k == UBT_DIVIDE ? "divide-by-zero" :
          k == UBT_UNREACHED ? "unreachable" : "trap");
    kputs(" ip=");  kputhex(kaslr_unslide(rip));
    kputs(" .\r\n");
    return 1;
}
#pragma clang attribute pop
#endif
