/* tools/ci/fpuptr.c — do the kernel's save and load instructions keep the x87 pointers? (DDR-1250 F7)
 *
 * Runs on the build machine's processor, because QEMU writes zeros instead of the pointers. */
#include <cpuid.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "fpu_ops.h"

#define AT_FIP  8                   /* the 64-bit layout (Intel SDM vol. 1, table 10-2) */
#define AT_FDP 16

static uint8_t area[65536] __attribute__((aligned(64)));   /* XCR0 may have parts that PRADYOS does not use */
static uint8_t seen[512] __attribute__((aligned(16)));

/* 1.0 / 0.0 with the exception on and left pending: some processors keep the pointers only then. */
static uint64_t fault(const double *zero) {
    static const uint16_t cw = 0x037B;
    uint64_t at;
    __asm__ volatile("fninit\n\tfldcw %2\n\tfld1\n\t"
                     "1: fdivl %1\n\t"
                     "lea 1b(%%rip), %0" : "=r"(at) : "m"(*zero), "m"(cw) : "st", "st(1)");
    return at;
}

static int kept(void (*save)(void *), void (*load)(const void *), const char *name) {
    double zero = 0.0;
    uint64_t fip, fdp, at;
    memset(area, 0, sizeof area);
    memset(seen, 0, sizeof seen);
    at = fault(&zero);
    save(area);
    __asm__ volatile("fninit");
    load(area);
    __asm__ volatile("fxsave64 %0\n\tfninit" : "=m"(seen));
    memcpy(&fip, seen + AT_FIP, 8);
    memcpy(&fdp, seen + AT_FDP, 8);
    int ok = fip == at && fdp == (uint64_t)(uintptr_t)&zero && at >> 32 && fdp >> 32;
    printf("[fpu] F7 %s ok=%d . code %#lx, kept %#lx; data %#lx, kept %#lx\n", name, ok, (unsigned long)at,
           (unsigned long)fip, (unsigned long)(uintptr_t)&zero, (unsigned long)fdp);
    return ok;
}

int main(void) {
    unsigned a, b, c = 0, d;
    int ok = kept(fpu_op_fxsave, fpu_op_fxrstor, "fxsave");
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_OSXSAVE)) {
        printf("[fpu] F7 FAIL: this machine has no XSAVE, so half of the arm cannot run\n");
        return 1;
    }
    ok &= kept(fpu_op_xsave, fpu_op_xrstor, "xsave");
    return !ok;
}
