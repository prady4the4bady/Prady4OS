/* kernel/harden.c — DDR-1232: stack canaries (P1), type checks before indirect
 * calls (P2), what the panic says about them, and the boot test. QEMU only, not
 * verified on real hardware. */
#include "harden.h"
#include "aslr.h"
#include "console.h"
#include "fault_expect.h"
#include "kreloc.h"
#include "ub.h"

#define GUARD_IMAGE 0x5AFEC0DE5AFEC0DEull    /* what the kernel's file holds */

/* The compiler reads this name in every function with a canary. In .rodata, so
 * that vmm_protect_kernel makes it read-only after ssp_init (SP4: in .data). */
uintptr_t __stack_chk_guard __attribute__((section(".rodata.ssp"))) = GUARD_IMAGE;

static unsigned g_ssp_src;                   /* enum aslr_src */

__attribute__((no_stack_protector)) void ssp_init(void) {
    uint64_t v = early_random(&g_ssp_src);                   /* SP2 */
    /* The second byte is 0: a string copy that runs over stops there. Not the
     * first, so that one zero byte past the end still shows. */
    __stack_chk_guard = v & ~0xFF00ull;                      /* SP3 */
}

/* A function with a changed canary calls this instead of returning. RDI: an
 * address in that function, for the panic. Nothing is printed here: that
 * function may hold the console's lock, and the panic releases it. */
__asm__(".pushsection .text\n"
        ".globl __stack_chk_fail\n"
        ".type  __stack_chk_fail,@function\n"
        "__stack_chk_fail:\n"
        "  mov  (%rsp), %rdi\n"              /* SP6: drop both */
        "  dec  %rdi\n"                      /* in the call, not after it */
        "ssp_trap:\n"
        "  ud2\n"
        "ssp_trap_end:\n"
        ".size  __stack_chk_fail,.-__stack_chk_fail\n"
        ".popsection\n");
extern char ssp_trap[], ssp_trap_end[];

/* The compiler lists every ud2 that ends a failed call check, each as its
 * distance from the entry itself. */
extern const int32_t __kcfi_traps[], __kcfi_traps_end[];     /* kernel.ld */

static int cfi_trap(uint64_t rip) {
    for (const int32_t *t = __kcfi_traps; t < __kcfi_traps_end; t++)
        if ((uint64_t)(uintptr_t)t + (uint64_t)(int64_t)*t == rip)
            return 1;                    /* CF3: 0 */
    return 0;
}

/* What was to be called. In front of the ud2 is a je, of 2 bytes in lwIP and of
 * 6 in the kernel, which is not optimised, and in front of that
 * addl -4(%reg), %r10d. 0 for rsp and r12, where the addl is longer. */
static uint64_t cfi_target(const struct regs *r) {
    static const uint8_t slot[16] = { 14, 12, 11, 13, 0, 8, 10, 9, 7, 6, 5, 4, 3, 2, 1, 0 };
    const uint8_t *c = (const uint8_t *)(uintptr_t)r->rip;
    c -= c[-2] == 0x74 ? 6 : 10;
    if (c[1] != 0x03)
        return 0;
    return ((const uint64_t *)r)[slot[(c[2] & 7) | (c[0] & 1) << 3]];        /* CF4: slot[1] */
}

void harden_report(const struct regs *r) {
    if (r->rip == (uint64_t)(uintptr_t)ssp_trap) {
        kputs("[ssp] stack overwritten in RIP=");
        kputhex(kaslr_unslide(r->rdi));
    } else if (cfi_trap(r->rip)) {
        kputs("[cfi] indirect call refused, target=");
        kputhex(kaslr_unslide(cfi_target(r)));
    } else {
#if SAN_UB
        ub_report(r->rip);
#endif
        return;
    }
    kputs("\r\n");
}

/* ---- smoke-harden -------------------------------------------------------- */

/* trap_try(what, arg) = trap_body(what, arg), or -1 when a trap ended it: the
 * fault latch resumes at trap_back, and what was on the stack is dropped. */
__asm__(".pushsection .text\n"
        ".type  trap_try,@function\n"
        "trap_try:\n"
        "  push %rbp\n  push %rbx\n  push %r12\n  push %r13\n  push %r14\n  push %r15\n"
        "  sub  $8, %rsp\n"
        "  mov  %rsp, trap_sp(%rip)\n"
        "  call trap_body\n"
        "  jmp  1f\n"
        "trap_back:\n"
        "  mov  trap_sp(%rip), %rsp\n"
        "  mov  %rdi, trap_rdi(%rip)\n"
        "  mov  %rax, trap_rax(%rip)\n"
        "  mov  $-1, %rax\n"
        "1:\n"
        "  add  $8, %rsp\n"
        "  pop  %r15\n  pop  %r14\n  pop  %r13\n  pop  %r12\n  pop  %rbx\n  pop  %rbp\n"
        "  ret\n"
        ".size  trap_try,.-trap_try\n"
        /* Stores the value that is there already. */
        "ssp_store:\n"
        "  mov  %rsi, (%rdi)\n"
        "ssp_store_end:\n"
        "  ret\n"
        ".popsection\n");
long trap_try(long what, long arg);
long trap_body(long what, long arg);
long cfi_victim(long f);
long ssp_victim(long over);
void ssp_store(uint64_t addr, uint64_t val);
extern char trap_back[], ssp_store_sym[] __asm__("ssp_store"), ssp_store_end[];
extern char __trap_test_lo[], __trap_test_hi[];      /* kernel.ld: TRAPS functions */
uint64_t trap_sp, trap_rdi, trap_rax;

#define TRAPS __attribute__((noinline, section(".text_trap_test")))

/* Looks for its own canary above its array, and says how many words below the
 * frame it is (0: there is none). With `over`, a loop then writes from the
 * start of the array to the end of the canary. */
TRAPS long ssp_victim(long over) {
    volatile uint8_t b[16];
    volatile uint64_t *frame = __builtin_frame_address(0);
    long at = 0;
    b[0] = 0;
    for (long i = 1; i <= 4 && !at; i++)
        if (frame[-i] == __stack_chk_guard && (uintptr_t)&frame[-i] > (uintptr_t)&b[15])
            at = i;
    if (at && over)
        for (uintptr_t p = (uintptr_t)b; p < (uintptr_t)&frame[-at] + 8; p++)
            *(volatile uint8_t *)p = 0xA5;
    return at;
}

typedef long (*cfi_fn)(long);
static volatile long g_cfi_ran;

static long cfi_same(long x) {
    g_cfi_ran = 1;
    return x + 1;
}

static void cfi_other(const char *s) {
    (void)s;
    g_cfi_ran = 1;
}

/* The only indirect call that the latch covers. */
TRAPS long cfi_victim(long f) {
    return ((cfi_fn)(uintptr_t)f)(41);
}

long trap_body(long what, long arg) {
#if SAN_UB
    if (what == 2)
        return ub_victim(arg);
#endif
    return what ? cfi_victim(arg) : ssp_victim(arg);
}

static void ssp_selftest(void) {
    kline k;
    uint32_t vec = 0;
    int hit = 0;

    uint64_t g = __stack_chk_guard;
    if (fault_expect_arm((uint64_t)(uintptr_t)ssp_store_sym, (uint64_t)(uintptr_t)ssp_store_end,
                         (uint64_t)(uintptr_t)ssp_store_end)) {
        ssp_store((uint64_t)(uintptr_t)&__stack_chk_guard, g);
        hit = fault_expect_taken(&vec, 0);
    }
    kline_init(&k);
    kline_s(&k, "PRADYOS_SSP_A fresh=");
    kline_d(&k, ((g ^ GUARD_IMAGE) & ~0xFF00ull) != 0);      /* not just the zero byte */
    kline_s(&k, " nul=");
    kline_d(&k, ((g >> 8) & 0xFF) == 0);
    kline_s(&k, " ro=");
    kline_d(&k, hit && vec == 14);
    kline_s(&k, g_ssp_src == ASLR_SRC_RDRAND ? " src=rdrand .\r\n" : " src=tsc .\r\n");
    kline_emit(&k);

    long found = trap_try(0, 0);              /* the same call without the overflow */
    hit = 0;
    vec = 0;
    if (fault_expect_arm((uint64_t)(uintptr_t)ssp_trap, (uint64_t)(uintptr_t)ssp_trap_end,
                         (uint64_t)(uintptr_t)trap_back)) {
        trap_rdi = 0;
        trap_try(0, 1);
        hit = fault_expect_taken(&vec, 0);
    }
    kline_init(&k);
    kline_s(&k, "PRADYOS_SSP_B found=");
    kline_d(&k, found > 0);
    kline_s(&k, " hit=");
    kline_d(&k, (uint64_t)hit);
    kline_s(&k, " vec=");
    kline_d(&k, vec);
    kline_s(&k, " who=");
    kline_d(&k, trap_rdi >= (uint64_t)(uintptr_t)__trap_test_lo &&
                trap_rdi < (uint64_t)(uintptr_t)__trap_test_hi);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

/* Calls `f`, which must be refused. Returns whether it was, by a ud2. */
static int cfi_try(long f, uint32_t *vec) {
    int hit = 0;
    *vec = 0;
    g_cfi_ran = 0;
    if (fault_expect_arm((uint64_t)(uintptr_t)__trap_test_lo, (uint64_t)(uintptr_t)__trap_test_hi,
                         (uint64_t)(uintptr_t)trap_back)) {
        trap_try(1, f);
        hit = fault_expect_taken(vec, 0);
    }
    return hit;
}

#if SAN_UB
int harden_ub_try(long what) {             /* DDR-1262: T1 to T5 */
    uint32_t vec = 0;
    int hit = 0;
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    if (fault_expect_arm((uint64_t)(uintptr_t)__trap_test_lo, (uint64_t)(uintptr_t)__trap_test_hi,
                         (uint64_t)(uintptr_t)trap_back)) {
        trap_try(2, what);
        hit = fault_expect_taken(&vec, 0);
    }
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");
    int k = hit && vec == 6 ? ub_trap_kind(fault_expect_rip()) : 0;
    return !hit ? 0 : k ? k : -1;
}
#endif

static void cfi_selftest(void) {
    kline k;
    uint32_t vec;

    kline_init(&k);
    kline_s(&k, "PRADYOS_CFI_C ok=");
    kline_d(&k, trap_try(1, (long)(uintptr_t)cfi_same) == 42);
    kline_s(&k, " .\r\n");
    kline_emit(&k);

    long f = (long)(uintptr_t)cfi_other;
    int hit = cfi_try(f, &vec);
    struct regs at = { .rip = hit ? fault_expect_rip() : 0, .rax = trap_rax };
    kline_init(&k);
    kline_s(&k, "PRADYOS_CFI_D hit=");
    kline_d(&k, (uint64_t)hit);
    kline_s(&k, " vec=");
    kline_d(&k, vec);
    kline_s(&k, " table=");
    kline_d(&k, hit && cfi_trap(at.rip));
    kline_s(&k, " who=");
    kline_d(&k, hit && cfi_target(&at) == (uint64_t)f);
    kline_s(&k, " ran=");
    kline_d(&k, (uint64_t)g_cfi_ran);
    kline_s(&k, " .\r\n");
    kline_emit(&k);

    /* Past the first instructions of a function with the right type. Without
     * the check this call would crash, so it is made only if D was refused. */
    hit = hit && cfi_try((long)(uintptr_t)cfi_same + 4, &vec);
    kline_init(&k);
    kline_s(&k, "PRADYOS_CFI_E hit=");
    kline_d(&k, (uint64_t)hit);
    kline_s(&k, " ran=");
    kline_d(&k, (uint64_t)g_cfi_ran);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

void harden_selftest(void) {
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    ssp_selftest();
    cfi_selftest();
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");
}
