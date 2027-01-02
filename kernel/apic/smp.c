/* kernel/apic/smp.c — SMP bring-up: INIT-SIPI-SIPI, APs parked (ADR-029).
 *
 * The BSP copies the 16-bit trampoline (arch/x86_64/ap_boot.asm) to physical
 * 0x8000, fills its mailbox (kernel CR3, C entry, per-AP stack, cpu index),
 * and sends the MP-init sequence per Intel SDM vol. 3 §8.4: INIT, ~10 ms wait,
 * then two STARTUP IPIs (vector 0x08 -> 0x8000) ~200 µs apart. APs come up one
 * at a time (shared mailbox), announce under a spinlock, mark themselves
 * online, and park (cli/hlt) — no scheduler, no IRQs (ADR-016 stays valid).
 */
#include "san.h"
#include "smp.h"
#include "lapic.h"
#include "percpu.h"
#include "spinlock.h"
#include "vmm.h"
#include "tlb.h"          /* DDR-1177: tlb_cpu_ready */
#include "pmm.h"
#include "kheap.h"
#include "irq.h"
#include "io.h"
#include "console.h"
#include "tss.h"
#include "sched.h"
#include "syscall.h"
#include "cpu_mitigations.h"

extern void gdt_init(void);   /* arch/x86_64/cpu.asm — load the shared gdt64 */

#define TRAMP_PHYS    ((uint64_t)SMP_TRAMP)
#define OFF_MB_CR3    0xA0
#define OFF_MB_ENTRY  0xA8
#define OFF_MB_STACK  0xB0
#define OFF_MB_IDX    0xB8
#define OFF_MB_EFER   0xBC          /* DDR-757: EFER OR-mask (LME | NXE?) */

#define IPI_INIT      0x00004500u   /* INIT, assert, fixed dest              */
#define IPI_SIPI      0x00004600u   /* STARTUP, the vector is the page       */

extern const uint8_t ap_tramp_start[], ap_tramp_end[];

static volatile uint32_t g_online = 1;      /* the BSP */

/* DDR-1040: how many CPUs are running. The fault latch refuses to arm unless
 * this is 1 — a latch armed while an AP is live could swallow that AP's fault
 * instead of the probe's, and a swallowed fault resumes at an address that
 * means nothing to the CPU that took it. */
unsigned smp_online(void) { return (unsigned)g_online; }
/* DDR-963 §5: the private announce lock is gone; these sites now take the
 * shared console line lock from console.h, so an [smp] announce can no longer
 * be spliced by a printer that ACQUIRES that lock (the §3 partial case).
 *
 * DDR-970: not by every printer. The ring-3 trap printer uses
 * console_line_trylock() and deliberately prints anyway when the lock is held
 * (a blocking acquire there would turn a fault into a hang), so an exception
 * line can still splice an [smp] announce. The guarantee covers blocking
 * callers only. */

/* ~N ticks of PIT/APIC time (10 ms each); IF is on, so g_ticks advances. */
static void delay_ticks(uint64_t n) {
    uint64_t until = g_ticks + n;
    while (g_ticks < until)
        __asm__ volatile("pause");
}

/* ~200 µs: port-0x80 writes are the classic ~1 µs I/O delay. */
static void delay_200us(void) {
    for (int i = 0; i < 200; i++)
        io_wait();
}

/* C entry for a freshly long-moded AP (jumped to from the trampoline with its
 * cpu index in RDI and a private stack). Announce, mark online, park. */

/* DDR-1040: SMEP. CR4 bit 20 makes a ring-0 INSTRUCTION FETCH through a page
 * whose translation has U/S = user fault — the mitigation for the oldest
 * kernel-exploit primitive there is: corrupt a function pointer, aim it at a
 * page the attacker already owns in their own address space, and the kernel
 * executes it with full privilege. Nothing else here prevents that;
 * vmm_protect_kernel (DDR-757) audits the kernel's OWN PTEs and says nothing
 * about user ones.
 *
 * Safe by construction in this tree (DDR-1040 §3): stage2.asm builds the low
 * identity map with 0x83 and the higher half with 0x3 — U=0 at every level —
 * and VMM_USER_MIN >> 39 == 1, so every user mapping lives in PML4 slot 1,
 * disjoint from the identity map (slot 0) and the kernel (slot 511). No address
 * the kernel executes from can have U=1.
 *
 * CR4 is PER-CPU, so this runs on the BSP and again on every AP. Guarded on
 * CPUID: writing a reserved CR4 bit #GPs, and the default QEMU model does not
 * have SMEP. */
unsigned cpu_enable_smep(void) {
    uint32_t a = 0, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                             : "a"(7), "c"(0));
    unsigned have = (b & (1u << 7)) != 0;      /* CPUID.(7,0):EBX.SMEP */
    if (!have)
        return 0;                              /* bit 0 clear, bit 1 clear */

    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 20);                       /* CR4.SMEP */
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");

    /* Read it BACK. "I wrote the bit" and "the bit is set" are different
     * claims, and the gate asserts the second one. */
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    return 1u | ((cr4 & (1ull << 20)) ? 2u : 0u);
}

/* DDR-1041: SMAP. CR4 bit 21 makes a ring-0 DATA access through a user
 * translation fault unless EFLAGS.AC is set. uaccess.h's header comment has
 * always CLAIMED that copyin/copyout/copyinstr are the only places the kernel
 * dereferences a user pointer; SMAP is what turns that claim into something the
 * hardware checks, so a violation is a fault that names its own RIP rather than
 * a defect someone has to catch in review.
 *
 * The flag is read by uaccess_begin/uaccess_end, which must NOT emit stac/clac
 * on a CPU without SMAP — those instructions are #UD there, and the TCG default
 * does not have SMAP (DDR-1040 §2). It is written before any AP runs and only
 * ever set, so no ordering beyond a plain store is owed. */
volatile unsigned g_smap_on;            /* BSS: zero until enabled */

unsigned cpu_enable_smap(void) {
    uint32_t a = 0, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                             : "a"(7), "c"(0));
    unsigned have = (b & (1u << 20)) != 0;     /* CPUID.(7,0):EBX.SMAP */
    if (!have)
        return 0;

    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 21);                       /* CR4.SMAP */
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));

    /* Publish the flag only once the bit is actually set: uaccess_begin reads
     * it to decide whether stac is legal, and a flag set ahead of the bit would
     * be a lie in the one direction that faults. */
    unsigned on = (cr4 & (1ull << 21)) ? 1u : 0u;
    if (on) g_smap_on = 1;
    return 1u | (on << 1);
}

/* DDR-1044: MACHINE-CHECK (#MC, vector 18).
 *
 * MEASURED FIRST, and it is the whole reason this exists. With CR4.MCE clear,
 * a machine check does NOT raise #MC -- it takes the machine down. QEMU says so
 * in as many words when one is injected:
 *
 *     "CPU 0: MCE capability is not enabled, raising triple fault"
 *
 * and the serial log simply STOPS mid-boot: no panic, no banner, no registers,
 * nothing. On real hardware that is a box that dies silently on a memory or
 * cache fault with zero diagnostic. idt.c's panic path already knows vector 18
 * by name and already prints a full register dump; CR4.MCE is what makes that
 * path REACHABLE.
 *
 * SDM Vol.3 §15.8 initialisation order, and each step earns its place:
 *   1. CPUID.1:EDX.MCE (bit 7) must be set or CR4.MCE #GPs.
 *   2. CPUID.1:EDX.MCA (bit 14) gates the MCG and MCi bank MSRs -- without it
 *      the banks do not exist and rdmsr on them #GPs, so a CPU with MCE but
 *      no MCA gets the CR4 bit and no bank programming.
 *   3. MCG_CTL, if MCG_CAP.CTL_P, enables the reporting machinery globally.
 *   4. Per bank: CTL all-ones (report everything), then STATUS cleared -- a
 *      stale VAL bit left from firmware would make the first #MC report a fault
 *      that happened before this kernel booted.
 *   5. CR4.MCE last, so nothing can be delivered before the banks are sane.
 *
 * Per-CPU: CR4 and every MCi_* MSR are per-logical-processor, so every AP runs
 * this too (smp_ap_entry, beside cpu_enable_sse/smep/smap). */
#define MSR_IA32_MCG_CAP     0x179u
#define MSR_IA32_MCG_STATUS  0x17Au
#define MSR_IA32_MCG_CTL     0x17Bu
#define MSR_IA32_MC0_CTL     0x400u

/* Published so the #MC panic decode knows how many banks to walk. Written by
 * every CPU with the same value; BSS, so zero until the BSP runs. */
volatile uint32_t g_mce_report;

unsigned cpu_enable_mce(void) {
    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpu_cpuid(1, 0, &a, &b, &c, &d);
    unsigned have_mce = (d & (1u << 7)) != 0;      /* CPUID.1:EDX.MCE */
    unsigned have_mca = (d & (1u << 14)) != 0;     /* CPUID.1:EDX.MCA */
    if (!have_mce)
        return 0;

    unsigned banks = 0;
    if (have_mca) {
        uint64_t cap = cpu_rdmsr(MSR_IA32_MCG_CAP);
        banks = (unsigned)(cap & 0xFFu);
        if (cap & (1ull << 8))                      /* MCG_CAP.CTL_P */
            cpu_wrmsr(MSR_IA32_MCG_CTL, ~0ull);
        for (unsigned i = 0; i < banks; i++) {
            cpu_wrmsr(MSR_IA32_MC0_CTL + 4u * i, ~0ull);        /* MCi_CTL    */
            cpu_wrmsr(MSR_IA32_MC0_CTL + 4u * i + 1u, 0ull);    /* MCi_STATUS */
        }
    }

    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 6);                             /* CR4.MCE */
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));  /* read BACK, do not assume */

    unsigned rep = 1u | ((cr4 & (1ull << 6)) ? 2u : 0u) | (banks << 8);
    g_mce_report = rep;
    return rep;
}

/* DDR-1188 Amendment 1 A1-1: TSC skew, measured once per AP by a round trip,
 * not corrected (A1-1b: arm A is the acceptance test). The AP reads its TSC
 * (ta0) and posts a request; the BSP, waiting for this AP to come online,
 * answers with its own TSC (tb); the AP reads its TSC again (ta1) when the
 * answer arrives. Skew = (ta0 + ta1) / 2 - tb, with a bound of +-(ta1 - ta0) / 2.
 * 8 round trips; the one with the smallest round trip is kept. Cycles, not ns:
 * the TSC is not calibrated yet when the APs come up. */
static volatile uint64_t g_skew_req, g_skew_ack, g_skew_tb;
/* Ordered TSC reads (RDTSC is not serializing; Intel SDM): an LFENCE before
 * waits for earlier loads, an LFENCE after keeps later instructions from
 * starting first. The memory clobber stops the compiler moving the handshake's
 * loads and stores across the read. */
static inline uint64_t smp_rdtsc_then_fence(void) {          /* ta0 */
    uint32_t lo, hi;
    __asm__ volatile("rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
static inline uint64_t smp_fence_then_rdtsc(void) {          /* ta1 */
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
static inline uint64_t smp_fenced_rdtsc(void) {              /* tb */
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
/* BSP side, called from its wait-for-online loop: answer a pending request. */
static inline void smp_skew_answer(void) {
    uint64_t r = __atomic_load_n(&g_skew_req, __ATOMIC_ACQUIRE);
    if (r != __atomic_load_n(&g_skew_ack, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_skew_tb, smp_fenced_rdtsc(), __ATOMIC_RELAXED);
        __atomic_store_n(&g_skew_ack, r, __ATOMIC_RELEASE);
    }
}
static void smp_tsc_skew_report(uint32_t idx) {
    int64_t best_skew = 0;
    uint64_t best_rt = ~0ull;
    int got = 0;
    for (int i = 0; i < 8; i++) {
        uint64_t k = __atomic_load_n(&g_skew_req, __ATOMIC_RELAXED) + 1;
        uint64_t ta0 = smp_rdtsc_then_fence();
        __atomic_store_n(&g_skew_req, k, __ATOMIC_RELEASE);
        uint32_t spins = 0;
        while (__atomic_load_n(&g_skew_ack, __ATOMIC_ACQUIRE) != k && spins < 10000000u) {
            __asm__ volatile("pause");
            spins++;
        }
        uint64_t ta1 = smp_fence_then_rdtsc();
        if (__atomic_load_n(&g_skew_ack, __ATOMIC_ACQUIRE) != k)
            break;                              /* the BSP is not answering */
        uint64_t tb = __atomic_load_n(&g_skew_tb, __ATOMIC_RELAXED);
        uint64_t rt = ta1 - ta0;
        if (rt < best_rt) {
            best_rt = rt;
            best_skew = (int64_t)(ta0 + rt / 2 - tb);
        }
        got++;
    }
    kline k; kline_init(&k);
    kline_s(&k, "[time] tsc skew cpu=");
    kline_d(&k, idx);
    if (!got) {
        kline_s(&k, " unmeasured\r\n");
        kline_emit(&k);
        return;
    }
    kline_s(&k, " cyc=");
    if (best_skew < 0) {
        kline_s(&k, "-");
        kline_d(&k, (uint64_t)(-best_skew));
    } else {
        kline_d(&k, (uint64_t)best_skew);
    }
    kline_s(&k, " rt=");
    kline_d(&k, best_rt);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}

void smp_ap_entry(uint32_t idx);
void smp_ap_entry(uint32_t idx) {
    /* DDR-SMP-3c-cap-1 D3: leave the 3-entry trampoline GDT for the shared
     * gdt64 (user segments + per-CPU TSS descriptors) BEFORE setting the GS
     * base — gdt_init's gs selector reload zeroes it, exactly as the BSP does
     * (main.c gdt_init -> percpu_init_early). percpu_init_cpu's wrmsr then
     * installs this CPU's real GS base. */
    gdt_init();
    percpu_init_cpu(idx);          /* GS base: %gs state usable from here on */
    if (!cpu_features_ok(idx)) {   /* DDR-1260 P1: nothing has counted on it yet */
        this_cpu()->present = 0;
        for (;;) __asm__ volatile("cli; hlt");
    }
    /* DDR-1055: was console_line_lock()'d, which excludes only other holders
     * of that lock -- not kwrite, the ring-3 write(2) path. One kwrite does. */
    { kline k; kline_init(&k);
      kline_s(&k, "[smp] cpu ");
      kline_d(&k, idx);
      kline_s(&k, " up id=");
      kline_d(&k, lapic_apic_id_at(idx));
      kline_s(&k, "\r\n"); kline_emit(&k); }

    /* ADR-030 stage 1: exercise the freshly locked allocators from this CPU —
     * a PMM page and a slab object, allocated and returned — proving the lock
     * plumbing works off the BSP before this AP parks. */
    uint64_t page = pmm_alloc_page();
    void *obj = kmalloc(64);
    int ok = (page != 0) && (obj != 0);
    if (obj)  kfree(obj);
    if (page) pmm_free_page(page);
    { kline k; kline_init(&k);                       /* DDR-1055 */
      kline_s(&k, "[smp] cpu ");
      kline_d(&k, idx);
      kline_s(&k, ok ? " locks OK\r\n" : " locks FAIL\r\n");
      kline_emit(&k); }

    /* ADR-030 stage 2 (DDR-SMP-2): round-trip this CPU's identity (init'd above). */
    struct percpu *pc = this_cpu();
    { kline k; kline_init(&k);                       /* DDR-1055 */
      kline_s(&k, "[smp] cpu ");
      kline_d(&k, idx);
      kline_s(&k, pc && pc->cpu_idx == idx ? " percpu OK\r\n" : " percpu FAIL\r\n");
      kline_emit(&k); }

    /* ADR-031 cap-1: this CPU's own TSS + GDT descriptor + TR. RSP0 is a
     * placeholder (0) — unused until a ring-3 thread runs here (cap-4); it is
     * set per-thread via tss_set_rsp0 before any CPL3 entry. Prove TR loaded. */
    tss_init_cpu(idx, 0);
    uint16_t tr;
    __asm__ volatile("str %0" : "=r"(tr));
    { kline k; kline_init(&k);                       /* DDR-1055 */
      kline_s(&k, "[smp] cpu ");
      kline_d(&k, idx);
      kline_s(&k, tr == (uint16_t)(0x28 + idx * 0x10) ? " tss OK\r\n" : " tss FAIL\r\n");
      kline_emit(&k); }
    smp_tsc_skew_report(idx);                        /* DDR-1188 A1-1 */
    __atomic_add_fetch(&g_online, 1, __ATOMIC_SEQ_CST);

    /* ADR-031 cap-2b: leave the park loop and JOIN THE SCHEDULER. Load this AP's
     * IDT + enable its LAPIC (wake IPI now, timer in cap-3), then enter the
     * scheduler idle loop — which also drains the directed mailbox (smp_run_on),
     * so smoke-smpjob / smoke-crosswake keep working. Never returns. CPL0->CPL0
     * interrupts still use this stack; ring-3 on APs (needing TSS.RSP0) is cap-4. */
    void idt_load_ap(void);        /* kernel/idt.c — APs boot with a stale IDTR */
    idt_load_ap();
    lapic_ap_enable();
    tlb_cpu_ready();               /* DDR-1177: IDT + LAPIC up -> shootdown target */
    lapic_timer_ap_arm();          /* cap-3: this AP's own 100Hz preemption tick */
    /* cap-4: ring 3 runs here now — arm the PER-CPU machine state the BSP set
     * for itself in kmain (the trampoline only does PAE+LME): SSE (CR0/CR4 —
     * musl uses XMM; #UD without), EFER.NXE (W^X NX pages fault RSVD without),
     * and the SYSCALL MSRs (EFER.SCE + STAR/LSTAR/SFMASK; #UD without). */
    cpu_enable_sse();
    cpu_enable_smep();      /* DDR-1040: CR4 is per-CPU; the BSP set its own in kmain */
    cpu_enable_smap();      /* DDR-1041: likewise per-CPU */
    cpu_enable_umip();      /* DDR-1260 P1; CF11: delete */
    cpu_enable_mce();       /* DDR-1044: CR4.MCE + the MCA banks, also per-CPU */
    vmm_enable_nxe_ap();
    syscall_init_ap();
    sched_ap_enter();
}

/* Post fn to an AP's mailbox and wake it (BSP-side, single producer). Returns
 * 0, or -1 if the slot is busy / the CPU is absent (DDR-SMP-3c-alpha). */
int smp_run_on(uint32_t cpu_idx, void (*fn)(void)) {
    struct percpu *pc = percpu_get(cpu_idx);
    if (!pc || !pc->present || __atomic_load_n(&pc->job, __ATOMIC_ACQUIRE))
        return -1;
    __atomic_store_n(&pc->job, fn, __ATOMIC_RELEASE);
    lapic_send_ipi(pc->apic_id, LAPIC_WAKE_VECTOR);   /* fixed delivery, edge */
    return 0;
}

/* cap-2b: nudge every online AP to reschedule — breaks its idle-loop hlt so it
 * walks the ready ring and picks up newly-created work. Reuses the wake IPI
 * (vector 49; its ISR just EOIs). */
void smp_resched_all(void) {
    for (unsigned i = 0; i < PERCPU_MAX; i++) {
        struct percpu *pc = percpu_get(i);
        if (pc && pc->present && !pc->is_bsp)
            lapic_send_ipi(pc->apic_id, LAPIC_WAKE_VECTOR);
    }
}

/* rq-3: directed reschedule kick — wake ONE specific (idle) CPU so it steals a
 * freshly-enqueued thread immediately instead of on its next timer tick. */
volatile uint64_t g_resched_ipis;
int smp_resched_one(uint32_t cpu_idx) {
    struct percpu *pc = percpu_get(cpu_idx);
    if (pc && pc->present && !pc->is_bsp) {
        __atomic_add_fetch(&g_resched_ipis, 1, __ATOMIC_RELAXED);
        lapic_send_ipi(pc->apic_id, LAPIC_WAKE_VECTOR);
        return 1;
    }
    /* DDR-1014: the BSP is deliberately never kicked here, and that silence used
     * to be indistinguishable from a delivered IPI at the call site. Report it. */
    return 0;
}

/* 1 when the AP has drained its mailbox (job finished). */
int smp_job_done(uint32_t cpu_idx) {
    struct percpu *pc = percpu_get(cpu_idx);
    return pc && !__atomic_load_n(&pc->job, __ATOMIC_ACQUIRE);
}

/* DDR-1106: per-AP kernel-stack base, written by smp_start_aps before each
 * SIPI and read once by that AP's own init_idle. The allocation is
 * pmm_alloc_pages(2) -- an ORDER, not a count (pmm.h:23), so the block is
 * 2^2 = 4 pages = 16,384 B = sched.c's STACK_SIZE exactly, which is what lets
 * DDR-1105's window arithmetic cover an idle thread with no new constant and no
 * per-thread size field. BSS, so no initialiser is owed. */
static uint64_t g_ap_stack_base[PERCPU_MAX];

/* Base of the kernel stack AP `idx` is running on, or 0 if unknown. Zero is the
 * SAFE answer and keeps DDR-1105's pre-1106 behaviour for that thread (the check
 * skips), so an out-of-range index degrades to "not covered" rather than to a
 * window derived from a bogus base. */
uint64_t smp_ap_stack_base(unsigned idx) {
    return (idx < PERCPU_MAX) ? g_ap_stack_base[idx] : 0;
}

/* Stage the trampoline at 0x8000 (low conventional RAM, reserved by construction
 * -- the kernel lives at 0x400000 since DDR-733): whoever starts there, an AP
 * after a SIPI or the boot CPU after a suspend (DDR-1243), calls entry(idx). */
void smp_trampoline(uint32_t idx, void (*entry)(uint32_t), uint64_t stack_top) {
    uint64_t tlen = (uint64_t)((uintptr_t)ap_tramp_end - (uintptr_t)ap_tramp_start);
    volatile uint8_t *tramp = (volatile uint8_t *)(uintptr_t)TRAMP_PHYS;
    for (uint64_t i = 0; i < tlen; i++)
        tramp[i] = ap_tramp_start[i];
    *(volatile uint64_t *)(uintptr_t)(TRAMP_PHYS + OFF_MB_CR3)   = vmm_kernel_cr3();
    *(volatile uint64_t *)(uintptr_t)(TRAMP_PHYS + OFF_MB_ENTRY) = (uint64_t)(uintptr_t)entry;
    *(volatile uint64_t *)(uintptr_t)(TRAMP_PHYS + OFF_MB_STACK) = stack_top;
    *(volatile uint32_t *)(uintptr_t)(TRAMP_PHYS + OFF_MB_IDX)   = idx;
    /* DDR-757: LME always; add NXE (bit 11) when the kernel enabled NX, so the
     * CPU arms NXE BEFORE paging — the higher-half kernel-data pages carry NX
     * and would RSVD-#PF if touched with NXE clear. */
    *(volatile uint32_t *)(uintptr_t)(TRAMP_PHYS + OFF_MB_EFER)  =
        0x100u | (vmm_nx_enabled() ? 0x800u : 0u);
}

/* Interrupts must be on: the wait counts ticks. */
void smp_send_init(uint32_t apic_id) {
    lapic_send_ipi(apic_id, IPI_INIT);
    delay_ticks(2);                                   /* >= 10 ms after INIT */
}

void smp_send_startup(uint32_t apic_id, uint32_t at, const volatile uint32_t *up) {
    uint32_t before = *up;
    lapic_send_ipi(apic_id, IPI_SIPI | at >> 12);
    delay_200us();
    if (*up == before) {                              /* SDM: second SIPI if needed */
        lapic_send_ipi(apic_id, IPI_SIPI | at >> 12);
        delay_200us();
    }
}

void smp_start_aps(void) {
    unsigned total = lapic_cpu_count();
    if (total < 2) {
        kputs("[smp] cpus online=1/1\r\n");
        return;
    }

    uint32_t bsp = lapic_id();
    for (unsigned i = 0; i < total; i++) {
        uint32_t id = lapic_apic_id_at(i);
        if (id == bsp)
            continue;
        uint64_t stack = pmm_alloc_pages(2);          /* 16 KiB AP stack */
        san_written((void *)(uintptr_t)stack, 4 * PAGE_SIZE);
        if (!stack) {
            kputs("[smp] no AP stack\r\n");
            break;
        }
        /* DDR-1106: record the base BEFORE the SIPI. init_idle runs later, on
         * the AP itself (sched_ap_enter), where the allocation is out of scope —
         * so the base has to travel, and this array is how. Keyed on `i`, the
         * same index written into OFF_MB_IDX and read back as percpu.cpu_idx,
         * so the AP reads its own entry and not a neighbour's.
         *
         * DERIVING it on the AP as `rsp & ~(STACK_SIZE - 1)` was considered and
         * REFUSED (DDR-1106 sec.3): that is correct only if a buddy order-2 block
         * is 16 KiB-aligned, which nothing in this tree states, asserts or
         * tests, and a future allocator change would silently reintroduce false
         * positives on the hottest path. Carry it explicitly. */
        if (i < PERCPU_MAX)
            g_ap_stack_base[i] = stack;
        uint32_t before = g_online;
        smp_trampoline(i, smp_ap_entry, stack + 4 * PAGE_SIZE);
        smp_send_init(id);
        smp_send_startup(id, SMP_TRAMP, &g_online);
        uint64_t deadline = g_ticks + 100;            /* <= 1 s to come online */
        while (g_online == before && g_ticks < deadline) {
            smp_skew_answer();                  /* DDR-1188 A1-1 */
            __asm__ volatile("pause");
        }
        if (g_online == before) {
            kputs("[smp] cpu timed out id=");
            kputdec(id);
            kputs("\r\n");
        }
    }

    { kline k; kline_init(&k);                       /* DDR-1055 */
      kline_s(&k, "[smp] cpus online=");
      kline_d(&k, g_online);
      kline_c(&k, '/');
      kline_d(&k, total);
      kline_s(&k, "\r\n"); kline_emit(&k); }
}
