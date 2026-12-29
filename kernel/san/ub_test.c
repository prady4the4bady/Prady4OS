/* kernel/san/ub_test.c — DDR-1262 part 2: each kind once, on purpose. Compiled with the checks. */
#include "ub.h"
#include "console.h"

#if SAN_UB
static volatile int g_out;
static volatile uint64_t g_ptr;
static volatile int g_rows[2][4];          /* index 4 of the first row is the second one: harmless */

static void say(const char *arm, int ok, int kind) {
    kline k;
    kline_init(&k);
    kline_s(&k, "[san] ");  kline_s(&k, arm);
    kline_s(&k, " ok=");    kline_d(&k, (uint64_t)ok);
    kline_s(&k, " kind=");  kline_d(&k, (uint64_t)(kind < 0 ? 999 : kind));
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

/* The arm is right if the line, run twice, made exactly one report, of this kind. */
#define ARM(name, want, line) do {                                                                \
        unsigned n = ub_count();                                                                  \
        for (volatile int i = 0; i < 2; i = i + 1) { line; }                                      \
        int one = ub_count() == n + 1, got = ub_wanted(n, 0);                                     \
        say(name, one && got == (want), got);                                                     \
    } while (0)

#define TRAPS __attribute__((noinline, section(".text_trap_test")))

struct two { int a, b; };

/* 1 to 5: a value that breaks the rule. 11 to 15: the same line with one that does not. */
TRAPS long ub_victim(long what) {
    static const int word[2] = { 7, 7 };
    volatile uint64_t good = (uint64_t)(uintptr_t)word;
    volatile int zero = what > 10;
    int small = 7;
    struct two pair = { 7, 7 };
    switch (what % 10) {
    case 1: return *(const int *)(uintptr_t)(what > 10 ? good : 0);
    case 2: return *(const int *)(uintptr_t)(good + (what > 10 ? 0 : 1));
    case 3: return what > 10 ? ((struct two *)(void *)&pair)->b : ((struct two *)(void *)&small)->b;
    case 4: return 7 / zero;
    default:
        if (what > 10)
            return 7;
        __builtin_unreachable();
    }
}

static void trap_arm(const char *name, long what, int want) {
    int fine = harden_ub_try(what + 10), got = harden_ub_try(what);
    say(name, fine == 0 && got == want, got);
}

void ub_selftest(void) {
    volatile int top = 0x7FFFFFFF, low = -0x7FFFFFFF - 1, one = 1, two = 2, by = 32, at = 4;
    volatile uint8_t truth = 2;
    volatile uint64_t end = ~15ull, step = 32;

    ARM("B1 add", UB_ADD, g_out = top + one);
    ARM("B2 subtract", UB_SUB, g_out = low - one);
    ARM("B3 multiply", UB_MUL, g_out = top * two);
    ARM("B4 negate", UB_NEG, g_out = -low);
    ARM("B5 shift", UB_SHIFT, g_out = one << by);
    ARM("B6 index", UB_INDEX, g_out = g_rows[0][at]);
    ARM("B7 pointer", UB_PTR, g_ptr = (uint64_t)(uintptr_t)((const char *)(uintptr_t)end + step));
    ARM("B8 truth value", UB_BOOL, g_out = *(volatile _Bool *)&truth);

    unsigned n = ub_count();
    top = 1; low = 1; by = 3; at = 3; truth = 1; end = 4096;
    g_out = top + one;  g_out = low - one;  g_out = top * two;  g_out = -low;  g_out = one << by;
    g_out = g_rows[0][at];
    g_ptr = (uint64_t)(uintptr_t)((const char *)(uintptr_t)end + step);
    g_out = *(volatile _Bool *)&truth;
    say("B9 nothing wrong", ub_count() == n, 0);

    top = 0x7FFFFFFF;
    g_out = top + two;                     /* B10: the heartbeat has to print this one */
    ub_wanted(n, 1);

    trap_arm("T1 null pointer", 1, UBT_ACCESS);
    trap_arm("T2 crooked address", 2, UBT_ACCESS);
    trap_arm("T3 behind a variable", 3, UBT_ACCESS);
    trap_arm("T4 division by zero", 4, UBT_DIVIDE);
    trap_arm("T5 line never reached", 5, UBT_UNREACHED);
}
#endif
