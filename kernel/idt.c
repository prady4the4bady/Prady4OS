/* kernel/idt.c
 * NEXUS — IDT setup and the CPU-exception dispatcher / panic handler (Phase 2a).
 *
 * idt_init() fills vectors 0..31 with the assembly stubs (arch/x86_64/isr.asm)
 * and loads the IDT. isr_dispatch() is the C side: #BP (vector 3) is treated as
 * a recoverable self-test (prints and returns); every other exception is a
 * kernel panic — it prints the component, the fault, a full register dump, CR2
 * for page faults, and a frame-pointer backtrace, then halts cleanly.
 */
#include "kreloc.h"     /* DDR-1179 A2: kaslr_unslide for printed RIPs */
#include "console.h"
#include "io.h"
#include "irq.h"
#include "sched.h"
#include "vdso_page.h"
#include "vmm_cow.h"
#include "vmm.h"          /* ADR-038: vmm_stack_fault + USER_STACK_* range */
#include "harden.h"       /* DDR-1232: which check a ud2 belongs to */
#include "swap.h"         /* DDR-1190: the swap-in fault */
#include "uaccess.h"    /* copyin — dump the bytes actually executing at a fault */
#include "mm.h"         /* DDR-1181 §3.3: mm_lock in the fault resolvers */
#include "regs.h"
#include "signal.h"
#include "ps2kbd.h"
#include "lapic.h"
#include "fault_expect.h"  /* DDR-1040: the one-shot expected-fault latch */
#include "cpu_mitigations.h"  /* DDR-1044: cpu_rdmsr for the #MC bank decode */
#include "lock_stat.h"        /* DDR-1047: contended-lock dump on [apfreeze] */
#include "virtio_blk.h"       /* DDR-1138: compl_lock owner dump on [apfreeze] */
#include "touch.h"
#include "keyhelp.h"             /* DDR-1245: a finger that rests */
#include "xhci.h"              /* DDR-1167: USB HID keyboard poll */
#include "tlb.h"               /* DDR-1177: TLB shootdown IPI */
#include <stdint.h>

struct idt_entry {
    uint16_t off_lo;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t off_mid;
    uint32_t off_hi;
    uint32_t zero;
} __attribute__((packed));

struct idtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

extern void *isr_stub_table[];          /* 64 stub addresses (vectors 0..63), from isr.asm */
extern void isr_stub_240(void);         /* DDR-1177: TLB_SHOOT_VECTOR (0xF0), from isr.asm */
extern void idt_load(struct idtr *ptr); /* from cpu.asm */

static struct idt_entry idt[256];

static const char *const exc_name[32] = {
    "#DE divide error", "#DB debug", "NMI", "#BP breakpoint",
    "#OF overflow", "#BR bound range", "#UD invalid opcode", "#NM device n/a",
    "#DF double fault", "coprocessor overrun", "#TS invalid TSS", "#NP segment n/p",
    "#SS stack fault", "#GP general protection", "#PF page fault", "reserved",
    "#MF x87 fp", "#AC alignment", "#MC machine check", "#XM SIMD fp",
    "#VE virtualization", "#CP control protection", "reserved", "reserved",
    "reserved", "reserved", "reserved", "reserved",
    "#HV hypervisor", "#VC vmm comm", "#SX security", "reserved"
};

static inline uint64_t read_cr2(void) {
    uint64_t v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

static void set_gate(int v, void *handler) {
    uint64_t a = (uint64_t)handler;
    idt[v].off_lo    = (uint16_t)(a & 0xFFFF);
    idt[v].selector  = 0x08;            /* kernel code selector (cpu.asm GDT) */
    idt[v].ist       = 0;
    idt[v].type_attr = 0x8E;            /* present, DPL0, 64-bit interrupt gate */
    idt[v].off_mid   = (uint16_t)((a >> 16) & 0xFFFF);
    idt[v].off_hi    = (uint32_t)((a >> 32) & 0xFFFFFFFF);
    idt[v].zero      = 0;
}

static struct idtr g_idtr;

void idt_init(void) {
    for (int i = 0; i < 64; i++)   /* 0..31 exc, 32..47 IRQs, 48 APIC timer,
                                    * 49 wake IPI, 50..63 MSI-X (DDR-714C1/C2;
                                    * DDR-771 extended the window to 63) */
        set_gate(i, isr_stub_table[i]);
    set_gate(TLB_SHOOT_VECTOR, (void *)isr_stub_240);   /* DDR-1177 §3.2 */

    g_idtr.limit = (uint16_t)(sizeof(idt) - 1);
    g_idtr.base  = (uint64_t)&idt;
    idt_load(&g_idtr);
}

/* Load the (already-built) kernel IDT on an AP (DDR-SMP-3c-alpha): the
 * trampoline reaches long mode with the real-mode IDTR leftover, so the first
 * interrupt on an AP would triple-fault without this. */
void idt_load_ap(void) {
    idt_load(&g_idtr);
}

/* DDR-979 §6: panic-printer arbitration. g_panic_claimed is the one-winner
 * latch; g_panic_extra counts CPUs that panicked while the winner was printing
 * and therefore stayed silent. Both are read by the heartbeat. */
uint32_t g_panic_claimed;
uint64_t g_panic_extra;

/* DDR-1019. The one-winner latch above has NO LIVENESS GUARANTEE: it is claimed
 * with a CAS before the dump and never released, and losers print nothing by
 * design. So if the winner stalls before or during its dump, the machine emits
 * NO panic output at all, every later panic is silenced, and the only visible
 * symptom is CPUs frozen in the loser's `cli; hlt` -- which is read as an
 * `[apfreeze]` scheduler defect. That is exactly what a CI capture on 6894062
 * (shard 9, smoke-blkmq-trace) showed: panics_silent=1 from the first heartbeat,
 * no banner for a further 1000 ticks, and an [apfreeze] whose RIP resolves to
 * the halt loop below.
 *
 * These two do not change the panic path's behaviour; they make the NEXT
 * occurrence say what happened.
 *
 *  - g_panic_stage: how far the winner got. 0 = claimed but printed nothing.
 *  - g_panic_loser_*: what the FIRST loser was, recorded rather than printed --
 *    printing from a loser would reintroduce the interleaving DDR-979 §6
 *    removed, which is the whole reason losers are silent.
 */
uint64_t g_panic_stage;
uint32_t g_panic_loser_taken;
uint32_t g_panic_loser_cpu;
uint32_t g_panic_loser_vec;
uint64_t g_panic_loser_rip;

static void dump_line(const char *label, uint64_t v) {
    kputs(label);
    kputhex(v);
    kputs("\r\n");
}

/* Registerable handlers for IRQ 2..15 (device drivers, e.g. virtio). PCI INTx is
 * level-triggered and frequently SHARED (several virtio devices on one line), so
 * each line holds a small chain of handlers — each driver's handler reads its own
 * device's ISR (read-to-clear) and acts only on its own interrupt. Registration
 * is idempotent so a driver registered on the same line N times occupies 1 slot.
 * irq_handler_fn + irq_register are declared in irq.h. */
#define IRQ_MAX_HANDLERS 4
static irq_handler_fn irq_handlers[16][IRQ_MAX_HANDLERS];

/* MSI-X vectors 50..63 (DDR-714C1/C2, DDR-771): one handler per vector —
 * message-signaled interrupts are never shared, so no chain. EOI is LAPIC-only
 * (edge). 54 virtio-net, 55 virtio-input, 56..63 virtio-blk 0..7 (DDR-771).
 * 50..53 unused since the block window was relocated to 56..63. */
#define MSIX_VEC_BASE  50
#define MSIX_VEC_COUNT 14
static irq_handler_fn msix_handlers[MSIX_VEC_COUNT];

void msix_register(unsigned vector, irq_handler_fn fn) {
    if (vector >= MSIX_VEC_BASE && vector < MSIX_VEC_BASE + MSIX_VEC_COUNT)
        msix_handlers[vector - MSIX_VEC_BASE] = fn;
}

void audio_tick(void);      /* kernel/syscall/sys_audio.c (DDR-1241) */
void net_poll_tick(void);   /* NET-B: lwip-port/pradyos_net.h (driven from the PIT) */
void virtio_blk_watchdog(void);  /* DDR-776: name a stuck blk request (B#3 diag) */

void irq_register(unsigned irq, irq_handler_fn fn) {
    if (irq >= 16)
        return;
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (irq_handlers[irq][i] == fn)     /* already registered on this line */
            return;
        if (!irq_handlers[irq][i]) {
            irq_handlers[irq][i] = fn;
            return;
        }
    }
}

/* The 100 Hz tick body, shared by the PIT (IRQ0) and APIC-timer (vector 48)
 * paths (DDR-714): global ticks, vDSO wall clock, preemption, lwIP timers, and
 * ring-3 signal delivery. The caller EOIs FIRST — sched_tick may switch away. */
/* DDR-889: g_ticks is `volatile uint64_t` (irq.c:5). `volatile` orders the
 * access but does NOT make a read-modify-write atomic, so two CPUs entering
 * timer_tick concurrently can both read N, both write N+1, and both match
 * (g_ticks % 500) == 0 — printing one heartbeat twice and LOSING a tick.
 * Measured in CI run 31843212987: of 12 [hb] lines, t=7500 and t=11000 each
 * appeared twice. A lost increment makes every g_ticks deadline run long, drifts
 * the vDSO wall clock slow, and can skip the %100 (blk watchdog) and %10 (lwIP)
 * arms outright. RELAXED is sufficient: this is a counter, and nothing infers
 * the ordering of other memory from its value. */
_Static_assert(sizeof(g_ticks) == 8, "DDR-889: g_ticks must stay 8 bytes (lock-free atomic add)");

/* DDR-981 — the AP-freeze probe (B#3 / OPEN-2 root cause).
 *
 * DDR-977 established the mechanism — an AP stops taking its own LAPIC timer
 * interrupt, permanently, inside the first ~3 s — but not the cause, and named
 * four candidates that need different fixes: a cli region that never restores
 * flags, a fault handler that never returns, a masked/reprogrammed timer LVT,
 * and a LAPIC that no longer delivers. §NON-NEGOTIABLE 3 forbids fixing the
 * first without the second, so this measures rather than repairs.
 *
 * Detector: a present non-BSP CPU whose own tick counter is unchanged across a
 * whole 500-tick heartbeat window is not being interrupted (a healthy AP gains
 * ~500). Latch fires ONCE per boot: one NMI, one dump, no storm.
 *
 * Cost on a healthy boot: this compare loop, once per 5 s, and nothing else —
 * no UART output at all. That is the property DDR-980 removed the cputicks
 * heartbeat for lacking: its cost was ~30 characters of slow UART inside the
 * timer ISR on EVERY heartbeat, heavy enough (per DDR-947, 2/12 -> 9/14) to
 * move the timing it was measuring. This prints only after a CPU has already
 * frozen, which is the same failure-path-only discipline as DDR-977 §6.
 *
 * Called from timer_tick AFTER console_line_unlock, never inside it: the print
 * arm takes the line lock itself. */
static void ap_freeze_probe(void) {
    enum { DUMP_SHOTS = 4 };              /* bounded: 4 NMIs per boot, no storm */
    static uint64_t s_prev[PERCPU_MAX];   /* each AP's tick count last window */
    static uint8_t  s_seen[PERCPU_MAX];   /* 1 once s_prev[i] is a real sample */
    static int      s_victim = -1;        /* the one CPU we sample, once chosen */
    static unsigned s_shots;              /* how many NMIs sent so far */
    static int      s_lockstat_done;      /* DDR-1047: dump the lock table once */
    /* DDR-1138 sec.2.2: one NMI per OTHER frozen CPU, once per boot. The
     * victim keeps its 4-shot budget; a peer gets exactly one sample, so the
     * CPU that froze FIRST but was not latched (DDR-1137 sec.3.2, both vblk
     * captures) finally has its RIP read. Bounded at PERCPU_MAX per boot. */
    static uint8_t  s_peer_done[PERCPU_MAX];

    /* Relay arm first, so a dump armed last window is printed even if a second
     * CPU freezes in this one. The AP release-stored 2; pair with an acquire. */
    for (uint32_t i = 0; i < PERCPU_MAX; i++) {
        struct percpu *pc = percpu_get(i);
        if (!pc || __atomic_load_n(&pc->nmi_dump, __ATOMIC_ACQUIRE) != 2)
            continue;
        uint64_t fl = console_line_lock();
        kputs("[apfreeze] cpu=");   kputdec(i);
        kputs(" ticks=");           kputdec(pc->ticks);
        kputs(" rip=");             kputhex(kaslr_unslide(pc->d_rip));   /* DDR-1179 A2 */
        kputs(" cs=");              kputhex(pc->d_cs);
        kputs(" rflags=");          kputhex(pc->d_rflags);
        kputs(" if=");              kputdec((pc->d_rflags >> 9) & 1u);
        kputs(" rsp=");             kputhex(pc->d_rsp);
        kputs(" lvt=");             kputhex(pc->d_lvt);
        kputs(" masked=");          kputdec((pc->d_lvt >> 16) & 1u);
        kputs(" svr=");             kputhex(pc->d_svr);
        kputs(" swen=");            kputdec((pc->d_svr >> 8) & 1u);
        kputs(" tpr=");             kputhex(pc->d_tpr);
        kputs(" isr48=");           kputdec(pc->d_isr48);
        kputs(" irr48=");           kputdec(pc->d_irr48);
        kputs(" pid=");             kputdec(pc->d_pid);
        kputs(" shot=");            kputdec(pc->d_shot);
        kputs(" peer=");            kputdec((uint64_t)((int)i != s_victim));  /* DDR-1138 */
        kputs(" bt=");
        for (unsigned k = 0; k < pc->d_btn; k++) {
            if (k) kputs(",");
            kputhex(kaslr_unslide(pc->d_bt[k]));   /* DDR-1179 A4.4: link-time, like rip= */
        }
        /* DDR-1123: WHO ELSE IS FROZEN. This line is a LATCH, not a census --
         * s_victim below pins the FIRST frozen CPU and `continue`s every later
         * one, deliberately, because four shots on ONE CPU is what makes a
         * pinned RIP mean "spinning" rather than "masked but running". That is
         * kept. What it could never say is whether a SECOND CPU had also
         * stopped, and DDR-1122 measured a capture where one had: CI
         * 34766468421 shard 7 read ticks[684,663,162,160] FOURTEEN times (CPU 2
         * AND CPU 3 both pinned) while this line reported cpu=2 alone.
         *
         * The census already existed and was in the WRONG LINE -- it rides on
         * `[vblk] compl wait timeout`, so a freeze with no block traffic
         * produced none at all, and every OPEN-2 capture has been read as
         * one-frozen-CPU on the strength of a single [apfreeze].
         *
         * percpu_get(c), never this_cpu(): this_cpu() reads %gs:0 and DDR-1010
         * caught a broken SWAPGS discipline as one of OPEN-2's OWN producers,
         * so the one instrument that must work during a freeze cannot depend on
         * GS. Indexed rather than positional (PERCPU_MAX is 16, so [vblk]'s
         * hardcoded 4 is silently wrong above -smp 4 and gives a reader nothing
         * to check an index against); present CPUs only. NOTHING IS JUDGED --
         * no threshold, no verdict, no clause; the numbers are printed and the
         * reader compares them, exactly as with [vblk]'s. */
        kputs(" ticks[");
        {
            unsigned printed = 0;
            for (uint32_t c = 0; c < PERCPU_MAX; c++) {
                struct percpu *cp = percpu_get(c);
                if (!cp || !cp->present)
                    continue;
                if (printed++) kputs(",");
                kputdec(c);
                kputs("=");
                kputdec(cp->ticks);
            }
        }
        kputs("]");
        kputs("\r\n");
        console_line_unlock(fl);
        __atomic_store_n(&pc->nmi_dump, (uint8_t)0, __ATOMIC_RELAXED);

        /* DDR-1047: an [apfreeze] says a CPU stopped making progress; it does
         * not say WHAT it was waiting for. Dump the contended locks here --
         * this is the moment the data exists to answer that, and printing it
         * anywhere else would be a baseline nobody reads. Emitted only on the
         * freeze path, so a healthy boot prints none of it (DDR-941's rule that
         * an unbounded instrument slows the thing it measures).
         *
         * ONCE PER BOOT, and this loop is why: it runs per frozen CPU, so a
         * 4-CPU freeze would print four copies of a table that is GLOBAL, not
         * per-CPU -- four identical answers to one question, on the path where
         * a log most needs to stay readable (DDR-1043). The FIRST freeze is
         * also the one carrying the causal information; later ones are
         * downstream, the same reading DDR-1019 established for panics. The
         * cost is that a second dump's DELTA (which lock kept accumulating
         * while a CPU was stuck) is not available -- stated, not overlooked. */
        if (!s_lockstat_done) {
            s_lockstat_done = 1;
            lock_stat_dump();
            /* DDR-1138 sec.2.1: WHO HOLDS the vblk compl_lock. lock_stat can
             * only name waiters; this names the recorded owner, beside the
             * raw lock byte. Once per boot for the same reason as above. */
            virtio_blk_dump_owners();
        }
    }

    int victim_shot = 0;                  /* at most one victim shot per window */
    for (uint32_t i = 0; i < PERCPU_MAX; i++) {
        struct percpu *pc = percpu_get(i);
        if (!pc || !pc->present || pc->is_bsp)
            continue;
        uint64_t t = pc->ticks;
        if (s_seen[i] && t == s_prev[i] && pc->nmi_dump == 0) {
            /* Frozen for a full window. Sample it up to DUMP_SHOTS times, one
             * per heartbeat, and stay on the FIRST frozen CPU (s_victim): a
             * walking RIP across shots means the CPU is running and merely
             * masked, a pinned RIP means it is spinning. That is the question
             * a single shot cannot answer. */
            if (s_victim < 0)
                s_victim = (int)i;
            if (s_victim == (int)i) {
                if (victim_shot || s_shots >= DUMP_SHOTS)
                    continue;
                victim_shot = 1;
                pc->d_shot = (uint8_t)(++s_shots);
            } else {
                /* DDR-1138 sec.2.2: a PEER. One sample per boot, shot=0 and
                 * peer=1 on its line. The victim's cadence is unchanged, and
                 * the scan no longer returns after the victim shot so a peer
                 * can be armed in the same heartbeat. */
                if (s_peer_done[i])
                    continue;
                s_peer_done[i] = 1;
                pc->d_shot = 0;
            }
            /* Arm before sending: the handler only consumes an NMI it was
             * armed for, so an unsolicited machine NMI still panics. */
            __atomic_store_n(&pc->nmi_dump, (uint8_t)1, __ATOMIC_RELEASE);
            lapic_send_nmi(pc->apic_id);
            /* Deliberately no wait here: this is the timer ISR. The dump is
             * relayed by the next heartbeat's arm above, 5 s later. */
            continue;
        }
        s_prev[i] = t;
        s_seen[i] = 1;
    }
}

static void timer_tick(struct regs *r) {
    /* DDR-952: use THIS tick's value, never a re-read of the global.
     * DDR-889 made the increment atomic, which stopped ticks being LOST, but
     * left every consumer below re-reading g_ticks. That is still a race, and
     * it has a worse failure mode than the duplicate heartbeat that motivated
     * it: two CPUs that increment to N and N+1 can BOTH re-read N (heartbeat
     * prints twice) or BOTH re-read N+1 (the value N is matched by nobody, so
     * the %100 blk watchdog and %10 lwIP arms are SKIPPED outright for that
     * tick). A skipped watchdog is silent; a doubled print is merely noisy.
     * __atomic_add_fetch already returns the post-increment value, so taking it
     * makes each tick value handled exactly once by exactly one CPU. */
    const uint64_t now = __atomic_add_fetch(&g_ticks, 1, __ATOMIC_RELAXED);
    if (vdso_data) {                   /* IMP-C: advance the user-visible clock */
        vdso_data->seq++;              /* odd = write in progress */
        vdso_data->wall_time_ns += 10000000ull;   /* 10 ms per tick @100 Hz */
        vdso_data->seq++;              /* even = write complete  */
        vdso_time_update();            /* DDR-1188 K7: TSC clock rebase */
    }
    sched_tick();
#if SAN_RACE
    { extern void race_tick(void); race_tick(); }
#endif
    /* DDR-1167 §4: BSP-only by construction (timer_tick runs on the BSP), the
     * same CPU IRQ1 is routed to -- that is what keeps ps2kbd_feed unlocked
     * and single-writer. Move either off the BSP and a lock is owed here.
     * DDR-1235 V4: does nothing when the controller has its own vector. */
    xhci_poll();
    touch_tick();                 /* DDR-1245: a finger that rests */
    keyhelp_tick();               /* and keys that are held */
    audio_tick();                 /* DDR-1241 5.3: returns at once when nothing plays */
    if ((now % 10u) == 0)         /* NET-B: drive lwIP timers ~every 100 ms */
        net_poll_tick();
    if ((now % 100u) == 0)        /* DDR-776: ~1 s stuck-blk-request scan */
        virtio_blk_watchdog();
    if ((now % 500u) == 0) {      /* DDR-777: ~5 s heartbeat — proves whether
                                       * g_ticks is still advancing during a B#3
                                       * stall (a g_ticks-bounded wait is only as
                                       * bounded as the timer). Evidence only:
                                       * no gate asserts on it. */
        uint64_t hbfl = console_line_lock();      /* DDR-963 §5 */
#if SAN_ADDR
        { extern void san_beat(void); san_beat(); }
#endif
#if SAN_UB
        { extern void ub_beat(void); ub_beat(); }
#endif
#if SAN_RACE
        { extern void race_beat(void); race_beat(); }
#endif
        kputs("[hb] t="); kputdec(now);
        { extern uint64_t g_thre_drops, g_rx_drops;
          kputs(" thre_drops="); kputdec(g_thre_drops);
          kputs(" rx_drops=");   kputdec(g_rx_drops); }
        /* DDR-988 sec.5: the lwIP deferral counters had no reader at all, which
         * made them not a measurement. net_skip/net_defer are expected non-zero
         * (the cost of never blocking an ISR); net_rxdrop is the one that must
         * stay at ~0 -- it means the deferred-RX ring is undersized. */
        { extern uint64_t g_net_tick_skipped, g_net_rx_deferred, g_net_rx_dropped;
          kputs(" net_skip=");   kputdec(g_net_tick_skipped);
          kputs(" net_defer=");  kputdec(g_net_rx_deferred);
          kputs(" net_rxdrop="); kputdec(g_net_rx_dropped); }
        /* DDR-981: yields that arrived with IF already masked — i.e. how often
         * the interrupt window in yield() was actually needed. This is the
         * denominator for "the fix is exercised" (R17): a gate asserting no
         * [apfreeze] proves nothing if ymask stayed 0. One fixed-width numeric
         * read of one global, which is the class DDR-977 §7.2 justified; the
         * cost DDR-980 removed was per-CPU work plus ~30 chars, not this. */
        { extern uint64_t g_yield_masked;
          kputs(" ymask="); kputdec(g_yield_masked); }
        /* DDR-1093: how many TCBs reached sched_free_tcb STILL LINKED on a
         * runqueue -- i.e. how often DDR-996's window actually arose. THE SAME
         * SHAPE AS ymask= ABOVE AND FOR THE SAME STATED REASON: it is the
         * denominator for "the fix is exercised". Without it, "no
         * fair_candidate #GP since DDR-996" proves nothing about whether the
         * race still occurs, because nothing counted it where it occurs.
         *
         * The counter was ALREADY maintained on the real reap path
         * (sched.c:1336, guarded by rq_on, so it fires exactly on the window)
         * and was read ONLY inside `if (probe_enabled("rqfree"))` -- a probe
         * whose one gate, smoke-rqfree, runs SINGLE-CPU. So on every SMP boot
         * the number existed, was correct, and was thrown away. This costs one
         * read of one global inside a block that already holds the line lock.
         *
         * NOT A SENTINEL, and the direction is the point: rqfree > 0 means the
         * FIX WORKED -- those TCBs were unlinked correctly right here. It is the
         * opposite polarity from [apfreeze] or panic_stage=, so putting it in
         * GLOBAL_FORBIDDEN would redden every SMP gate on a CORRECT kernel.
         * `leaked` is deliberately NOT printed beside it: its only writer is
         * inside that probe, so outside smoke-rqfree it cannot be anything but
         * zero, and a constant that reads like a live invariant check is worse
         * than no field at all (the DDR-1059 shape). */
        { extern volatile uint32_t g_rqfree_caught;
          kputs(" rqfree=");
          kputdec((uint64_t)__atomic_load_n(&g_rqfree_caught, __ATOMIC_RELAXED)); }
        /* DDR-1139 (c): a claim refused because another CPU already claimed the
         * same thread. Must read 0; non-zero names a token source DDR-1139 did
         * not find. An instrument, not a sentinel (GLOBAL_FORBIDDEN untouched). */
        { extern volatile uint32_t g_dbl_claim;
          kputs(" dblclaim=");
          kputdec((uint64_t)__atomic_load_n(&g_dbl_claim, __ATOMIC_RELAXED)); }
#if OPEN2_FORCE_DD
        { extern volatile uint32_t g_dd_forced;   /* DDR-1151 mutant only */
          kputs(" ddforced=");
          kputdec((uint64_t)__atomic_load_n(&g_dd_forced, __ATOMIC_RELAXED)); }
#endif
        /* DDR-979 §6: panics that stayed silent so the winner's dump stayed
         * readable. panics_silent nonzero means MORE THAN ONE CPU panicked this
         * boot — which the old unserialised printer showed only as a garbled
         * dump.
         *
         * DDR-1049: THE PREDICATE IS g_panic_stage, NOT g_panic_extra, and that
         * is the whole point of this block. g_panic_extra is incremented ONLY in
         * the loser branch of the panic CAS, so it is zero whenever exactly one
         * CPU panicked. g_panic_stage is set by the WINNER the instant it claims
         * the latch. Gating on g_panic_extra therefore printed panic_stage only
         * when there had been a SECOND panic -- so `stage=1`, the value DDR-1019
         * added to name "the winner claimed the latch and never reached the
         * banner", COULD NOT PRINT IN THE ONE CASE IT WAS BUILT FOR. A lone
         * silent panic left no trace at all: no banner (so `NEXUS KERNEL PANIC`
         * never trips GLOBAL_FORBIDDEN), no heartbeat field, and on a passing
         * gate boot_test.sh deletes the serial capture. The run went GREEN.
         *
         * `panic_stage=` is now in GLOBAL_FORBIDDEN, so any claimed panic fails
         * its gate whether or not the winner lived to print the banner. */
        { extern uint64_t g_panic_extra; extern uint64_t g_panic_stage;
          if (g_panic_extra || g_panic_stage) {
            kputs(" panics_silent="); kputdec(g_panic_extra);
            /* DDR-1019: these say WHICH panic and how far the winner got. */
            { extern uint32_t g_panic_loser_cpu;
              extern uint32_t g_panic_loser_vec; extern uint64_t g_panic_loser_rip;
              kputs(" panic_stage="); kputdec(g_panic_stage);
              kputs(" loser_cpu=");   kputdec(g_panic_loser_cpu);
              kputs(" loser_vec=");   kputdec(g_panic_loser_vec);
              kputs(" loser_rip=");   kputhex(kaslr_unslide(g_panic_loser_rip)); } } }
        /* DDR-890: how much did switch_wait_offcpu_sched spin in this window?
         * spins is the total across CPUs; max/cpu name the busiest one. This is
         * the data that decides whether the DDR-887 preemption-suppression
         * window is frequent enough to explain the post-fix CI pattern. */
        { extern uint32_t sched_take_spin_stats(uint32_t *, int *);
          uint32_t smax = 0; int scpu = 0;
          uint32_t stot = sched_take_spin_stats(&smax, &scpu);
          kputs(" spins="); kputdec(stot);
          kputs(" max=");   kputdec(smax);
          kputs(" cpu=");   kputdec((uint64_t)scpu); }
        /* DDR-893: calls/bails separate "one long wait" from "constant short
         * waits". A high call count is thrashing — the pick keeps landing on a
         * thread that is still on-CPU elsewhere. */
        { extern void sched_take_wait_stats(uint32_t *, uint32_t *);
          uint32_t wc = 0, wb = 0;
          sched_take_wait_stats(&wc, &wb);
          kputs(" calls="); kputdec(wc);
          kputs(" bails="); kputdec(wb); }
        /* DDR-936: the two silent gates between sched_unblock and the runqueue.
         * ubcas>0 => the thread was not BLOCKED when unblocked (ubst names the
         * state seen); ubrq>0 => rq_on leaked set so rq_push returned early.
         * Both zero on a run that still loses a thread => it WAS enqueued and
         * the defect is in the pick, not the enqueue. */
        { extern void sched_take_unblock_stats(uint32_t *, uint32_t *, uint32_t *);
          uint32_t uc = 0, ur = 0, us = 0;
          sched_take_unblock_stats(&uc, &ur, &us);
          kputs(" ubcas="); kputdec(uc);
          kputs(" ubrq=");  kputdec(ur);
          kputs(" ubst=");  kputdec(us); }
        /* DDR-941: rqmiss counts threads dropped by rq_take for being non-READY
         * at pick time — the strand path that increments neither ubcas nor ubrq.
         * btnedge counts press edges the input DRIVER saw; compare it against
         * the compositor's PRADYOS_BTN_STATE transitions to tell a lost event
         * from one coalesced between two ring-3 polls. Both cumulative. */
        { extern void sched_take_rqmiss_stats(uint32_t *, uint32_t *);
          extern uint32_t pointer_edges(void);
          uint32_t rm = 0, rs = 0;
          sched_take_rqmiss_stats(&rm, &rs);
          kputs(" rqmiss="); kputdec(rm);
          kputs(" rqmst=");  kputdec(rs);
          kputs(" btnedge="); kputdec(pointer_edges()); }
        /* DDR-1025: beside btnedge, what ring 3 actually asked for and got.
         * btnedge rising while mbtn stays 0 means the press never crossed the
         * ring boundary; mpoll frozen means ring 3 stopped asking at all. */
        { extern uint32_t sys_mouse_poll_count(void);
          extern uint32_t sys_mouse_poll_btn_count(void);
          kputs(" mpoll="); kputdec(sys_mouse_poll_count());
          kputs(" mbtn=");  kputdec(sys_mouse_poll_btn_count()); }
        { extern uint32_t virtio_input_btn_same_drain(void);
          kputs(" btn1drain="); kputdec(virtio_input_btn_same_drain()); }
        { extern uint32_t pointer_hold_max(void);
          kputs(" btnhold="); kputdec(pointer_hold_max()); }
        { extern uint32_t pointer_polls_max(void);
          kputs(" mpollwin="); kputdec(pointer_polls_max()); }
        /* DDR-942: rqdepth = entries still sitting in ready queues, rqcpus =
         * how many CPUs hold at least one. Depth staying >0 while a probe
         * reports "never ran" means the queue is not being drained. */
        { extern void sched_rq_depth(uint32_t *, uint32_t *);
          uint32_t rd = 0, rc2 = 0;
          sched_rq_depth(&rd, &rc2);
          kputs(" rqdepth="); kputdec(rd);
          kputs(" rqcpus=");  kputdec(rc2); }
        /* DDR-989 §4: the confirming/refuting measurement. cur_* is the thread
         * holding the CPU, head_* the first READY thread it is passing over.
         * cur_vr frozen while cur_pk climbs, with head_vr larger and head_pk
         * flat, CONFIRMS sampling starvation; cur_vr advancing normally
         * REFUTES it and points at weighting instead. Must precede any fix. */
        { extern void sched_vr_sample(uint32_t *, uint64_t *, uint32_t *,
                                      uint32_t *, uint64_t *, uint32_t *);
          uint32_t cp = 0, ck = 0, hp = 0, hk = 0;
          uint64_t cv = 0, hv = 0;
          sched_vr_sample(&cp, &cv, &ck, &hp, &hv, &hk);
          kputs(" curvr=");  kputdec(cv);
          kputs(" curpk=");  kputdec(ck);
          kputs(" hpid=");   kputdec(hp);
          kputs(" headvr="); kputdec(hv);
          kputs(" headpk="); kputdec(hk);
          /* DDR-989 §9.8: vruntime inflation names itself.
           *
           * §9.7 recorded that a GREEN ci log cannot show headvr at all —
           * boot_test.sh echoes the serial only on failure — so the fix was
           * verifiable locally and by disassembly but not observable in CI.
           * This closes that: vruntime is ~cycles/1024, so a 240 s gate at
           * 3 GHz reaches ~7e8; 1e12 is over 1000x that. Nothing legitimate
           * crosses it, and after the §9.4 fix the underflow that produced
           * ~2^54 is impossible — so a hit is a real regression, which is
           * exactly the bar §8.2 set for putting a sentinel in
           * GLOBAL_FORBIDDEN (and which [yieldstall] did NOT meet). */
          if (cv > 1000000000000ull || hv > 1000000000000ull) {
              kputs(" [vrinflate] curvr="); kputdec(cv);
              kputs(" headvr=");            kputdec(hv);
          } }
        /* DDR-989 §8.4: the poisoned charge, latched by sched_charge_elapsed.
         * vrjn>0 means one was caught; stampcp != chargcp is the cross-CPU TSC
         * mechanism, stampcp == chargcp refutes it. */
        { extern volatile uint64_t g_vrjump_d, g_vrjump_vtin, g_vrjump_now;
          extern volatile uint32_t g_vrjump_pid, g_vrjump_stampcp,
                                   g_vrjump_chargcp, g_vrjump_n;
          uint32_t vn = __atomic_load_n(&g_vrjump_n, __ATOMIC_RELAXED);
          kputs(" vrjn="); kputdec(vn);
          if (vn) {
              kputs(" vrjd=");     kputdec(g_vrjump_d);
              kputs(" vrjvtin=");  kputdec(g_vrjump_vtin);
              kputs(" vrjnow=");   kputdec(g_vrjump_now);
              kputs(" vrjpid=");   kputdec(g_vrjump_pid);
              kputs(" vrjstamp="); kputdec(g_vrjump_stampcp);
              kputs(" vrjcharg="); kputdec(g_vrjump_chargcp);
          } }
        /* DDR-944: rqq = CPUs holding queue entries, rqpres = CPUs marked
         * present. Any bit set in rqq but clear in rqpres is a queue that
         * neither its own CPU nor any stealer will ever drain.
         * DDR-943: pmmfree/pmmtot — the eager 8 MiB user stack costs 2048
         * frames per process (elf.c:189-200) against 32768 on a default 128 MiB
         * QEMU machine, so ~15 processes exhaust RAM. Watch this collapse. */
        { extern void sched_rq_cpumasks(uint32_t *, uint32_t *);
          extern uint64_t pmm_free_page_count(void);
          extern uint64_t pmm_total_page_count(void);
          uint32_t rqq = 0, rqp = 0;
          sched_rq_cpumasks(&rqq, &rqp);
          kputs(" rqq=");     kputdec(rqq);
          kputs(" rqpres=");  kputdec(rqp);
          kputs(" pmmfree="); kputdec(pmm_free_page_count());
          kputs(" pmmtot=");  kputdec(pmm_total_page_count()); }
        /* DDR-947: on the A2 failure rqdepth pins (42, 11 heartbeats) on a
         * present ticking CPU with ubcas/ubrq/rqmiss all zero. preempt= climbing
         * while supp= stays flat means schedule() IS being called and not
         * switching; supp= climbing means g_in_switch is suppressing it; both
         * flat means the tick never reaches the preempt point. cur= names the
         * thread that is holding the CPU. */
        { extern void sched_take_preempt_stats(uint32_t *, uint32_t *);
          extern void sched_rq_depth(uint32_t *, uint32_t *);
          extern uint32_t sched_current_pid(void);
          extern const char *sched_current_name(void);
          uint32_t pt = 0, ps = 0, rd = 0;
          sched_take_preempt_stats(&pt, &ps);
          sched_rq_depth(&rd, 0);
          kputs(" preempt="); kputdec(pt);
          kputs(" supp=");    kputdec(ps);
          kputs(" curpid=");  kputdec((uint64_t)sched_current_pid());
          /* DDR-947: the NAME is a variable-length kputs inside the timer ISR.
           * Printing it every heartbeat coincided with the failure rate going
           * 2/12 -> 9/14, i.e. the instrument was heavy enough to move the
           * timing it was measuring (the hazard DDR-941 flagged for BTN_STATE
           * and this did not heed). Print it only when the queue is ABOVE
           * baseline — exactly the case it was added to diagnose — so the
           * steady state pays only the fixed-width numeric fields. */
          if (rd > 8u) { kputs(" cur="); kputs(sched_current_name()); } }
        /* DDR-977 §5's per-CPU cputicks[] instrument lived here and was REMOVED
         * — see DDR-980. It did its job (it produced the CPU-3 freeze evidence
         * and the clean negative control), and keeping it was a bad trade: it
         * added work and ~30 characters of slow UART output to the timer ISR
         * every 500 ticks, which is precisely the hazard DDR-947 recorded when a
         * timer-ISR instrument moved the failure rate it was measuring from
         * 2/12 to 9/14. Re-add it behind an opt-in build flag if the CPU-3 work
         * resumes; do not put it back on the default path. */
        kputs("\r\n");
        console_line_unlock(hbfl);                /* DDR-963 §5 */
        ap_freeze_probe();                        /* DDR-981 — after the unlock */
    }
    if ((r->cs & 3) == 3)             /* PROC-C: deliver a pending signal */
        signal_deliver(r);            /* to the ring-3 thread we're returning to */
}

/* ---- DDR-1040: the one-shot expected-fault latch ------------------------- *
 * See kernel/fault_expect.h for why every limit here is deliberate. All state
 * is static, hence BSS, hence zero — no initialiser is owed anywhere. */
static volatile uint64_t g_fe_lo, g_fe_hi, g_fe_resume;
static volatile uint64_t g_fe_rip;     /* DDR-1179 A3: where the expected fault hit */
static volatile uint32_t g_fe_armed, g_fe_hit, g_fe_vec, g_fe_err;

unsigned smp_online(void);      /* kernel/apic/smp.c */
extern volatile uint32_t g_mce_report;   /* DDR-1044: kernel/apic/smp.c */

int fault_expect_arm(uint64_t lo, uint64_t hi, uint64_t resume) {
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0" : "=r"(fl));
    /* The three preconditions are ENFORCED, not documented. A latch armed with
     * interrupts live, or with an AP running, could swallow a fault that is not
     * the probe's — and a swallowed fault is worse than a panic, because the
     * kernel then continues at a resume address that means nothing to it. */
    if (fl & (1ull << 9)) {
        kputs("[fexpect] refused: IF set\r\n");
        return 0;
    }
    if (smp_online() != 1) {
        kputs("[fexpect] refused: APs online\r\n");
        return 0;
    }
    if (hi <= lo) {
        kputs("[fexpect] refused: empty window\r\n");
        return 0;
    }
    g_fe_lo = lo; g_fe_hi = hi; g_fe_resume = resume;
    g_fe_hit = 0; g_fe_vec = 0; g_fe_err = 0;
    __atomic_store_n(&g_fe_armed, 1, __ATOMIC_SEQ_CST);
    return 1;
}

uint64_t fault_expect_rip(void) {
    return g_fe_rip;
}

int fault_expect_taken(uint32_t *vec_out, uint32_t *err_out) {
    __atomic_store_n(&g_fe_armed, 0, __ATOMIC_SEQ_CST);
    if (vec_out) *vec_out = g_fe_vec;
    if (err_out) *err_out = g_fe_err;
    return (int)g_fe_hit;
}

/* Consulted from isr_dispatch BEFORE anything else looks at a CPL-0 fault.
 * Returns 1 if this fault was expected and `r` has been rewritten to resume. */
static int fault_expect_consume(struct regs *r) {
    if (!__atomic_load_n(&g_fe_armed, __ATOMIC_SEQ_CST))
        return 0;
    if ((r->cs & 3) != 0)                      /* ring 3 has its own paths */
        return 0;
    if (r->rip < g_fe_lo || r->rip >= g_fe_hi) /* not the instruction we armed */
        return 0;
    g_fe_vec = (uint32_t)r->vector;
    g_fe_err = (uint32_t)r->err_code;
    g_fe_rip = r->rip;
    g_fe_hit = 1;
    __atomic_store_n(&g_fe_armed, 0, __ATOMIC_SEQ_CST);  /* one shot */
    r->rip = g_fe_resume;
    return 1;
}


/* DDR-1210: the user-trap report's buffer and appenders. The formats match
 * kputs, kputdec and kputhex ("0x" + 16 upper-case hex digits) byte for byte;
 * the report is then written by one kwrite. */
struct trap_line {
    char     b[512];
    unsigned n;
};

static void tl_c(struct trap_line *t, char c) {
    if (t->n < sizeof t->b)
        t->b[t->n++] = c;
}

static void tl_s(struct trap_line *t, const char *s) {
    if (!s)
        s = "(null)";
    while (*s)
        tl_c(t, *s++);
}

static void tl_d(struct trap_line *t, uint64_t v) {
    char d[20];
    int i = 0;
    if (v == 0) {
        tl_c(t, '0');
        return;
    }
    while (v) {
        d[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i)
        tl_c(t, d[--i]);
}

static void tl_x(struct trap_line *t, uint64_t v) {
    static const char digits[] = "0123456789ABCDEF";
    tl_c(t, '0');
    tl_c(t, 'x');
    for (int shift = 60; shift >= 0; shift -= 4)
        tl_c(t, digits[(v >> shift) & 0xF]);
}

/* "HH " per byte, as the old per-byte kputc loop printed. */
static void tl_bytes(struct trap_line *t, const unsigned char *p, unsigned n) {
    static const char hexd[] = "0123456789ABCDEF";
    for (unsigned i = 0; i < n; i++) {
        tl_c(t, hexd[(p[i] >> 4) & 0xF]);
        tl_c(t, hexd[p[i] & 0xF]);
        tl_c(t, ' ');
    }
}

#if SAN_FUZZ                                   /* DDR-1264: an interrupt's blocks belong to no program */
#define PRADYOS_KERNEL_FUZZ 1
#include "san/fuzz.h"
static void isr_body(struct regs *r);
void isr_dispatch(struct regs *r) {
    if (r->vector < 32) {
        isr_body(r);
        return;
    }
    uint32_t was = cov_irq_in();
    isr_body(r);
    cov_irq_out(was);
}
static void isr_body(struct regs *r) {
#else
void isr_dispatch(struct regs *r) {
#endif
    /* DDR-981: NMI (vector 2) as the AP-freeze probe. Only a CPU the BSP armed
     * consumes it; an unsolicited NMI still falls through to the panic path
     * below, so this cannot mask a real machine NMI.
     *
     * Nothing here takes a lock or touches the console: a wedged AP may be
     * holding g_line_lock, and printing from this context would deadlock the
     * one CPU still able to report. We stash into our own percpu slot and let
     * the BSP relay it from the heartbeat. No EOI — NMI is not an APIC
     * interrupt, and IRET is what re-opens the NMI window. */
    if (r->vector == 2) {
        /* DDR-981 §9: resolve by LAPIC id, NOT this_cpu(). NMI is asynchronous
         * and syscall_entry.asm has a one-instruction window at each end where
         * CS reads ring 0 while the USER's GS base is still active; this_cpu()
         * (and current_thread, which is this_cpu()->current) would then read
         * %gs:0 against a user GS base of 0 — linear address 0, in ring 0.
         * The LAPIC id is an MMIO read and does not depend on GS. */
        struct percpu *npc = percpu_by_apic_id(lapic_id());
        if (npc && npc->nmi_dump == 1) {
            npc->d_rip    = r->rip;
            npc->d_rsp    = r->rsp;
            npc->d_rbp    = r->rbp;
            npc->d_rflags = r->rflags;
            npc->d_cs     = (uint32_t)r->cs;
            lapic_snapshot(&npc->d_lvt, &npc->d_tpr, &npc->d_svr,
                           &npc->d_isr48, &npc->d_irr48);
            /* Same reason: read the pid out of the slot we just resolved
             * safely, never via current_thread (which is %gs-relative). */
            npc->d_pid    = npc->current ? npc->current->tid : 0u;
            /* Frame-pointer walk. The kernel is built -fno-omit-frame-pointer,
             * so [rbp] = caller rbp and [rbp+8] = return address. Bound every
             * link to the 16 KiB stack this frame is on (8-aligned, above rsp,
             * within one STACK_SIZE) so a garbage rbp cannot fault us in NMI
             * context, where a #PF would be the end of the report.
             *
             * KERNEL FRAMES ONLY. If this NMI interrupted ring 3, r->rsp and
             * r->rbp are USER values and the bound above proves nothing — the
             * whole range is then user memory, so a user-chosen in-range rbp
             * could fault us or feed the report its own bytes. Same lesson as
             * §9 one field up: an NMI must not assume what it interrupted.
             * Every capture so far is cs=0x8, so this costs nothing real and
             * removes the assumption. d_btn stays 0 for a ring-3 sample. */
            npc->d_btn = 0;
            if ((r->cs & 3u) == 0) {
                uint64_t fp = r->rbp, lo = r->rsp, hi = r->rsp + 16384u;
                for (unsigned k = 0; k < 4; k++) {
                    if (fp < lo || fp >= hi || (fp & 7u))
                        break;
                    const uint64_t *f = (const uint64_t *)(uintptr_t)fp;
                    npc->d_bt[k] = f[1];          /* return address */
                    npc->d_btn = (uint8_t)(k + 1);
                    uint64_t nfp = f[0];
                    if (nfp <= fp)                /* frame chain must grow upward */
                        break;
                    fp = nfp;
                }
            }
            __atomic_store_n(&npc->nmi_dump, (uint8_t)2, __ATOMIC_RELEASE);
            return;
        }
    }
    /* DDR-1177: TLB shootdown IPI. Flush + ack, then EOI. */
    if (r->vector == TLB_SHOOT_VECTOR) {
        tlb_shoot_isr();
        lapic_eoi();
        return;
    }
    /* AP wake IPI (DDR-SMP-3c-alpha): its only job is to break hlt; EOI + out. */
    if (r->vector == LAPIC_TIMER_VECTOR + 1) {
        lapic_eoi();
        return;
    }
    /* APIC timer (DDR-714): once armed it owns the tick (PIT IRQ0 masked).
     * cap-3: every CPU has its own LAPIC timer, but the GLOBAL tick side-effects
     * (g_ticks, the vDSO wall clock, lwIP timers) must advance once per real
     * tick — only the BSP runs timer_tick(); an AP's tick drives ONLY its own
     * preemption via sched_tick. (Ring-3 signal delivery is BSP-only until user
     * threads run on APs, cap-4.) */
    if (r->vector == LAPIC_TIMER_VECTOR) {
        lapic_eoi();                           /* EOI first: sched_tick may switch away */
        {
            struct percpu *tp = this_cpu();    /* DDR-1188 A7 T7: arm L counts these */
            if (tp)
                __atomic_fetch_add(&tp->tirq, 1, __ATOMIC_RELAXED);
        }
        int hr = hrt_irq();
        if (hr != HRT_TICK) {                  /* DDR-1188 A3: an early one-shot is */
            if (hr == HRT_WOKE)                /* not a tick: no tick work at all.  */
                sched_oneshot_preempt();       /* A11: but its sleeper runs now     */
            return;
        }
        struct percpu *pc = this_cpu();
        if (pc && !pc->is_bsp) {
            sched_tick();                      /* AP: preemption only (no global tick) */
            if ((r->cs & 3) == 3)              /* cap-4: ring-3 runs on APs now — */
                signal_deliver(r);             /* deliver pending signals here too */
        } else {
            timer_tick(r);                     /* BSP (or pre-percpu): global tick */
        }
        return;
    }
    /* MSI-X device vectors (DDR-714C1): unshared, edge, LAPIC EOI only. */
    if (r->vector >= MSIX_VEC_BASE && r->vector < MSIX_VEC_BASE + MSIX_VEC_COUNT) {
        lapic_eoi();
        irq_handler_fn fn = msix_handlers[r->vector - MSIX_VEC_BASE];
        if (fn)
            fn();
        return;
    }
    /* Hardware IRQs (PIC remapped to 0x20..0x2F = vectors 32..47). */
    if (r->vector >= 32 && r->vector <= 47) {
        unsigned irqno = (unsigned)r->vector - 32;
        if (irqno == 0) {                      /* IRQ0: PIT timer — drives preemption */
            pic_eoi(r->vector);                /* EOI first: sched_tick may switch away */
            timer_tick(r);
            return;
        }
        if (irqno == 1) {                      /* IRQ1: PS/2 keyboard (DDR-703) */
            ps2kbd_isr();                      /* read 0x60, push ASCII to the ring */
        } else {
            for (int i = 0; i < IRQ_MAX_HANDLERS; i++)
                if (irq_handlers[irqno][i])    /* run every sharer on this line */
                    irq_handlers[irqno][i]();
        }
        pic_eoi(r->vector);                     /* EOI after the handler */
        return;
    }

    /* DDR-1040: an expected ring-0 fault resumes instead of panicking. Placed
     * here — after every interrupt path has returned, before every fault path —
     * so it can only ever affect a CPU exception, and only the one instruction
     * a caller explicitly armed. */
    if (r->vector < 32 && fault_expect_consume(r))
        return;

    /* DDR-1181 §3.7: a ring-0 #PF on the user-copy instruction is a range a
     * sibling thread unmapped or write-protected after copyin/copyout checked
     * it. Resume at the fixup, which returns -EFAULT to the copy's caller.
     * Only that one instruction is covered; every other ring-0 fault still
     * reaches the panic path below. */
    if (r->vector == 14 && (r->cs & 3) == 0 &&
        r->rip >= (uint64_t)(uintptr_t)uaccess_copy_insn &&
        r->rip <  (uint64_t)(uintptr_t)uaccess_copy_insn_end) {
        r->rip = (uint64_t)(uintptr_t)uaccess_copy_fault;
        return;
    }

    const char *name = (r->vector < 32) ? exc_name[r->vector] : "unknown";

    /* Fault originating in ring 3 (CPL in the saved CS == 3): a user program
     * misbehaved — a W^X violation (write to RX text), a guard-page hit, a bad
     * pointer, an illegal instruction, etc. Kill the process cleanly and keep the
     * kernel running, rather than panicking. This is the enforcement half of the
     * W^X / guard-page policy (ADR-021); until signals arrive in 5b this is
     * sys_exit(-1) semantics. The fault was in user code, so no kernel lock is
     * held and sched_exit can safely switch away (the dead thread's kernel-stack
     * ISR frame is abandoned, reaped later). */
    /* IMP-D: a ring-3 write to a present read-only page (error 0x7) on a COW page
     * is resolved by copy-on-write — resume the instruction. Non-COW pages return
     * -1 and fall through to the kill path, preserving W^X enforcement. */
    /* DDR-1181 §3.3: both fault resolvers below change the address space, so
     * they run under the mm lock. A ring-3 fault holds no kernel lock, so it
     * may sleep on it; CR2 is read BEFORE the lock, because a sleep lets other
     * faults on this CPU overwrite it. */
    /* DDR-1190 A1.12 point 13: CR2 is read ONCE, here, before any resolver
     * below can sleep on the mm lock; every resolver and the trap report use
     * this value. A sleep lets another fault on this CPU overwrite CR2. */
    uint64_t pf_cr2 = (r->vector == 14) ? read_cr2() : 0;
    /* DDR-1228 D4: 0xF, not 0x7. A reserved bit in the entry (bit 3) is not a
     * write to a read-only page, and trying that store again would loop. */
    if (r->vector == 14 && (r->cs & 3) == 3 && (r->err_code & 0xF) == 0x7 &&
        current_thread) {
        uint64_t cr2 = pf_cr2;
        mm_lock(current_thread);
        int cow = vmm_cow_fault(current_thread->cr3, cr2);
        mm_unlock(current_thread);
        if (cow == 0)
            return;
    }

    /* ADR-038: a ring-3 NOT-PRESENT fault (err bit0 == 0) inside the user stack
     * range grows the stack by one zeroed page. Note the COW arm above requires
     * bit0 == 1 (present), so the two cannot both claim a fault. Out-of-range
     * addresses — including the guard page, which sits BELOW USER_STACK_BOT —
     * and OOM both return -1 and fall through to the kill path below, so the
     * guard stays a guard and an allocation failure kills one thread rather
     * than panicking (S2). */
    /* DDR-1190 A1.5, A1.12 point 7: a not-present fault on a swap entry
     * brings the page back. A tag or slot failure, or no frame, ends the
     * process here (the call SIGKILL's delivery makes): returning would only
     * re-fault on the same entry. */
    /* ADR-038 + DDR-1190: one hold of the mm lock for every not-present
     * resolver. Point 13: a leaf another thread made present while this one
     * waited for the lock (a concurrent swap-in) is retried, not killed. */
    if (r->vector == 14 && (r->cs & 3) == 3 && !(r->err_code & 0x1) &&
        current_thread) {
        uint64_t cr2 = pf_cr2;
        struct mm *fmm = current_thread->mm;
        mm_lock(current_thread);
        int sw = fmm ? swap_in_locked(fmm, cr2) : 0;
        if (sw == 0 && fmm) {
            uint64_t pte = vmm_resolve_pte(current_thread->cr3, cr2);
            if ((pte & VMM_PRESENT) && (pte & VMM_USER))
                sw = 1;                         /* resolved by another thread */
        }
        int grown = -1;
        if (sw == 0)
            grown = fmm ?                       /* DDR-1189 A1 P1-3: its own stack */
                vmm_stack_fault(current_thread->cr3, cr2, fmm->stack_top) : -1;
        mm_unlock(current_thread);
        if (sw > 0 || grown == 0)
            return;
        if (sw < 0)
            sched_exit(-1);                     /* never returns */
    }

    if (r->vector < 32 && (r->cs & 3) == 3) {
        /* DDR-963 §5: try, never block. This runs in EXCEPTION context, and a
         * fault taken INSIDE a line-locked region on this same CPU would
         * deadlock a blocking acquire — turning a diagnosable trap into a hang,
         * which is strictly worse than the splice being fixed. On a failed
         * acquire we print anyway and accept the spliced line. */
        /* DDR-1190 A1.12 point 12: the user bytes are read BEFORE the line
         * lock. A plain copyin may take the mm lock and sleep (to swap a page
         * in), which is never allowed under a spinlock. A ring-3 fault holds no
         * kernel lock, so sleeping here is fine (the COW branch above does). */
        unsigned char ib[16], pb[16];
        int ib_ok = copyin(ib, (const void __user *)(uintptr_t)r->rip, sizeof ib) ==
                    (ssize_t)sizeof ib;
        uint64_t pbase = r->rip & ~0xFFFull;
        int pb_ok = copyin(pb, (const void __user *)(uintptr_t)pbase, sizeof pb) ==
                    (ssize_t)sizeof pb;
        uint64_t trfl = 0;
        int trheld = console_line_trylock(&trfl);
        /* DDR-1210: the whole report is assembled here and written by ONE
         * kwrite, which holds g_console_lock for the buffer. It used to be
         * written in pieces, the hex dumps with bare kputc (which takes no
         * lock), so a fault reported on one CPU spliced its bytes into another
         * CPU's locked kline: `[user] EL 0F l0 8oaded0 0 (embedded);0 0 n0 et
         * hammer spawned=2/2` failed smoke-nethammer (CI run 45011208867).
         * The bytes are unchanged. Every field is bounded, so 512 cannot
         * overflow (the report is about 300 bytes). */
        struct trap_line tl;
        tl.n = 0;
        tl_s(&tl, "[trap] user ");
        tl_s(&tl, name);
        tl_s(&tl, " pid=");
        tl_d(&tl, current_thread ? current_thread->pid : 0);
        /* Every probe ELF is linked at the same base, so a faulting rip alone does
         * NOT identify which binary faulted — four probes share entry 0x...b0.
         * Print the thread name elf_load already assigned, or three sessions get
         * spent disassembling the wrong ELF. */
        tl_s(&tl, " name=");
        tl_s(&tl, current_thread ? current_thread->name : "?");
        tl_s(&tl, " rip=");
        tl_x(&tl, r->rip);
        tl_s(&tl, " err=");              /* #GP's selector is as diagnostic as #PF's flags */
        tl_x(&tl, r->err_code);
        if (r->vector == 14) {
            tl_s(&tl, " cr2=");
            tl_x(&tl, pf_cr2);                  /* DDR-1190 A1.12 point 13 */
        }
        /* The bytes actually executing. A fault on an instruction that provably
         * cannot fault (e.g. #GP on `and $-16,%rsp`) means the loaded text is not
         * the linked text — this line is what distinguishes the two, and nothing
         * else in the log can. Read through the faulting thread's own mapping. */
        {
            if (ib_ok) {
                tl_s(&tl, " bytes@rip=");
                tl_bytes(&tl, ib, sizeof ib);
            } else {
                tl_s(&tl, " bytes@rip=<unreadable>");
            }
            /* Also dump the start of the containing page. If the text has been
             * overwritten by a data pattern, where index 0 of that pattern lands
             * tells us whether the writer was page-aligned (a reused frame) or
             * offset (a stray copy), and those have different root causes. */
            if (pb_ok) {
                tl_s(&tl, " page+0=");
                tl_bytes(&tl, pb, sizeof pb);
            }
        }
        tl_s(&tl, " — killing process\r\n");
        kwrite(tl.b, tl.n);
        /* Release BEFORE sched_exit: it never returns, so an unlock placed
         * after it would strand the lock held forever and hang every later
         * printer on every CPU. */
        if (trheld) console_line_unlock(trfl);
        sched_exit(-1);                  /* zombie (status -1) + switches away; never returns */
    }

    if (r->vector == 3) {                /* recoverable self-test */
        kputs("[#BP] breakpoint at RIP=");
        kputhex(kaslr_unslide(r->rip));   /* DDR-1179 A4.4: link-time */
        kputs(" — IDT works, resuming\r\n");
        return;
    }

    /* DDR-970: a ring-0 fault reaches here having SKIPPED the ring-3 trylock
     * branch above, so if this CPU was inside a line-locked region -- the [hb]
     * heartbeat or an [smp] announce -- it still holds g_line_lock and is about
     * to halt forever holding it. Every other CPU's next console_line_lock()
     * would then spin with interrupts already masked, turning a diagnosable
     * panic into a silent machine-wide hang. Drop it before printing: the path
     * is terminal and the lock guards only cosmetic line atomicity. */
    console_panic_force_release();          /* DDR-1009: g_line_lock AND g_console_lock */

    /* DDR-979 §6: only the FIRST panicking CPU prints.
     *
     * The release above is required (DDR-970: a ring-0 fault skips the ring-3
     * trylock branch, so a CPU halting here could still hold g_line_lock and
     * hang the machine) — but it leaves the dump completely unserialised, and
     * dump_line is three separate unlocked calls. Two CPUs panicking at once
     * then interleave inside kputhex, and since a hex digit is 4 bits, four
     * interleaved digits are a 16-bit shift: that is how OPEN-12's capture came
     * back with RIP=0x0000FFFFFFFF8001 and RBP == RSP >> 16, which reads exactly
     * like a misaligned exception frame and is not one.
     *
     * Re-locking would reinstate the deadlock DDR-970 removed. Claiming instead
     * keeps that property and makes the dump readable, which is the
     * precondition for diagnosing the #GP at all. Losers print NOTHING — even a
     * one-line "me too" would interleave with the winner's dump and reintroduce
     * the problem — and instead bump a counter the heartbeat surfaces, so a
     * second panic is recorded rather than silently dropped. */
    {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&g_panic_claimed, &expected, 1u, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            __atomic_add_fetch(&g_panic_extra, 1, __ATOMIC_RELAXED);
            /* DDR-1019: record, do not print. First loser wins the slot, so a
             * third CPU cannot overwrite the one the heartbeat will report.
             * lapic_id() rather than this_cpu(): a ring-0 fault can arrive with
             * a GS base that does not belong to this CPU, and that is one of the
             * things worth being able to see here (DDR-981 §9, DDR-1010). */
            if (__atomic_exchange_n(&g_panic_loser_taken, 1u, __ATOMIC_SEQ_CST) == 0) {
                g_panic_loser_cpu = lapic_id();
                g_panic_loser_vec = (uint32_t)r->vector;
                g_panic_loser_rip = r->rip;
            }
            for (;;) __asm__ volatile("cli; hlt");
        }
        g_panic_stage = 1;                  /* claimed; nothing printed yet */
    }

    kputs("\r\n*** NEXUS KERNEL PANIC ***\r\n");
    g_panic_stage = 2;                      /* banner out: the console works */
    kputs("component: NEXUS isr\r\n");
    kputs("exception: ");
    kputs(name);
    kputs("  vector=");
    kputhex(r->vector);
    kputs("  error=");
    kputhex(r->err_code);
    kputs("\r\n");

    /* DDR-1044: a #MC's register dump says WHERE the CPU was, not WHAT the
     * hardware reported. The machine-check banks carry that, and they are the
     * only place it exists — MCG_STATUS says whether RIP/EIP are even valid,
     * and each bank's STATUS/ADDR/MISC names the unit and the address. Printed
     * BEFORE the register dump because MCG_STATUS.RIPV is how a reader knows
     * whether to trust the RIP that follows.
     *
     * Bounded by MCG_CAP's own bank count, and only banks with STATUS.VAL (bit
     * 63) are printed — an all-banks dump on a 32-bank CPU would bury the one
     * line that matters under 31 zeros. */
    if (r->vector == 18) {
        uint32_t rep = g_mce_report;         /* what cpu_enable_mce found */
        uint64_t st  = cpu_rdmsr(0x17Au);    /* IA32_MCG_STATUS */
        kputs("MCE: mcg_status=");
        kputhex(st);
        kputs(" ripv=");
        kputdec((st & 1ull) ? 1u : 0u);      /* bit0 RIPV: is RIP trustworthy? */
        kputs(" eipv=");
        kputdec((st & 2ull) ? 1u : 0u);
        kputs(" mcip=");
        kputdec((st & 4ull) ? 1u : 0u);
        kputs("\r\n");
        unsigned banks = (rep >> 8) & 0xFFu;
        for (unsigned i = 0; i < banks; i++) {
            uint64_t bs = cpu_rdmsr(0x401u + 4u * i);
            if (!(bs & (1ull << 63)))        /* STATUS.VAL — nothing logged here */
                continue;
            kputs("MCE: bank=");
            kputdec(i);
            kputs(" status=");
            kputhex(bs);
            if (bs & (1ull << 58)) {         /* ADDRV */
                kputs(" addr=");
                kputhex(cpu_rdmsr(0x402u + 4u * i));
            }
            if (bs & (1ull << 59)) {         /* MISCV */
                kputs(" misc=");
                kputhex(cpu_rdmsr(0x403u + 4u * i));
            }
            kputs("\r\n");
        }
    }

    if (r->vector == 6 && (r->cs & 3) == 0)
        harden_report(r);                   /* DDR-1232: one of the kernel's own checks? */
#if SAN_UB
    { extern void ub_beat(void); ub_beat(); }   /* what was found before this */
#endif

    g_panic_stage = 3;                      /* exception identified */
    dump_line("RIP=", kaslr_unslide(r->rip));   /* DDR-1179 A2: link-time, for sym_at.sh */
    dump_line("CS =", r->cs);
    dump_line("RFLAGS=", r->rflags);
    dump_line("RSP=", r->rsp);
    if (r->vector == 14)
        dump_line("CR2=", read_cr2());

    dump_line("RAX=", r->rax);
    dump_line("RBX=", r->rbx);
    dump_line("RCX=", r->rcx);
    dump_line("RDX=", r->rdx);
    dump_line("RSI=", r->rsi);
    dump_line("RDI=", r->rdi);
    dump_line("RBP=", r->rbp);
    dump_line("R8 =", r->r8);
    dump_line("R9 =", r->r9);
    dump_line("R10=", r->r10);
    dump_line("R11=", r->r11);
    dump_line("R12=", r->r12);
    dump_line("R13=", r->r13);
    dump_line("R14=", r->r14);
    dump_line("R15=", r->r15);

    kputs("backtrace:\r\n");
    /* DDR-1079: BOUNDED. This walk used to test `bp != 0` and nothing else, so a
     * garbage frame pointer dereferenced straight through — and CI 34051826587
     * shard 4 caught it doing exactly that: `loser_vec=13` (#GP, which for a
     * plain `mov 0x8(%rax),%rdi` means a NON-CANONICAL address; a bad but
     * canonical one would be #PF/14) at `loser_rip=0xFFFFFFFF8000C3A6` =
     * isr_dispatch+0xE86, the `kputhex(bp[1])` load below.
     *
     * The consequence is worse than a truncated report. A fault HERE re-enters
     * the panic path, loses the CAS to THIS CPU's own earlier claim, and halts
     * in `for(;;) cli; hlt` — so the CPU that was diagnosing the machine becomes
     * a frozen CPU, its ticks stop, and its MSI-X-routed block completions
     * strand (`[vblk] compl wait timeout dest_cpu=`). The panic dump dies
     * half-written at the point where it would have named the original fault.
     *
     * The checks are not invented here: the NMI walker at :638-651 in this same
     * file already bounds every link and says why — "so a garbage rbp cannot
     * fault us in NMI context, where a #PF would be the end of the report."
     * That reasoning applies with more force on the panic path, where a fault is
     * the end of the report AND costs the machine a CPU. 16384 is STACK_SIZE
     * (sched.c:15), hardcoded here as the NMI walker already hardcodes it.
     *
     * Ring-3 guard for the NMI walker's stated reason: if the frame belongs to
     * ring 3 then rsp/rbp are user values and the range bound proves nothing.
     * Ring-3 faults do not reach this path today (:703 routes them to
     * sched_exit), so this costs nothing and removes the assumption. */
    if ((r->cs & 3u) == 0) {
        uint64_t fp = r->rbp, lo = r->rsp, hi = r->rsp + 16384u;
        int printed = 0;
        for (int i = 0; i < 8; i++) {
            if (fp < lo || fp >= hi || (fp & 7u)) {
                /* Say WHY it stopped. A truncated chain and a chain that ended
                 * cleanly are otherwise the same two lines, and the difference
                 * is the whole diagnosis (DDR-1049's rule that an absence must
                 * name itself). fp is PRINTED, never dereferenced. */
                kputs("  <frame chain ends: fp=");
                kputhex(fp);
                kputs(">\r\n");
                break;
            }
            const uint64_t *f = (const uint64_t *)(uintptr_t)fp;
            kputs("  ");
            kputhex(kaslr_unslide(f[1]));   /* saved return address, link-time */
            kputs("\r\n");
            printed++;
            uint64_t nfp = f[0];
            if (nfp <= fp) {            /* chain must grow upward, and 0 ends it */
                kputs("  <frame chain ends: fp=");
                kputhex(nfp);
                kputs(">\r\n");
                break;
            }
            fp = nfp;
        }
        if (!printed)
            kputs("  <no frames: rbp unusable>\r\n");
    } else {
        kputs("  <ring-3 frame: rbp not walked>\r\n");
    }

    kputs("halting.\r\n");
    for (;;)
        __asm__ volatile("cli; hlt");
}
