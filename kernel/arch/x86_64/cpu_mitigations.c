/* kernel/arch/x86_64/cpu_mitigations.c — enable available CPU speculative-
 * execution mitigations (IMP-A). Defense-in-depth: where the CPU advertises the
 * controls (CPUID.7.0:EDX), turn on IBRS/STIBP/SSBD via IA32_SPEC_CTRL and fire
 * an IBPB barrier once. QEMU's default TCG CPU advertises none of these bits, so
 * the function reports all-zero and writes no MSR — the gate just checks the
 * "[cpu] mitigations:" line is printed. */
#include "cpu_mitigations.h"
#include "console.h"

#define MSR_IA32_ARCH_CAPABILITIES 0x10Au   /* bit0 RDCL_NO, bit5 MDS_NO */

/* DDR-1140 sec.1: name whether THIS CPU is exposed to Meltdown and MDS, beside
 * the fact that this kernel has no KPTI (kpti=0 is a literal on purpose: the
 * line exists to make that absence visible in every boot log). READ-ONLY --
 * it writes no MSR -- and rdmsr 0x10A is issued ONLY when CPUID.7.0:EDX bit 29
 * says IA32_ARCH_CAPABILITIES exists, since a blind rdmsr on a CPU without it
 * raises #GP (the same discipline the SPEC_CTRL write below follows).
 *
 * Classification is the rule Linux uses: AMD/Hygon are not affected; an Intel
 * CPU that does not enumerate ARCH_CAPABILITIES predates the fixes and is
 * treated as exposed; otherwise RDCL_NO / MDS_NO decide. Any other vendor is
 * "unknown" rather than a guess. Under TCG this describes the EMULATED CPU,
 * which is exactly what smoke-cpuexposure varies. One kline (DDR-1055). */
static void cpu_exposure_report(void) {
    uint32_t eax, ebx, ecx, edx, max;
    const char *vendor = "other", *meltdown = "unknown", *mds = "unknown";
    int archcap = 0;
    uint64_t caps = 0;

    cpu_cpuid(0, 0, &max, &ebx, &ecx, &edx);
    /* vendor string is EBX,EDX,ECX: "Genu" "ineI" "ntel" */
    if (ebx == 0x756E6547u && edx == 0x49656E69u && ecx == 0x6C65746Eu)
        vendor = "intel";
    else if ((ebx == 0x68747541u && edx == 0x69746E65u && ecx == 0x444D4163u) ||  /* AuthenticAMD */
             (ebx == 0x6F677948u && edx == 0x6E65476Eu && ecx == 0x656E6975u))    /* HygonGenuine */
        vendor = "amd";

    if (max >= 7) {
        cpu_cpuid(7, 0, &eax, &ebx, &ecx, &edx);
        archcap = (int)((edx >> 29) & 1u);
    }
    if (archcap)
        caps = cpu_rdmsr(MSR_IA32_ARCH_CAPABILITIES);

    if (vendor[0] == 'a') {
        meltdown = "no"; mds = "no";
    } else if (vendor[0] == 'i') {
        meltdown = (archcap && (caps & 1u))         ? "no" : "yes";
        mds      = (archcap && (caps & (1u << 5)))  ? "no" : "yes";
    }

    kline k;
    kline_init(&k);
    kline_s(&k, "[cpu] exposure: vendor=");  kline_s(&k, vendor);
    kline_s(&k, " archcap=");                kline_d(&k, (uint64_t)archcap);
    kline_s(&k, " meltdown=");               kline_s(&k, meltdown);
    kline_s(&k, " mds=");                    kline_s(&k, mds);
    kline_s(&k, " kpti=0\r\n");
    kline_emit(&k);
}

static const struct { char name[9]; uint8_t leaf, reg, bit; } cpu_feat[] = {   /* reg: 1 EBX, 2 ECX, 3 EDX */
    { "nx",     0x81, 3, 20 }, { "smep",  7, 1, 7 }, { "smap", 7, 1, 20 }, { "umip",     7, 2, 2 },
    { "erms",   7,    1, 9 },  { "fsgsbase", 7, 1, 0 }, { "xsave", 1, 2, 26 }, { "rdrand", 1, 2, 30 },
    { "rdseed", 7,    1, 18 }, { "la57",  7, 2, 16 },
};
#define CPU_FEATS (sizeof cpu_feat / sizeof cpu_feat[0])
static uint32_t g_cpu_bits;

static uint32_t cpu_bits(void) {
    uint32_t bits = 0, r[4], top;
    for (unsigned i = 0; i < CPU_FEATS; i++) {
        uint32_t leaf = cpu_feat[i].leaf == 0x81 ? 0x80000001u : cpu_feat[i].leaf;
        cpu_cpuid(leaf & 0x80000000u, 0, &top, &r[1], &r[2], &r[3]);
        if (top < leaf) continue;
        cpu_cpuid(leaf, 0, &r[0], &r[1], &r[2], &r[3]);
        bits |= (r[cpu_feat[i].reg] >> cpu_feat[i].bit & 1u) << i;          /* CF13: | (i == 2) */
    }
    return bits;
}

static void cpu_names(kline *k, uint32_t bits) {
    for (unsigned i = 0; i < CPU_FEATS; i++)
        if (bits >> i & 1u) {
            kline_c(k, ' ');
            kline_s(k, cpu_feat[i].name);
        }
}

void cpu_features_init(void) {
    uint32_t a, v[4] = { 0 }, x;
    kline k;
    cpu_cpuid(0, 0, &a, &v[0], &v[2], &v[1]);
    cpu_cpuid(1, 0, &a, &x, &x, &x);
    x = a >> 8 & 15u;
    if (x == 15u) x += a >> 20 & 255u;
    g_cpu_bits = cpu_bits();
    kline_init(&k);
    kline_s(&k, "[cpu] family=");
    kline_d(&k, x);
    kline_s(&k, " vendor=");
    kline_s(&k, (const char *)v);
    kline_s(&k, " has");
    cpu_names(&k, g_cpu_bits);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

int cpu_features_ok(uint32_t idx) {
    uint32_t less = g_cpu_bits & ~cpu_bits();                               /* CF14: | (idx == 1) */
    kline k;
    if (!less) return 1;
    kline_init(&k);
    kline_s(&k, "[cpu] cpu ");
    kline_d(&k, idx);
    kline_s(&k, " is not used, it lacks");
    cpu_names(&k, less);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
    return 0;
}

/* Without UMIP a program may execute SIDT and SGDT and gets a kernel address. */
void cpu_enable_umip(void) {
    uint64_t cr4;
    if (!(g_cpu_bits & CPU_UMIP)) return;                                   /* CF12: return */
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4 | 1ull << 11) : "memory");
}

void cpu_mitigations_init(void) {
    uint32_t eax, ebx, ecx, edx;
    int ibrs = 0, stibp = 0, ssbd = 0, ibpb = 0;

    cpu_cpuid(0, 0, &eax, &ebx, &ecx, &edx);        /* EAX = max standard leaf */
    if (eax >= 7) {
        cpu_cpuid(7, 0, &eax, &ebx, &ecx, &edx);    /* structured ext features */
        ibrs  = (int)((edx >> 26) & 1u);            /* IBRS/IBPB (IA32_SPEC_CTRL) */
        stibp = (int)((edx >> 27) & 1u);
        ssbd  = (int)((edx >> 31) & 1u);
        ibpb  = ibrs;                               /* IBPB is gated by the same bit 26 */
    }

    /* IA32_SPEC_CTRL exists iff any of IBRS/STIBP/SSBD is advertised; only then
     * is it safe to write (a blind wrmsr on an unsupporting CPU would #GP). */
    if (ibrs || stibp || ssbd) {
        uint64_t spec = (uint64_t)ibrs
                      | ((uint64_t)stibp << 1)
                      | ((uint64_t)ssbd  << 2);
        cpu_wrmsr(MSR_IA32_SPEC_CTRL, spec);
    }
    if (ibpb)
        cpu_wrmsr(MSR_IA32_PRED_CMD, 1ull);         /* flush indirect predictors */

    cpu_exposure_report();

    kputs("[cpu] mitigations: IBRS=");
    kputdec((uint64_t)ibrs);
    kputs(" STIBP=");
    kputdec((uint64_t)stibp);
    kputs(" SSBD=");
    kputdec((uint64_t)ssbd);
    kputs(" IBPB=");
    kputdec((uint64_t)ibpb);
    kputs("\r\n");
}

/* Enable x87 + SSE so ring-3 C code can run (PROC-D, ADR-023 §D8). The x86_64
 * SysV ABI uses XMM registers (e.g. the variadic prologue of printf), which
 * #UD without CR4.OSFXSR. The kernel itself is built -mgeneral-regs-only and
 * never touches the FPU/XMM. NOTE: this does NOT save/restore FPU+XMM state on
 * context switch, so it is correct only while at most ONE thread uses the FPU at
 * a time (true today: only musl-linked C programs do, and they run one at a
 * time). Concurrent C processes (5d+) require per-thread FXSAVE/FXRSTOR — see
 * ADR-023 §D8 deferral. */
void cpu_enable_sse(void) {
    uint64_t cr0, cr4;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~(1ull << 2);                 /* CR0.EM = 0: no x87 emulation trap   */
    cr0 |=  (1ull << 1);                 /* CR0.MP = 1: monitor coprocessor     */
    /* DDR-1126: CR0.WP = 1. Without it the R/W bit in a PTE is ADVISORY FOR
     * CPL 0, so vmm_protect_kernel()'s `e &= ~VMM_RW` over .text and .rodata
     * bought nothing against ring 0 — DDR-1125 measured the audit printing
     * "[wx] kernel W^X OK" and a ring-0 write to a page that loop had just
     * stamped completing on the very next line. The NX half was always real
     * (EFER.NXE + PTE bit 63, independent of WP); this is the other half.
     *
     * Unconditional, unlike NX: WP is architectural on every x86 from the 486
     * onward, with no CPUID feature bit to probe and no MSR to enable, so there
     * is nothing here to gate on (contrast vmm.c:34, which must probe
     * CPUID 8000_0001h EDX[20] before touching EFER.NXE).
     *
     * HERE rather than in vmm_protect_kernel() because CR0 is PER-CPU and this
     * function is the one site both paths already run: the BSP at main.c:4001
     * and every AP at smp.c:276 — and it already does a CR0 read-modify-write,
     * so the cost is zero instructions. It must precede vmm_protect_kernel(),
     * and does (4001 < 4006).
     *
     * It ESTABLISHES the value rather than inheriting it, which matters across
     * the two boot paths: stage2.asm never touches bit 16, so the BIOS path
     * took the architectural reset value (0x60000010, bit 16 clear), while
     * boot/uefi/loader.c contains no CR0 reference at all, so the UEFI path took
     * whatever firmware left — and UEFI does not pin WP. Two arms of one ISO
     * that need not have agreed (§INV.13's class, in the form where the property
     * was implemented in NEITHER path). Setting it here makes that moot. */
    cr0 |=  (1ull << 16);                /* CR0.WP = 1: enforce PTE R/W in ring 0 */
    __asm__ volatile("mov %0, %%cr0" :: "r"(cr0) : "memory");
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 9) | (1ull << 10);   /* CR4.OSFXSR | CR4.OSXMMEXCPT          */
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");
}
