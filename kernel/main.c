/* kernel/main.c
 * ===========================================================================
 * NEXUS kernel — long-mode entry point (Phase 2a).
 *
 * Reached in 64-bit long mode, ring 0, on a flat identity map of the low 1 GiB
 * set up by the bootloader. This slice installs the kernel's own GDT and an IDT
 * with handlers for all 32 CPU exceptions, then runs a recoverable #BP self-test
 * to prove the IDT works. Still no allocator, no scheduler, no hardware
 * interrupts (no PIC/APIC) — those are later slices.
 *
 * Built -ffreestanding -mgeneral-regs-only (no SSE), -fno-omit-frame-pointer.
 * ===========================================================================
 */
#include "cred.h"              /* DDR-1222 A3: cred_dup, cred_put */
#include "mac.h"               /* DDR-1225 §15.3: the profile of every agent */
#include "harden.h"            /* DDR-1232: ssp_init, harden_selftest */
#include "mm.h"                /* DDR-1225 P2a: mm_put */
#include "kreloc.h"     /* DDR-1179 A2 */
#include "console.h"
#include "boot_info.h"
#include "irq.h"
#include "power.h"
#include "pmm.h"
#include "kheap.h"
#include "vmm.h"
#include "cap.h"
#include "sched.h"
#include "rcu.h"           /* DDR-1200: RCU_TORTURE self-test (smoke-rcu) */
#include "ipc.h"
#include "bcast.h"
#include "tss.h"
#include "syscall.h"
#include "string.h"
#include "acpi.h"
#include "acpi_os.h"
#include "lapic.h"
#include "ioapic.h"        /* DDR-874: I/O APIC + GSI routing */
#include "ahci.h"          /* DDR-875: AHCI SATA */
#include "e1000e.h"        /* DDR-876: Intel e1000e NIC */
#include "numa.h"          /* DDR-882: SRAT NUMA topology */
#include "pdrive.h"        /* DDR-890: PRADYOS Drive workspace FS */
#include "pstate.h"        /* DDR-892: CPU frequency scaling */
#include "smp.h"
#include "fault_expect.h"   /* DDR-1040: the one-shot expected-fault latch */
#include "percpu.h"
#include "lockdep.h"         /* DDR-1209: LOCKDEP=1 self-test (smoke-lockdep) */
#include "pcie.h"
#include "blk.h"
#include "virtio_blk.h"
#include "install/disk_info.h"   /* DDR-1143: install layout constants */
#include "ledger.h"                /* DDR-1153: installed ledger seed */
#include "virtio_gpu.h"
#include "virtio_input.h"
#include "virtio_net.h"
#include "aether.h"      /* DDR-1141: record the DHCP lease (ACTION_NET_DHCP) */
#include "nvme.h"
#include "hda.h"
#include "xhci.h"
#include "vfs.h"
#include "fat32.h"
#include "sfs.h"
#include "ext4.h"
#include "rtc.h"
#include "elf.h"
#include "uaccess.h"
#include "errno.h"
#include "cpu_mitigations.h"
#include "vdso_page.h"
#include "metric_page.h"  /* F#68/DDR-795: sealed objective root page */
#include "fwcfg.h"        /* DDR-804: per-boot probe selection */
#include "probepack.h"     /* DDR-1215: gate-only probes from the fw_cfg pack */
#include "display.h"      /* DDR-1142: virtio-gpu or UEFI GOP framebuffer */
#include "kimg.h"         /* DDR-1143 §10.4: pristine kernel image */
#include "rng.h"          /* DDR-816: kernel entropy */
#include "vmm_cow.h"
#include "tlb.h"          /* DDR-1177: TLB shootdown */

extern void gdt_init(void);    /* arch/x86_64/cpu.asm */
extern void idt_init(void);    /* kernel/idt.c        */

/* A subsystem guards an operation by demanding a capability with the right. */
static int demo_file_read(struct cap_table *t, cap_t h) {
    if (!cap_validate(t, h, CAP_FILE_R))
        return -1;                       /* -EPERM: no read capability */
    return 0;                            /* would read here */
}

static int cap_check(const char *label, uint32_t got, uint32_t expect) {
    kputs("  ");
    kputs(label);
    kputs(got == expect ? " ok\r\n" : " FAIL\r\n");
    return got == expect;
}

static void cap_test(void) {
    kputs("NEXUS: capability system (NCS) tests\r\n");
    struct cap_table *t = cap_table_create();
    struct cap_table *t2 = cap_table_create();
    int pass = 0, total = 0;

    cap_t h = cap_create(t, RES_FILE, 0x1234, CAP_FILE_R | CAP_FILE_W);
    total++; pass += cap_check("validate R", cap_validate(t, h, CAP_FILE_R), 1);
    total++; pass += cap_check("reject NET (not granted)", cap_validate(t, h, CAP_NET), 0);
    total++; pass += cap_check("guarded read allowed", demo_file_read(t, h) == 0, 1);

    cap_t hr = cap_restrict(t, h, CAP_FILE_R);
    total++; pass += cap_check("restricted: W denied", cap_validate(t, hr, CAP_FILE_W), 0);
    total++; pass += cap_check("restricted: R kept", cap_validate(t, hr, CAP_FILE_R), 1);

    /* Delegating a read-only cap while asking for R|W must NOT amplify. */
    cap_t hd = cap_delegate(t, hr, t2, CAP_FILE_R | CAP_FILE_W);
    total++; pass += cap_check("delegate cannot amplify W", cap_validate(t2, hd, CAP_FILE_W), 0);
    total++; pass += cap_check("delegate keeps R", cap_validate(t2, hd, CAP_FILE_R), 1);

    cap_revoke(t, h);
    total++; pass += cap_check("revoked handle invalid", cap_validate(t, h, CAP_FILE_R), 0);
    total++; pass += cap_check("guarded read now denied", demo_file_read(t, h) == -1, 1);
    total++; pass += cap_check("delegated cap survives revoke", cap_validate(t2, hd, CAP_FILE_R), 1);
    total++; pass += cap_check("restricted cap survives revoke", cap_validate(t, hr, CAP_FILE_R), 1);

    kputs("NEXUS: NCS ");
    kputdec((uint64_t)pass);
    kputs("/");
    kputdec((uint64_t)total);
    kputs(pass == total ? " passed\r\n" : " FAILED\r\n");

    cap_table_destroy(t);
    cap_table_destroy(t2);
}

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Calibrate the TSC against the PIT (100 Hz). Runs before the scheduler is up,
 * so the calibration loop is not preempted. */
static uint64_t calibrate_tsc_hz(void) {
    uint64_t t = g_ticks;
    while (g_ticks == t) { }              /* align to a tick edge */
    uint64_t start = g_ticks;
    uint64_t c0 = rdtsc();
    while (g_ticks < start + 20) { }      /* 20 ticks = 200 ms */
    uint64_t c1 = rdtsc();
    return (c1 - c0) * 5;                  /* per 0.2 s -> per second */
}

/* Bench partner: hands the CPU back so an idle yield() round-trips through
 * exactly two context switches. Exits once the benchmark is done so it stops
 * consuming scheduler slots. */
static volatile int bench_done = 0;
static void bench_partner(void *arg) {
    (void)arg;
    while (!bench_done)
        yield();
}

static void bench_ctx_switch(uint64_t tsc_hz) {
    const uint64_t rounds = 100000;
    uint64_t c0 = rdtsc();
    for (uint64_t i = 0; i < rounds; i++)
        yield();                          /* idle -> partner -> idle = 2 switches */
    uint64_t c1 = rdtsc();
    uint64_t switches = rounds * 2;
    uint64_t cyc = (c1 - c0) / switches;
    kputs("NEXUS: context_switch ~");
    kputdec(cyc);
    kputs(" cycles (~");
    kputdec(tsc_hz ? (cyc * 1000000000ull / tsc_hz) : 0);
    kputs(" ns)  [target <= 1500 ns]\r\n");
}

/* --- IPC demo: a receiver blocks on an endpoint, a sender delivers ---------
 * Both operations are capability-gated; each thread holds only the right it
 * needs. Demonstrates block/wakeup AND capability enforcement. */
static struct ipc_endpoint demo_ep;
#define DEMO_EP_ID 0xABCDull

static void ipc_receiver_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    uint64_t buf[IPC_MSG_WORDS];

    kputs("[recv] blocking on endpoint (no message yet)\r\n");
    /* DDR-961: three-way now that the wait is bounded. -1 is still "cap denied";
     * -ETIMEDOUT is new and must not be folded into it -- a bounded wait that
     * hides its own expiry is worse than an unbounded one. The timeout prints a
     * string no gate asserts on, so an expiry turns the affected gate red rather
     * than passing quietly. */
    int rr = ipc_recv(current_thread->caps, cap, &demo_ep, buf);
    if (rr == 0) {
        kputs("[recv] received: ");
        kputhex(buf[0]);
        kputs(" ");
        kputhex(buf[1]);
        kputs("\r\n");
    } else if (rr == -ETIMEDOUT) {
        kputs("[recv] TIMEOUT\r\n");
    } else {
        kputs("[recv] DENIED\r\n");
    }

    /* Enforcement: a recv-only cap must not be usable to send. */
    uint64_t m[IPC_MSG_WORDS] = { 0, 0, 0, 0 };
    int r = ipc_send(current_thread->caps, cap, &demo_ep, m);
    kputs(r != 0 ? "[recv] send with recv-only cap correctly DENIED\r\n"
                 : "[recv] ERROR: recv-only cap was allowed to send!\r\n");
}

static void ipc_sender_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    for (int i = 0; i < 8; i++)              /* let the receiver block first */
        yield();

    uint64_t msg[IPC_MSG_WORDS] = { 0xFEEDFACECAFEBEEFull, 0x0102030405060708ull, 0, 0 };
    kputs("[send] delivering message\r\n");
    int r = ipc_send(current_thread->caps, cap, &demo_ep, msg);
    kputs(r == 0 ? "[send] delivered\r\n" : "[send] DENIED\r\n");
}

static void ipc_demo(void) {
    ipc_endpoint_init(&demo_ep, DEMO_EP_ID);
    /* DDR-964: BLOCKED until ->arg holds the capability. sched_create() is
     * already on a run queue when it returns, so another CPU's rq_steal can
     * enter the thread before the mint below and read an unwritten ->arg. */
    struct tcb *recv = sched_create_blocked(ipc_receiver_thread, 0, "recv");
    struct tcb *send = sched_create_blocked(ipc_sender_thread, 0, "send");
    if (!recv || !send) {
        kputs("NEXUS: ipc_demo — thread create failed\r\n");
        if (recv) sched_destroy(recv);   /* never ran: still BLOCKED */
        if (send) sched_destroy(send);
        return;
    }
    /* Mint each thread a single, resource-bound capability with only its right. */
    recv->arg = (void *)(uintptr_t)cap_create(recv->caps, RES_IPC, DEMO_EP_ID, CAP_IPC_RECV);
    send->arg = (void *)(uintptr_t)cap_create(send->caps, RES_IPC, DEMO_EP_ID, CAP_IPC_SEND);
    sched_unblock(recv);
    sched_unblock(send);
    kputs("NEXUS: IPC demo — capability-gated recv/send threads\r\n");
}

/* --- Async SPSC ring demo: producer and consumer decoupled by the ring ----- */
#define RING_EP_ID 0x5170ull
#define RING_N 200
static struct ipc_ring demo_ring;

static void ring_producer_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    for (uint64_t i = 1; i <= RING_N; ) {
        int r = ipc_ring_push(current_thread->caps, cap, &demo_ring, i);
        if (r == 0)
            i++;                 /* pushed; advance */
        else if (r == 1)
            yield();             /* ring full; let the consumer drain */
        else {
            kputs("[ring prod] cap DENIED\r\n");
            return;
        }
    }
    kputs("[ring prod] pushed 1..200\r\n");
}

static void ring_consumer_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    uint64_t expect = 1, got, count = 0, errors = 0;
    while (count < RING_N) {
        int r = ipc_ring_pop(current_thread->caps, cap, &demo_ring, &got);
        if (r == 0) {
            if (got != expect)
                errors++;
            expect++;
            count++;
        } else if (r == 1) {
            yield();             /* ring empty; let the producer fill */
        } else {
            kputs("[ring cons] cap DENIED\r\n");
            return;
        }
    }
    kputs("[ring cons] received 200 in-order, errors=");
    kputdec(errors);
    kputs(errors == 0 ? "  (OK)\r\n" : "  (FAIL)\r\n");
}

static void ring_demo(void) {
    ipc_ring_init(&demo_ring, RING_EP_ID);
    /* DDR-964: BLOCKED until ->arg holds the capability (see ipc_demo). */
    struct tcb *prod = sched_create_blocked(ring_producer_thread, 0, "prod");
    struct tcb *cons = sched_create_blocked(ring_consumer_thread, 0, "cons");
    if (!prod || !cons) {
        kputs("NEXUS: ring_demo — thread create failed\r\n");
        if (prod) sched_destroy(prod);   /* never ran: still BLOCKED */
        if (cons) sched_destroy(cons);
        return;
    }
    prod->arg = (void *)(uintptr_t)cap_create(prod->caps, RES_IPC, RING_EP_ID, CAP_IPC_SEND);
    cons->arg = (void *)(uintptr_t)cap_create(cons->caps, RES_IPC, RING_EP_ID, CAP_IPC_RECV);
    sched_unblock(prod);
    sched_unblock(cons);
    kputs("NEXUS: async SPSC ring demo — producer + consumer\r\n");
}

/* --- Sovereign broadcast bus demo: 2 filtered subscribers + a publisher ----- */
#define BUS_EP_ID 0xB05ull
static struct bcast_bus demo_bus;
static struct bcast_subscriber sub_a, sub_b;
static volatile int subs_ready = 0;       /* subscribers bump this once subscribed */

static void sub_approvals_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    bcast_subscribe(current_thread->caps, cap, &demo_bus, &sub_a,
                    EVT_APPROVAL_REQUEST | EVT_MODE_CHANGE);
    subs_ready++;
    for (int i = 0; i < 2; i++) {
        struct bcast_event e;
        if (bcast_wait(&sub_a, &e) == -ETIMEDOUT) {   /* DDR-961 */
            kputs("[sub-approve] TIMEOUT\r\n");
            return;                                   /* e is UNFILLED — do not read it */
        }
        kputs("[sub-approve] event type=");
        kputhex(e.type);
        kputs(" payload=");
        kputhex(e.payload);
        kputs("\r\n");
    }
    kputs("[sub-approve] done (got APPROVAL+MODE, not ALERT)\r\n");
}

static void sub_alerts_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    bcast_subscribe(current_thread->caps, cap, &demo_bus, &sub_b, EVT_RESOURCE_ALERT);
    subs_ready++;
    struct bcast_event e;
    if (bcast_wait(&sub_b, &e) == -ETIMEDOUT) {       /* DDR-961 */
        kputs("[sub-alert] TIMEOUT\r\n");
        return;                                       /* e is UNFILLED — do not read it */
    }
    kputs("[sub-alert] event type=");
    kputhex(e.type);
    kputs("\r\n[sub-alert] done (got only ALERT)\r\n");
}

static void publisher_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    while (subs_ready < 2)                    /* wait until both subscribers register */
        yield();
    bcast_publish(current_thread->caps, cap, &demo_bus, EVT_APPROVAL_REQUEST, 0x1111);
    bcast_publish(current_thread->caps, cap, &demo_bus, EVT_RESOURCE_ALERT, 0x2222);
    bcast_publish(current_thread->caps, cap, &demo_bus, EVT_MODE_CHANGE, 0x3333);
    kputs("[pub] published APPROVAL, ALERT, MODE\r\n");
}

static void bus_demo(void) {
    bcast_bus_init(&demo_bus, BUS_EP_ID);
    /* DDR-964: BLOCKED until ->arg holds the capability (see ipc_demo). The
     * publisher is unblocked LAST so both subscribers are registered before it
     * can broadcast. */
    struct tcb *a = sched_create_blocked(sub_approvals_thread, 0, "sub-approve");
    struct tcb *b = sched_create_blocked(sub_alerts_thread, 0, "sub-alert");
    struct tcb *p = sched_create_blocked(publisher_thread, 0, "pub");
    if (!a || !b || !p) {
        kputs("NEXUS: bus_demo — thread create failed\r\n");
        if (a) sched_destroy(a);         /* never ran: still BLOCKED */
        if (b) sched_destroy(b);
        if (p) sched_destroy(p);
        return;
    }
    a->arg = (void *)(uintptr_t)cap_create(a->caps, RES_IPC, BUS_EP_ID, CAP_IPC_RECV);
    b->arg = (void *)(uintptr_t)cap_create(b->caps, RES_IPC, BUS_EP_ID, CAP_IPC_RECV);
    p->arg = (void *)(uintptr_t)cap_create(p->caps, RES_IPC, BUS_EP_ID, CAP_BROADCAST);
    sched_unblock(a);
    sched_unblock(b);
    sched_unblock(p);
    kputs("NEXUS: broadcast bus demo — 2 filtered subscribers + publisher\r\n");
}

/* --- Phase 5a ring-3 user programs -----------------------------------------
 * The static ELFs are embedded by arch/x86_64/user_image.asm. Each is written
 * to a freshly formatted SFS volume and then loaded BACK from SFS into its own
 * W^X address space (ADR-021) — the legacy RWX-mapped demo is gone. `hello`
 * prints from ring 3 and exits; `wxviol` is the W^X negative regression. */
extern const unsigned char hello_elf[];
extern const unsigned char hello_elf_end[];
extern const unsigned char wx_elf[];
extern const unsigned char wx_elf_end[];
extern const unsigned char systest_elf[];
extern const unsigned char systest_elf_end[];
extern const unsigned char exectest_elf[];
extern const unsigned char exectest_elf_end[];
extern const unsigned char tlstest_elf[];        /* PROC-D: SET_TLS + WRITEV probe */
extern const unsigned char tlstest_elf_end[];
extern const unsigned char cmusl_elf[];          /* PROC-D: first musl C program */
extern const unsigned char cmusl_elf_end[];
extern const unsigned char fputest_elf[];        /* 5d: FPU context-switch test */
extern const unsigned char fputest_elf_end[];
extern const unsigned char init_elf[];           /* 5d: pradyos-init (PID 1) */
extern const unsigned char init_elf_end[];
extern const unsigned char prism_elf[];          /* 5e: PRISM shell */
extern const unsigned char prism_elf_end[];
extern const unsigned char aether_daemon_elf[];  /* L6: AETHER daemon (PID 2) */
extern const unsigned char aether_daemon_elf_end[];
extern const unsigned char printd_elf[], printd_elf_end[];   /* DDR-1247 */
extern const unsigned char agent_base_elf[];     /* L6: AETHER agent template */
extern const unsigned char agent_base_elf_end[];
extern const unsigned char inputtest_elf[];      /* L7: ring-3 keyboard reader */
extern const unsigned char inputtest_elf_end[];
extern const unsigned char compositor_elf[];     /* L7: sovereign-desktop compositor */
extern const unsigned char compositor_elf_end[];
extern const unsigned char surfacetest_elf[];    /* L7: per-client surface test window */
extern const unsigned char surfacetest_elf_end[];
extern const unsigned char surfdestroytest_elf[];    /* L7: surface lifecycle/destroy test (DDR-729) */
extern const unsigned char surfdestroytest_elf_end[];
extern const unsigned char agentmetricstest_elf[];   /* L7: per-agent live metrics probe (DDR-730) */
extern const unsigned char agentmetricstest_elf_end[];
extern const unsigned char capnettest_elf[];         /* L6/7: CAP_NET socket-authority probe (DDR-731) */
extern const unsigned char capnettest_elf_end[];
extern const unsigned char rootmounttest_elf[];      /* fs: per-process root-mount probe (DDR-739) */
extern const unsigned char rootmounttest_elf_end[];
extern const unsigned char fsrmtest_elf[];            /* fs: ring-3 file lifecycle probe (DDR-744) */
extern const unsigned char fsrmtest_elf_end[];
int ps2kbd_selftest(void);                           /* DDR-993 §3: paired-modifier kernel arm */

/* DDR-994 §6 arm B: spins in the REAL mnt_lock against a held scratch mount,
 * so the [yieldstall] line it emits proves the detector is wired to the call
 * site rather than merely callable. Exits once the arming thread releases. */
static void yieldstall_waiter_thread(void *arg) {
    (void)arg;
    vfs_yieldstall_wait();
    kputs("PRADYOS_YIELDSTALL_WAITER_DONE\r\n");
    sched_exit(0);
}
extern const unsigned char egressaudittest_elf[];     /* DDR-801: per-destination egress audit */
extern const unsigned char egressaudittest_elf_end[];
extern const unsigned char sovegresstest_elf[];       /* DDR-800: sovereign-egress audit */
extern const unsigned char sovegresstest_elf_end[];
extern const unsigned char domcaptest_elf[], domcaptest_elf_end[]; /* DDR-1149 */
extern const unsigned char ledgertest_elf[], ledgertest_elf_end[]; /* DDR-1150 */
void ocr_grant(struct tcb *t);                        /* DDR-1149: sys_aether.c */
void uiread_grant(struct tcb *t);                     /* DDR-1254 */
void uiinput_grant(struct tcb *t);
void shell_grant(struct tcb *t);
void tune_grant(struct tcb *t);
void shell_set_volume(int mnt);              /* DDR-1254 P4: sys_shell.c */
void scene_grant(struct tcb *t);
void browse_grant(struct tcb *t);
void exec_grant(struct tcb *t);                       /* DDR-1034: sys_experiment.c */
extern const unsigned char rtcmonotest_elf[];         /* DDR-796: SYS_CLOCK monotonicity */
extern const unsigned char rtcmonotest_elf_end[];
extern const unsigned char metrictest_elf[];          /* F#68/DDR-795: metric-region probe */
extern const unsigned char metrictest_elf_end[];
extern const unsigned char sysinfotest_elf[];         /* sys: SYS_SYSINFO probe (DDR-748) */
extern const unsigned char sysinfotest_elf_end[];
extern const unsigned char timetest_elf[];            /* sys: SYS_TIME probe (DDR-749) */
extern const unsigned char timetest_elf_end[];
extern const unsigned char dmesgtest_elf[];           /* sys: SYS_DMESG probe (DDR-750) */
extern const unsigned char dmesgtest_elf_end[];
extern const unsigned char killtest_elf[];            /* proc: SYS_KILL probe (DDR-755) */
extern const unsigned char killtest_elf_end[];
extern const unsigned char setnametest_elf[];         /* proc: SYS_SETNAME probe (DDR-756) */
extern const unsigned char setnametest_elf_end[];
extern const unsigned char syscallfuzz_elf[];         /* sec: syscall fuzz probe (DDR-758) */
extern const unsigned char syscallfuzz_elf_end[];
extern const unsigned char sfsroottest_elf[];         /* fs: persistent SFS-root probe (DDR-760) */
extern const unsigned char sfsroottest_elf_end[];
extern const unsigned char bigwritetest_elf[];        /* fs: ring-3 large-write probe (DDR-764) */
extern const unsigned char bigwritetest_elf_end[];
/* aether_set_spawn_hook and struct task_budget come from aether.h (DDR-1170). */
void net_init(void);                             /* NET-B: lwip-port/pradyos_net.h */
int  net_dhcp_lease(uint32_t *ip, uint32_t *server);  /* DDR-1141: lwip-port/pradyos_net.h */
void aether_init(void);                          /* Layer 6: kernel/aether/aether.c */
void aether_selftest(void);
void aether_sectest(void);
int  ramdisk_init(unsigned order);    /* DDR-972: memory-backed root for the ISO */
void install_set_console_pid(uint32_t pid);   /* DDR-1143 (install.c) */
/* DDR-842: probe-gated audit-chain fault injection. main.c declares aether
 * entry points locally rather than including aether.h (see the three above). */
void aether_audit_tamper(void);

/* Write an embedded ELF to SFS, read it BACK from SFS, and load it as a ring-3
 * process. Genuinely exercises the filesystem load path (the bytes elf_load
 * parses come from sfs_read, not the embedded image). */
/* `sovereign` grants CAP_SOVEREIGN BEFORE the thread's first run: elf_load now
 * returns the thread BLOCKED, and the unblock happens only after the authority
 * flags are set (DDR-boot-authority-race). */
/* Unchanged entry point for the ~25 callers that keep the default root. */
static struct tcb *user_boot_from_sfs(cap_t cap, int smnt, const char *fname,
                               const unsigned char *elf, const unsigned char *elf_end,
                               int sovereign);

/* DDR-957: `root_mnt >= 0` selects the new thread's root mount BEFORE it is
 * unblocked. That ordering is the whole point -- this helper unblocks
 * internally, so a caller assigning ->root_mnt on the returned pointer would
 * race a thread that is already runnable (see main.c:1831). */
/* DDR-1215 P1: load a gate-only probe from the probe pack, verified against the
 * kernel's pins. Returns the BLOCKED thread (elf_load's contract) or 0. Every
 * failure says so on one line: `skip` and `REFUSED` come from probe_get, and a
 * verified image elf_load rejects prints `LOADFAIL` here (OPEN-11's lesson: a
 * silent failed spawn looks like a probe that ran and said nothing). */
static struct tcb *probe_spawn_args(const char *pin, const char *tname,
                                    const struct exec_args *args) {
    const void *img;
    uint64_t len, pg;
    unsigned order;
    int rc = probe_get(pin, &img, &len, &pg, &order);
    if (rc == -ENOENT || rc == -EACCES)
        return 0;
    struct tcb *t = 0;
    if (rc == 0)
        rc = elf_load_args(img, len, tname, args, &t);   /* A3.2; K4: 0 */
    probe_put(pg, order);
    if (rc == ELF_OK && t)
        return t;
    kline k; kline_init(&k);
    kline_s(&k, "[probe] LOADFAIL "); kline_s(&k, pin);
    kline_s(&k, rc < 0 ? " rc=-" : " rc=");
    kline_d(&k, (uint64_t)(rc < 0 ? -(int64_t)rc : (int64_t)rc));
    kline_s(&k, "\r\n"); kline_emit(&k);
    return 0;
}

static struct tcb *probe_spawn(const char *pin, const char *tname) {
    return probe_spawn_args(pin, tname, 0);
}

/* DDR-1247: the print service, only if a printer is configured. It may use the
 * network as an agent may: CAP_NET, and then only what the allowlist names. */
static void printd_start(cap_t cap, const struct tcb *init) {
    struct vfs_file f;
    struct tcb *t = 0;
    if (vfs_open(cap, vfs_default_mnt(), "/PRINTER.CFG", &f) != 0)
        return;
    int r = elf_load((void *)(uintptr_t)printd_elf,
                     (uint64_t)((uintptr_t)printd_elf_end - (uintptr_t)printd_elf), "PRINTD", &t);
    if (r != ELF_OK || !t) {
        kputs("[print] the service cannot be started\r\n");
        return;
    }
    t->is_net = 1;                                 /* before its first run; PT13: is_sovereign */
    if (init) t->parent_pid = init->pid;
    sched_unblock(t);
}

static struct tcb *user_boot_from_sfs_rooted(cap_t cap, int smnt, const char *fname,
                               const unsigned char *elf, const unsigned char *elf_end,
                               int sovereign, int root_mnt) {
    /* ITEM 47 / B#3 instrument (DDR-886): name every SFS-backed load as it is
     * ENTERED, so a boot that stops mid-block says WHICH load it stopped on.
     * fs_test_thread has been observed reaching stamp A and never stamp C while
     * every already-spawned thread keeps running and printing — i.e. it BLOCKS,
     * it does not crash. Each call below does vfs_create + vfs_write + vfs_read
     * against SFS, so a missed virtio-blk completion under -smp 4 would park it
     * here forever. Without this print the ~440-line window between the last
     * spawn and stamp C cannot be narrowed from a serial log alone. */
    { uint64_t blfl = console_line_lock();       /* DDR-963 §5 */
      kputs("[boot-load] "); kputs(fname); kputs(" t="); kputdec(g_ticks); kputs("\r\n");
      console_line_unlock(blfl); }
    uint64_t elen = (uint64_t)((uintptr_t)elf_end - (uintptr_t)elf);
    struct vfs_file ef;
    if (vfs_create(cap, smnt, fname, &ef) != 0 ||
        vfs_write(cap, &ef, 0, elf, (uint32_t)elen) != (int)elen) {
        kputs("[user] SFS write failed for ");
        kputs(fname);
        kputs("\r\n");
        return 0;
    }
#if SAN_FUZZ
    /* DDR-1264 3.4: no other program. Each that waits by yielding would hold back every new process of the fuzzer
     * for up to a tick. Without init the reaper takes the orphans. */
    if (probe_enabled("fuzzexec"))
        return 0;
#endif
    struct vfs_file rf;
    /* 256 KiB read buffer (order-6) from the PMM pool, matching the EXEC_MAX
     * user-ELF budget (PROC-D / ADR-023). Big buffers come from the PMM pool,
     * never BSS (the low-mem image cap). Freed after the loader copies the
     * image into the new address space. */
    enum { USER_ELF_MAX = 256u * 1024u };
    uint64_t buf = pmm_alloc_pages(6);
    if (!buf) {
        /* DDR-941: was a SILENT return 0. ~30 probes boot through this one
         * function, so an unnamed failure is indistinguishable from a probe
         * that booted fine and then misbehaved — the exact ambiguity that made
         * smoke-wmorder's "never shrank" unreadable. */
        kputs("[boot-load] FAILED ");
        kputs(fname);
        kputs(" reason=no-256k-buf\r\n");
        return 0;
    }
    if (vfs_open(cap, smnt, fname, &rf) != 0) {
        pmm_free_pages(buf, 6);
        return 0;
    }
    uint32_t want = (elen > USER_ELF_MAX) ? USER_ELF_MAX : (uint32_t)elen;
    int n = vfs_read(cap, &rf, 0, (void *)(uintptr_t)buf, want);
    struct tcb *ut = 0;
    int lr = (n > 0)
        ? elf_load((void *)(uintptr_t)buf, (uint64_t)n, fname, &ut)
        : ELF_E_ARGS;
    pmm_free_pages(buf, 6);
    if (lr == ELF_OK) {
        if (sovereign)
            ut->is_sovereign = 1;      /* authority BEFORE the first run */
        if (root_mnt >= 0)
            ut->root_mnt = root_mnt;   /* DDR-957: root BEFORE the first run */
        sched_unblock(ut);             /* elf_load returns the thread BLOCKED */
        kputs("[user] ELF loaded from SFS; ring-3 thread spawned\r\n");
        return ut;
    }
    /* DDR-941: name the file. "ELF load FAILED rc=8" with ~30 probes booting
     * through this function does not say WHICH probe never started, so a gate
     * that later reports a missing behaviour cannot tell "its probe failed to
     * load" from "its probe loaded and then failed". */
    kputs("[boot-load] FAILED ");
    kputs(fname);
    kputs(" reason=elf rc=");
    kputdec((uint64_t)(-lr));
    /* DDR-945: free frames AT THE FAILURE, not 500 ticks later. The [hb] sample
     * cannot answer this: elf_load's ELF_E_NOMEM paths call
     * vmm_destroy_address_space() on the way out, returning up to 2047 frames,
     * so the next heartbeat shows the RECOVERED count and a transient
     * exhaustion is invisible. Reading pmmfree here is the only way to tell
     * "no frames were available" from "frames were available and something
     * else failed". */
    kputs(" pmmfree=");
    kputdec(pmm_free_page_count());
    kputs("\r\n");
    return 0;
}

static struct tcb *user_boot_from_sfs(cap_t cap, int smnt, const char *fname,
                               const unsigned char *elf, const unsigned char *elf_end,
                               int sovereign) {
    return user_boot_from_sfs_rooted(cap, smnt, fname, elf, elf_end, sovereign, -1);
}

/* DDR-SMP-3c-alpha: the boot-time AP-dispatch proof — runs ON each AP. */
static void smp_test_job(void) {
    kline k; kline_init(&k);                         /* DDR-1055 */
    kline_s(&k, "[smp] cpu ");
    kline_d(&k, this_cpu()->cpu_idx);
    kline_s(&k, " job OK\r\n"); kline_emit(&k);
}

/* DDR-SMP-3c-locks-1: cross-CPU wake proof — a BSP thread blocks; an AP job
 * sched_unblocks it (atomic CAS); it resumes on the BSP scheduler. Runs from
 * the (scheduled) FS phase thread — kmain's APIC section predates sched_init
 * (the first placement corrupted via a NULL current_thread; DDR D5). */
static int g_smp_have_aps;
static struct tcb *g_cw_thread;
static void crosswake_thread(void *arg) {
    (void)arg;
    kputs("[smp] cross-wake waiting\r\n");
    sched_block();
    kputs("[smp] cross-wake OK\r\n");
}
static void crosswake_job(void) {
    sched_unblock(g_cw_thread);
}
static void crosswake_proof(void) {
    if (!g_smp_have_aps)
        return;
    g_cw_thread = sched_create(crosswake_thread, 0, "crosswake");
    if (!g_cw_thread)
        return;
    uint64_t dl = g_ticks + 100;
    while (th_state(g_cw_thread) != THREAD_BLOCKED && g_ticks < dl)
        yield();                                 /* let it run + block */
    /* Target a genuine AP (not the BSP): only APs run the mailbox-draining idle
     * loop, so a job posted to the BSP's slot would never run. This proof thread
     * is itself a kernel thread and may run on any CPU now (cap-2b), so we must
     * pick by is_bsp, NOT by "not the current CPU". */
    unsigned ap = 0;
    for (unsigned i = 0; i < lapic_cpu_count(); i++) {
        struct percpu *pc = percpu_get(i);
        if (pc && pc->present && !pc->is_bsp) { ap = i; break; }
    }
    smp_run_on(ap, crosswake_job);
    dl = g_ticks + 100;                          /* let the wake land + run */
    while (th_state(g_cw_thread) == THREAD_BLOCKED && g_ticks < dl)
        yield();
}

/* cap-2b proof: a ring thread actually runs on a non-BSP CPU. Spawn several
 * READY *kernel* probes, kick the APs, and spin (NOT yielding, so this CPU does
 * not run them all) until a probe reports a cpu_idx other than ours. */
static volatile uint32_t g_probe_cpumask;
static void probe_thread(void *arg) {
    (void)arg;
    for (volatile int i = 0; i < 200000; i++)   /* bounded spin; sets our CPU's bit */
        __atomic_or_fetch(&g_probe_cpumask, 1u << (this_cpu()->cpu_idx), __ATOMIC_SEQ_CST);
}
static void smpsched_proof(void) {
    if (!g_smp_have_aps)
        return;
    /* DDR-939: same spawn check as rqstress_proof — a cross-CPU FAIL must not
     * be read as a scheduling defect when no probe thread was ever created. */
    int probe_spawned = 0;
    for (int i = 0; i < 6; i++)
        if (sched_create(probe_thread, 0, "probe"))
            probe_spawned++;
    smp_resched_all();                           /* wake idle APs to pick them up */
    uint32_t self_bit = 1u << this_cpu()->cpu_idx;
    uint64_t dl = g_ticks + 100;
    while (!(g_probe_cpumask & ~self_bit) && g_ticks < dl)
        __asm__ volatile("pause");
    if (g_probe_cpumask & ~self_bit) {
        kputs("[smp] sched cross-CPU OK\r\n");
    } else {
        kputs("[smp] sched cross-CPU FAIL spawned=");   /* DDR-939 */
        kputdec((uint64_t)probe_spawned);
        kputs("/6\r\n");
    }
}

/* DDR-SMP-rq-1 proof: a thread storm across the per-CPU runqueues — 24
 * kernel threads in 3 waves, spread by steal + wake; ALL must complete. */
static volatile uint32_t g_rqs_done;
static void rqstress_worker(void *arg) {
    (void)arg;
    for (volatile int i = 0; i < 50000; i++)
        ;
    __atomic_add_fetch(&g_rqs_done, 1, __ATOMIC_SEQ_CST);
}
static void rqstress_proof(void) {
    /* DDR-939: count successful spawns. `n=0` alone cannot distinguish 24
     * threads that were created and never scheduled (the DDR-936 class) from
     * sched_create returning NULL 24 times — 24 x (TCB + 16 KiB stack) is
     * ~384 KiB of kernel heap requested late in boot. Those are different
     * subsystems. Same check DDR-934 added to the blk probes. */
    int rqs_spawned = 0;
    for (int wave = 0; wave < 3; wave++) {
        for (int i = 0; i < 8; i++)
            if (sched_create(rqstress_worker, 0, "rqs"))
                rqs_spawned++;
        smp_resched_all();
        uint64_t dl = g_ticks + 100;
        while (g_rqs_done < (uint32_t)((wave + 1) * 8) && g_ticks < dl)
            yield();
    }
    /* DDR-885: the per-wave deadlines above are PACING (they keep the waves
     * overlapping, which is the point of the stress) — they must not decide the
     * verdict. Previously the last wave's 100-tick deadline could expire with
     * workers still runnable, and `g_rqs_done == 24` was read immediately,
     * reporting FAIL for threads that were LATE, not lost. Because DDR-785 fails
     * any gate whose boot contains a foreign probe FAIL, that one late wave
     * reddened unrelated gates across several CI shards (run 31803482520 failed
     * smoke-sfs-gc on a docs-only commit).
     *
     * Drain budget = 300 ticks, the same total the three waves already had, so
     * the worst case stays bounded (S2) at ~600 ticks / 6 s — well inside every
     * consuming gate's TIMEOUT_S. The assertion is unchanged: all 24 must land. */
    uint64_t drain_dl = g_ticks + 300;
    while (g_rqs_done < 24 && g_ticks < drain_dl)
        yield();
    if (g_rqs_done == 24) {
        kputs("[smp] rqstress OK\r\n");
    } else {
        /* Report the count — a bare FAIL cannot distinguish "23 landed late"
         * from "the runqueues lost a thread". */
        kputs("[smp] rqstress FAIL n=");
        kputdec(g_rqs_done);
        /* DDR-939: spawned<24 => allocation failure, and the DDR-936 scheduler
         * hunt does not apply to this instance. spawned=24 with n=0 => the
         * threads exist and none ran, which makes this the loudest reproducer
         * of the DDR-936 class (24 threads, and ubcas=/ubrq= are already live). */
        kputs(" spawned=");
        kputdec((uint64_t)rqs_spawned);
        kputs("/24\r\n");
    }
}

/* DDR-BLK-1 proof: two threads keep requests in flight on ONE disk
 * concurrently (each reads its own sector 8x and must round-trip cleanly).
 * Bits 0/1 = reader ok; bits 8/9 = reader error. */
static volatile uint32_t g_mq_done;
static void blkmq_reader(void *arg) {
    unsigned id = (unsigned)(uintptr_t)arg;
    struct blk_device *bd = blk_get(0);
    uint64_t buf = pmm_alloc_page();
    int ok = (bd && buf);
    for (int i = 0; ok && i < 8; i++)
        if (bd->read(bd, id, (void *)(uintptr_t)buf, 1) != 0)
            ok = 0;
    if (buf)
        pmm_free_page(buf);
    __atomic_or_fetch(&g_mq_done, 1u << (ok ? id : id + 8), __ATOMIC_SEQ_CST);
}
static void blkmq_proof(void) {
    /* DDR-934: sched_create returns NULL if the TCB or the 16 KiB stack cannot
     * be allocated. Discarding that made "never created" indistinguishable from
     * "created but never ran" — both surface only as done=0x0. */
    unsigned mq_spawned = 0;
    if (sched_create(blkmq_reader, (void *)0, "mq0")) mq_spawned++;
    if (sched_create(blkmq_reader, (void *)1, "mq1")) mq_spawned++;
    /* DDR-966: kick the APs, matching rqstress_proof. sched_create enqueues on
     * the CALLING CPU's run queue, so another CPU only collects a fresh worker
     * when it next runs its scheduler — and an idle AP sits in hlt until its
     * own timer tick. Without this the BSP burns the deadline below in yield()
     * while runnable workers wait on halted APs, which is exactly the captured
     * `done=0x0 spawned=2/2`: created, never run. */
    smp_resched_all();
    uint64_t dl = g_ticks + 200;
    while ((g_mq_done & 3u) != 3u && !(g_mq_done >> 8) && g_ticks < dl)
        yield();
    /* DDR-886: the loop above is PACING — it must not decide the verdict. A
     * reader that has not landed yet was previously indistinguishable from one
     * that failed its read. Drain with the same 200-tick budget the pacing loop
     * had (worst case 4 s at 100 Hz, far inside this gate's TIMEOUT_S), then
     * report the bitmask: low bit unset = LATE, high bit set = read FAILED. */
    uint64_t drain = g_ticks + 200;
    while ((g_mq_done & 3u) != 3u && !(g_mq_done >> 8) && g_ticks < drain)
        yield();
    if ((g_mq_done & 3u) == 3u) {
        kputs("[blk] multi-inflight OK\r\n");
    } else {
        kputs("[blk] multi-inflight FAIL done=");
        kputhex(g_mq_done);
        kputs(" spawned=");                 /* DDR-934 */
        kputdec(mq_spawned);
        kputs("/2\r\n");
    }
}

/* DDR-759 (M1 SMP audit): concurrent block-read DATA integrity. Unlike
 * blkmq_proof (which only checks read success), each worker verifies the bytes
 * it read match a single-threaded reference checksum for its sector — so a
 * completion mis-routed to the wrong DDR-BLK-1 slot (wrong data) is detected.
 * 4 workers under -smp 4 distribute across CPUs, keeping the 8 slots busy and
 * routing completions to APs (DDR-714C3). */
static volatile uint32_t g_blkint_done;         /* bits 0..3 done, 8..11 error   */
static uint32_t g_blkint_ref[4];                 /* per-sector reference checksum */

static uint32_t blk_sum(const uint8_t *b) {
    uint32_t s = 0;
    for (int i = 0; i < 512; i++)               /* 512-byte sectors (blk.h) */
        s = s * 31u + b[i];
    return s;
}

/* DDR-898: per-worker progress. g_blkint_done is written only at the very END of
 * the worker, so done=0x0 (observed in CI 31907631454) proves "no worker
 * RETURNED" but cannot tell "never scheduled" from "ran and stalled mid-loop".
 * These counters make that distinction directly. */
static volatile uint32_t g_blkint_prog[4];

static void blkint_worker(void *arg) {
    unsigned id = (unsigned)(uintptr_t)arg;
    unsigned sec = id & 3u;
    struct blk_device *bd = blk_get(0);
    uint64_t buf = pmm_alloc_page();
    int ok = (bd && buf);
    for (int i = 0; ok && i < 64; i++) {
        if (bd->read(bd, sec, (void *)(uintptr_t)buf, 1) != 0) { ok = 0; break; }
        if (blk_sum((const uint8_t *)(uintptr_t)buf) != g_blkint_ref[sec]) { ok = 0; break; }
        if (id < 4)
            __atomic_add_fetch(&g_blkint_prog[id], 1, __ATOMIC_RELAXED);
    }
    if (buf)
        pmm_free_page(buf);
    __atomic_or_fetch(&g_blkint_done, 1u << (ok ? id : id + 8), __ATOMIC_SEQ_CST);
}

static void smp_blk_integrity(void) {
    struct blk_device *bd = blk_get(0);
    uint64_t buf = pmm_alloc_page();
    /* DDR-886: three sites emitted the identical "blk integrity FAIL" text, so a
     * resource shortage could not be told from a data mismatch. Each now names
     * itself. */
    if (!bd || !buf) { if (buf) pmm_free_page(buf); kputs("[smp] blk integrity FAIL no-device-or-page\r\n"); return; }
    /* Single-threaded reference: sectors 0..3 are stable read-only boot image. */
    int refok = 1;
    for (unsigned sec = 0; sec < 4; sec++) {
        if (bd->read(bd, sec, (void *)(uintptr_t)buf, 1) != 0) { refok = 0; break; }
        g_blkint_ref[sec] = blk_sum((const uint8_t *)(uintptr_t)buf);
    }
    pmm_free_page(buf);
    if (!refok) { kputs("[smp] blk integrity FAIL reference-read\r\n"); return; }

    /* DDR-934: see blkmq_proof — a discarded sched_create return hides an
     * allocation failure behind the same done=0x0 that a scheduling stall
     * produces. Four workers cost ~4 x 16 KiB of kernel stack, late in boot. */
    unsigned bi_spawned = 0;
    if (sched_create(blkint_worker, (void *)0, "bi0")) bi_spawned++;
    if (sched_create(blkint_worker, (void *)1, "bi1")) bi_spawned++;
    if (sched_create(blkint_worker, (void *)2, "bi2")) bi_spawned++;
    if (sched_create(blkint_worker, (void *)3, "bi3")) bi_spawned++;
    smp_resched_all();                      /* DDR-966: see blkmq_proof */
    uint64_t dl = g_ticks + 400;
    while ((g_blkint_done & 0xfu) != 0xfu && g_ticks < dl)
        yield();
    /* DDR-886: drain before the verdict, same 400-tick budget the pacing loop
     * had (worst case 8 s at 100 Hz). Then report the bitmask so LATE (a low
     * bit unset) is distinguishable from WRONG (a high bit set) — previously
     * both printed the same word, which is why an intermittent CI failure here
     * carried no information. */
    uint64_t drain = g_ticks + 400;
    while ((g_blkint_done & 0xfu) != 0xfu && g_ticks < drain)
        yield();
    if ((g_blkint_done & 0xfu) == 0xfu && !(g_blkint_done >> 8)) {
        kputs("[smp] blk integrity OK\r\n");
    } else {
        kputs("[smp] blk integrity FAIL ");
        kputs((g_blkint_done >> 8) ? "checksum-mismatch" : "workers-late");
        kputs(" done=");
        kputhex(g_blkint_done);
        kputs(" spawned=");                 /* DDR-934 */
        kputdec(bi_spawned);
        kputs("/4");
        /* DDR-930: per-worker completed iterations (of 64). prog=0,0,0,0 means
         * the workers never ran at all (scheduling), any non-zero means they
         * ran and stalled — done= alone cannot tell those apart. */
        kputs(" prog=");
        for (int pi = 0; pi < 4; pi++) {
            if (pi) kputs(",");
            kputdec(g_blkint_prog[pi]);
        }
        kputs("\r\n");
    }
}

/* cap-3 proof: an AP's own LAPIC timer fires (preemption). Read a non-BSP CPU's
 * per-CPU tick counter, wait ~300 ms, and confirm it advanced — under cap-2b
 * (no AP timer) it would stay put. */
static void smppreempt_proof(void) {
    if (!g_smp_have_aps)
        return;
    /* Measure a genuine AP (is_bsp==0): the BSP's timer always ticked, so
     * picking it would not prove AP preemption. This thread may itself run on an
     * AP now (cap-2b), so select by is_bsp, not by "not the current CPU". */
    struct percpu *pc = 0;
    for (unsigned i = 0; i < lapic_cpu_count(); i++) {
        struct percpu *c = percpu_get(i);
        if (c && c->present && !c->is_bsp) { pc = c; break; }
    }
    if (!pc) {
        kputs("[smp] ap preempt FAIL\r\n");
        return;
    }
    uint64_t t0 = pc->ticks;
    uint64_t dl = g_ticks + 30;                  /* ~300 ms of BSP ticks */
    while (g_ticks < dl)
        __asm__ volatile("pause");
    kputs(pc->ticks > t0 ? "[smp] ap preempt OK\r\n" : "[smp] ap preempt FAIL\r\n");
}

/* rq-3 proof: a cross-CPU unblock kicks an IDLE AP (directed wake IPI) so it
 * steals the thread promptly. Let the APs settle to idle, block a probe, then
 * unblock it from here — expect g_resched_ipis to advance AND the probe to run. */
static volatile int g_rp_ran;
static struct tcb *g_rp_thread;
static void resched_probe(void *arg) {
    (void)arg;
    sched_block();
    g_rp_ran = 1;
}
static void smpresched_proof(void) {
    if (!g_smp_have_aps)
        return;
    uint64_t dl = g_ticks + 20;                  /* let APs drain work -> idle */
    while (g_ticks < dl)
        yield();
    uint64_t before = g_resched_ipis;
    g_rp_thread = sched_create(resched_probe, 0, "resched");
    dl = g_ticks + 50;
    while (g_rp_thread && th_state(g_rp_thread) != THREAD_BLOCKED && g_ticks < dl)
        yield();

    /* DDR-1004: ESTABLISH the precondition instead of assuming the settle loop
     * produced it.
     *
     * sched_unblock kicks a CPU only `if (c != self && o && o->present &&
     * o->idle)` (sched.c:1825) -- and says so: "the timer remains the backstop
     * if none is (visibly) idle". The IPI is best-effort BY DESIGN. The 20-tick
     * settle above was only ever a hope that some AP would be idle by now; it
     * never checked. When none was, zero IPIs were sent, the thread still ran on
     * the timer backstop, and this proof printed FAIL on a correct system.
     *
     * That is DDR-883's finding recurring. DDR-883 narrowed the IPI term to
     * cpu_count > 2, but the real precondition is "an idle non-self CPU was
     * visible at unblock", not a CPU count -- so the false failure survived at
     * 4 CPUs, where it is rare enough to look like a flake. Measured: 1 CI
     * failure in 3 runs on tip 30a19ce (`ipis=0 ran=1`, shard 8), 0 in 20 local
     * runs on the same kernel 60b35c96d70253f5.
     *
     * So: wait for an idle non-self CPU, and record whether we ever saw one.
     * This is deliberately NOT a way to make the arm always pass -- see the
     * SKIP branch below, which refuses to report OK when the IPI path was not
     * exercised. */
    int idle_seen = 0;
    /* DDR-1030: hoisted out of the loop so the second sample after
     * sched_unblock asks the same question of the same CPU. */
    struct percpu *self_pc0 = this_cpu();
    int self_idx = self_pc0 ? (int)self_pc0->cpu_idx : 0;
    dl = g_ticks + 50;
    while (g_ticks < dl && !idle_seen) {
        for (int c = 0; c < PERCPU_MAX; c++) {
            struct percpu *o = percpu_get((uint32_t)c);
            /* DDR-1014: `!o->is_bsp` MATCHES THE KERNEL. smp_resched_one
             * declines to kick the BSP, so a BSP counted as an idle candidate
             * here made the proof expect an IPI the kernel would never send --
             * `ipis=0 ran=1 idle=1`, a FAIL on a correct system. That is the
             * artefact this fix has: CI run on 72a474a, shard 5, reddening
             * smoke-percpu-sched (which does not even own the assertion --
             * `resched FAIL` is a GLOBAL_FORBIDDEN entry, DDR-791).
             *
             * DDR-1004 §6.1 predicted a residual here and named the wrong one:
             * it described a timing race (a CPU leaving idle between the sample
             * and the call). That window is real but narrow. THIS one needs no
             * timing at all -- it is a predicate mismatch, and it fires whenever
             * the BSP is the idle CPU. The two loops must ask the same question
             * or the proof is not testing the kernel, it is testing a paraphrase
             * of it. */
            if (c != self_idx && o && o->present && o->idle && !o->is_bsp) {
                idle_seen = 1;
                break;
            }
        }
        if (!idle_seen)
            yield();
    }
    sched_unblock(g_rp_thread);                  /* enqueue here + kick an idle AP */
    /* DDR-1092: capture the KERNEL's own answer to "was a kick owed", HERE and
     * nowhere later. Two separate reasons, and both are load-bearing:
     *
     * (1) SOUNDNESS. `idle_seen` above is the proof's sample taken BEFORE the
     *     call and DDR-1004's own comment calls its window "not zero";
     *     dbg_ub_saw_idle is what sched_unblock's kick loop saw at the instant
     *     it ran. DDR-1064 built that field precisely because the proof "used
     *     to re-derive it from outside the call and COULD NOT" -- and then left
     *     the verdict computed from the racy value it replaced. It is read into
     *     locals so the verdict and the FAIL print cannot disagree.
     *
     * (2) LIFETIME. This read is a use-after-free window and moving it here is
     *     what narrows it. Measured, not reasoned: sched_create sets
     *     parent_pid = 0 (sched.c:1112), pid_alive(0) returns 0 -- "parent_pid
     *     0 == kernel/none -> treat as orphan" (sched.c:1995) -- and the reaper
     *     frees exactly THREAD_ZOMBIE && !waiter && !pid_alive(parent_pid)
     *     (sched.c:2017). So this probe's TCB is precisely what it collects,
     *     and the reaper is already running: sched_start_reaper() is main.c
     *     :3287, fs_test_thread is spawned eight lines later. Reading these in
     *     the verdict block below -- after the probe has certainly exited and
     *     the wait loop has certainly yielded -- is a WIDE window; reading them
     *     here, with no yield between, is a narrow one. NOT ZERO, and DDR-1092
     *     sec.4 records why closing it entirely (a permanently leaked zombie, or
     *     an out-param through a function called from MSI-X interrupt context)
     *     costs more than the residual. */
    int k_idle = g_rp_thread ? (int)g_rp_thread->dbg_ub_saw_idle : 0;
    int k_kick = g_rp_thread ? (int)g_rp_thread->dbg_ub_kicked   : 0;
    /* Both fields are written ONLY as 0 or 1 (sched.c:1895-1907), so anything
     * above 1 means the read is not trustworthy -- a poisoned TCB reads 0xDD
     * (kheap.c:22/174, KHEAP_DEBUG is unconditionally 1) and a recycled one
     * reads whatever its new owner left there, since kmalloc does not zero
     * (§NON-NEGOTIABLE 10). DDR-1077 §3.3 one level down: zero (or garbage)
     * must mean THE MEASUREMENT BROKE, never "the condition held". An invalid
     * read falls through to FAIL, which is the safe direction. */
    int k_valid = (g_rp_thread != 0) && k_idle <= 1 && k_kick <= 1;
    /* DDR-1030 instrument. The comment below already names this residual -- a
     * CPU can leave idle between the sample above and this call, so no kick is
     * owed and the proof FAILs a correct system. CI on bdb41c7, shard 3, printed
     * exactly that shape: `ipis=0 ran=1 idle=1`, in smoke-rqstress-liveness,
     * which does not even own the assertion (`resched FAIL` is GLOBAL_FORBIDDEN,
     * DDR-791) -- and `ran=1` says the property under test HELD.
     *
     * One sample cannot separate that from a genuinely missing kick, because
     * both print idle=1 ipis=0 ran=1. A SECOND sample, taken here, can: an AP
     * still idle at this instant means the kick really was owed and really was
     * not delivered; an AP no longer idle means the precondition evaporated and
     * the FAIL is an artefact of when the first sample was taken.
     *
     * Recorded, not acted on -- the verdict is deliberately unchanged. Turning
     * this case into SKIP would delete the coverage DDR-1014 built, since a
     * genuinely broken kick also prints ran=1 (the thread is picked up a timer
     * tick later instead). The next occurrence decides which it is. */
    int idle_after = 0;
    for (int c = 0; c < PERCPU_MAX; c++) {
        struct percpu *o = percpu_get((uint32_t)c);
        if (c != self_idx && o && o->present && o->idle && !o->is_bsp) {
            idle_after = 1;
            break;
        }
    }
    dl = g_ticks + 50;
    while (!g_rp_ran && g_ticks < dl)
        yield();
    /* DDR-883. The property that must hold is that the unblocked thread RUNS.
     * Requiring an IPI on top of that was over-specified: at -smp 2 there is one
     * AP, the thread is picked up without a cross-CPU kick, and the proof
     * reported FAIL with ipis=0 ran=1 — a correct system failing its own test,
     * deterministically, 5/5. No gate had ever run -smp 2.
     *
     * The IPI term is kept where it is genuinely expected — more than one AP,
     * i.e. cpu_count > 2 — so the cross-CPU kick keeps its coverage at the 3-
     * and 4-CPU configurations every existing SMP gate uses. Both terms are
     * printed on failure because "never ran" and "no IPI needed" demand
     * opposite actions.
     */
    int ipi_expected = (lapic_cpu_count() > 2);
    /* DDR-1004: three outcomes, not two.
     *
     * The IPI is only owed when an idle non-self CPU was actually visible. If
     * none ever was, this boot did not exercise the rq-3 path at all, and both
     * OK and FAIL would be lies -- OK would silently stop testing the kick
     * (the vacuity trap DDR-973 §6 and DDR-996 each caught once), FAIL would
     * blame the scheduler for a precondition the harness failed to create.
     *
     * SKIP carries neither "OK" nor "FAIL", so it trips no GLOBAL_FORBIDDEN
     * entry, and a run of them is visible in the log as the coverage gap it is.
     *
     * DDR-1092 CORRECTS THIS COMMENT, which also claimed SKIP "trips no gate
     * sentinel". It trips exactly one: smoke-resched (Makefile:4106) declares
     * EXTRA_SENTINEL "[smp] resched OK" as a REQUIRED pattern, so a SKIP fails
     * that gate. That is correct and is deliberately left alone -- that gate
     * exists to test the kick, and a boot which never exercised the kick must
     * not pass it, which is this branch's own stated reason for existing. Only
     * the sentence describing it was wrong. The consequence is the trade
     * DDR-1092 makes: a no-kick-owed boot stops reddening whichever of the 179
     * gates happened to boot, under a GLOBAL_FORBIDDEN entry that reads as a
     * scheduler defect, and reddens smoke-resched alone instead.
     *
     * NOTE the residual race, stated rather than hidden: `idle_seen` is sampled
     * just before sched_unblock, and a CPU can leave idle in between. That
     * window is far narrower than the old unconditional assertion, but it is
     * not zero -- so a FAIL with idle=1 is strong evidence and not yet proof. */
    /* DDR-1092: the SKIP condition now also accepts the KERNEL-recorded answer.
     * `!idle_seen` is DDR-1004's racy proxy; `k_valid && !k_idle` is the sound
     * one, and it is the ONLY row of the truth table that moves:
     *   kidle=0         -> the kick loop found nothing to kick, so none was
     *                      owed and this boot did not exercise rq-3   -> SKIP
     *   kidle=1 kkick=0 -> DDR-1014's defect leaves saw_idle=1 by construction
     *                      (that loop DID see idle CPUs, it spent its one
     *                      attempt on the BSP)                        -> FAIL
     *   kidle=1 kkick=1 -> a kick was delivered; ipis= disagreeing means the
     *                      counter is the defect                      -> FAIL
     * so the coverage DDR-1030 §3 and DDR-1064 §6 each refused to delete is
     * preserved -- their objection was to collapsing the WHOLE case to SKIP,
     * because a genuinely broken kick also prints ran=1, and a broken kick does
     * not print kidle=0. This is the EXONERATING direction, which DDR-1074's
     * own table certifies as SOUND; the CONVICTING one it refused to gate on is
     * untouched and still ambiguous. */
    if (g_rp_ran && ipi_expected && g_resched_ipis == before &&
        (!idle_seen || (k_valid && !k_idle))) {
        /* Both skip reasons print, because they are different coverage gaps:
         * idle=0 means the proof never saw an idle AP, idle=1 kidle=0 means it
         * saw one and the kernel did not at the instant that mattered. */
        kputs("[smp] resched SKIP no-idle-ap ran=1 idle=");
        kputdec((uint64_t)idle_seen);
        kputs(" kidle=");
        kputdec((uint64_t)k_idle);
        kputs("\r\n");
    } else if (g_rp_ran && (!ipi_expected || g_resched_ipis > before)) {
        kputs("[smp] resched OK\r\n");
    } else {
        kputs("[smp] resched FAIL ipis=");
        kputdec(g_resched_ipis - before);
        kputs(" ran=");
        kputdec((uint64_t)g_rp_ran);
        kputs(" idle=");                  /* DDR-1004: was the IPI even owed? */
        kputdec((uint64_t)idle_seen);
        kputs(" idle2=");                 /* DDR-1030: ...and was it STILL owed? */
        kputdec((uint64_t)idle_after);
        /* DDR-1064. idle= and idle2= are BOTH racy and in opposite directions:
         * a CPU can leave idle before sched_unblock (DDR-1004) or enter idle
         * after it returns (DDR-1030's own race, unnamed until DDR-1064), so
         * neither establishes that a kick was owed. These two are recorded by
         * sched_unblock's OWN loop at the instant it ran, so they are not racy
         * at all -- READ THESE, not idle=/idle2=, when diagnosing this line.
         *   kidle=0         -> no idle non-self CPU was visible to the kernel;
         *                      no kick was owed and the FAIL is a sampling
         *                      artefact, whatever idle=/idle2= happen to say.
         *   kidle=1 kkick=1 -> a kick WAS delivered; ipis= disagreeing then
         *                      means the counter, not the kick, is the defect.
         *   kidle=1 kkick=0 -> AMBIGUOUS. DDR-1074 CORRECTS THIS LINE, which
         *                      used to read "the only reading that convicts the
         *                      scheduler" -- it does not, and sched_unblock's
         *                      own comment says so in the same commit: that
         *                      loop carries NO !is_bsp filter, and
         *                      smp_resched_one (smp.c:310) returns 0 for the
         *                      BSP, so a BSP-ONLY-IDLE boot prints exactly this
         *                      on a CORRECT kernel -- the DDR-1014 predicate
         *                      mismatch re-armed as a diagnostic instruction.
         *                      A genuinely missed kick prints it too, and these
         *                      fields CANNOT separate the two. Resolve it from
         *                      the capture's [hb] heartbeats and -smp width,
         *                      not from this line.
         *                      A third field (an idle non-BSP CPU was visible)
         *                      was designed and REFUSED -- DDR-1074 sec.3: the
         *                      mutation that would prove it is DDR-1014's own
         *                      defect, which breaks on the idle BSP BEFORE
         *                      reaching the idle AP, so the field reads 0 and
         *                      FALSELY EXONERATES. Recording it soundly needs a
         *                      post-loop scan, i.e. DDR-1030's race verbatim.
         * The verdict deliberately still uses the old terms (DDR-1064 §6):
         * changing a gate's verdict on one capture is how coverage gets deleted
         * (DDR-1012, DDR-973, and DDR-1030 §3 refusing this once already). */
        kputs(" kidle=");
        kputdec((uint64_t)k_idle);
        kputs(" kkick=");
        kputdec((uint64_t)k_kick);
        /* DDR-1092: whether the verdict was allowed to TRUST the two fields
         * above. kvalid=0 means the TCB was freed or recycled under us (a
         * poisoned read prints 221) -- so the FAIL says nothing about the
         * scheduler and everything about the lifetime; those demand opposite
         * actions, which is DDR-883's reason for printing both terms. */
        kputs(" kvalid=");
        kputdec((uint64_t)k_valid);
        kputs("\r\n");
    }
}

/* cap-4 proof: a ring-3 thread runs on an AP. The FS phase has just spawned a
 * fleet of user processes; nudge the APs and poll the flag schedule() sets when
 * a non-BSP CPU claims a user thread. (The flag-then-print split keeps console
 * I/O out of the locked scheduler path.) */
static void smpuser_proof(void) {
    if (!g_smp_have_aps)
        return;
    smp_resched_all();
    uint64_t dl = g_ticks + 200;                 /* up to ~2 s — user procs are live */
    /* DDR-777: entry marker. Its ABSENCE in a failing run means the !g_smp_have_aps
     * guard above returned silently (APs never came up); its presence with no
     * OK/FAIL below means we stalled inside the poll — and the [hb] heartbeat then
     * says whether g_ticks was still advancing (timer stall vs. never resuming
     * from yield()). */
    kputs("[smp] user-on-AP probe t="); kputdec(g_ticks); kputs("\r\n");
    while (!g_user_on_ap && g_ticks < dl)
        yield();
    kputs(g_user_on_ap ? "[smp] user on AP OK t=" : "[smp] user on AP FAIL t=");
    kputdec(g_ticks); kputs("\r\n");
}

/* L6: SYS_SPAWN_AGENT hook. Loads the agent directly from its embedded kernel
 * bytes (NOT from SFS — that mount is gone by scheduler time) and marks the new
 * process CAP_AGENT so it is rate-limited + mem-capped (ADR-026). */
static uint32_t g_aether_daemon_pid;
static long aether_spawn_agent_hook(const char *task, const struct task_budget *b, int slot) {
    struct tcb *ut = 0;
    const void *img = agent_base_elf;
    uint64_t len = (uint64_t)((uintptr_t)agent_base_elf_end - (uintptr_t)agent_base_elf), pg = 0;
    unsigned order = 0;

    /* DDR-1085: hand the CONFIGURED task to the agent as argv[1].
     *
     * This line used to read `(void)task;`. The daemon parses `task=` out of
     * /etc/aether/config, sys_spawn_agent copyinstr's it across the ring boundary
     * into a 64-byte buffer, and the hook then DISCARDED it -- the DDR-1032 shape
     * DDR-877 called "worse than incomplete", invisible because the shipped
     * config's value was byte-identical to agent_base.c's compiled-in fallback,
     * so `task=test` printed the right answer without the string ever arriving.
     *
     * argv[0] is the image name and argv[1] the first argument, DDR-1032b's
     * execv(3) convention. An EMPTY task passes NULL rather than an empty
     * argv[1], so a boot with no config keeps today's frame exactly (argc=1). */
    static const char agent_argv0[] = "AGENT";
    char blob[sizeof agent_argv0 + 64];   /* argv[0] + NUL, then task[64] + NUL */
    struct exec_args ea;
    const struct exec_args *eap = 0;
    if (task && task[0]) {
        unsigned n = 0;
        for (unsigned i = 0; i < sizeof agent_argv0; i++)   /* includes the NUL */
            blob[n++] = agent_argv0[i];
        for (unsigned i = 0; task[i] && n + 1 < sizeof blob; i++)
            blob[n++] = task[i];
        blob[n++] = 0;
        ea.blob = blob; ea.blob_len = n; ea.argc = 2; ea.envc = 0;
        eap = &ea;
    }

    /* DDR-1258: an agent that an agent starts joins its family, or starting one
     * would be the way out of every limit. */
    int fam = aether_family_add(current_thread, 0);                 /* FM9: 0 */
    if (fam < 0)
        return fam;
    /* DDR-1171: the rollback log is allocated BEFORE the load, so a task that
     * asked for rollback can never run without one (a failed page allocation
     * refuses the spawn rather than starting an unlogged task). */
    void *rb = 0;
    if (b && (b->flags & TASK_FLAG_ROLLBACK)) {      /* sovereign only: no family */
        rb = aether_rb_page();
        if (!rb)
            return -1;
    }
    /* DDR-1222 A3: the child runs with its spawner's ids, as fork's does.
     * Copied before the load, so a failure refuses the spawn. */
    if (b && (b->flags & TASK_FLAG_ROLE) && probe_enabled("agentliar") &&
        probe_get("agentliar", &img, &len, &pg, &order) != 0)
        len = 0;                       /* DDR-1258 4.5: the gate's agent, or none */
    struct cred *nc = cred_dup(current_thread->cred);
    if (nc && !mac_prof(nc))           /* DDR-1225 §15.3: the policy's; K32: 0 && */
        mac_set(nc, mac_agent());
    int lr = nc && len ? elf_load_args((void *)(uintptr_t)img, len, "AGENT", eap, &ut) : -1;
    probe_put(pg, order);
    if (lr != ELF_OK || !ut) {
        aether_family_undo(current_thread, 0);
        if (nc)
            cred_put(nc);
        if (rb)
            pmm_free_page((uint64_t)(uintptr_t)rb);
        return -1;
    }
    sched_swap_cred(ut, nc);                                         /* A14: keep own */
    if (sched_ns_join(ut) != 0) {      /* DDR-1225: its namespace has ended */
        struct mm *um = ut->mm;
        aether_family_undo(current_thread, 0);
        sched_destroy(ut);             /* never ran */
        mm_put(um);
        if (rb)
            pmm_free_page((uint64_t)(uintptr_t)rb);
        return -1;
    }
    if (current_thread->cred->euid != 0) {
        kline k; kline_init(&k);
        kline_s(&k, "[aether] agent spawned by euid="); kline_d(&k, current_thread->cred->euid);
        kline_s(&k, " child euid=");                    kline_d(&k, ut->cred->euid);
        kline_s(&k, " .\r\n"); kline_emit(&k);
    }
    ut->rb_log = rb;                   /* still BLOCKED: no syscall has run yet */
    ut->is_agent = 1;                  /* authority BEFORE the first run */
    if (current_thread->fam)
        sched_family_join(ut);
    ut->is_net = 1;                    /* DDR-731: agents are the sanctioned socket users
                                        * (live mode talks to Ollama over SYS_SOCK_*) */
    ut->parent_pid = g_aether_daemon_pid;
    if (b)                             /* DDR-1170: armed while still BLOCKED */
        aether_budget_arm(ut, b);
    if (b && (b->flags & TASK_FLAG_UI_READ))                    /* DDR-1254; UR5: 0 && */
        uiread_grant(ut);
    if (b && (b->flags & TASK_FLAG_UI_INPUT))
        uiinput_grant(ut);
    if (b && (b->flags & TASK_FLAG_SHELL))
        shell_grant(ut);
    if (b && (b->flags & TASK_FLAG_TUNE))
        tune_grant(ut);
    if (b && (b->flags & TASK_FLAG_ROLE)) {
        ut->is_memory = 1;             /* DDR-1256: CAP_MEMORY */
        ut->role_slot = (uint32_t)(slot + 1);
    }
    if (b && (b->flags & TASK_FLAG_EXEC))
        exec_grant(ut);
    sched_unblock(ut);                 /* elf_load returns the thread BLOCKED */
    return (long)ut->pid;
}

/* Place the execve target image on the FAT32 root (the process root for the
 * syscall layer, set by vfs_set_default_mnt below) so the ring-3 systest can
 * SYS_EXECVE("/EXECTEST.ELF"). The FAT32 disk is rebuilt fresh for every gate
 * run, so the file never pre-exists. */
static void fat_place_exec_image(cap_t cap, int mnt) {
    uint64_t elen = (uint64_t)((uintptr_t)exectest_elf_end - (uintptr_t)exectest_elf);
    struct vfs_file ef;
    if (vfs_create(cap, mnt, "/EXECTEST.ELF", &ef) != 0 ||
        vfs_write(cap, &ef, 0, exectest_elf, (uint32_t)elen) != (int)elen)
        kputs("[exec] FAT32 placement of /EXECTEST.ELF failed\r\n");
    else
        kputs("[exec] placed /EXECTEST.ELF for the execve test\r\n");
}

/* Block device test: runs as a thread so virtio-blk I/O can block on its IRQ
 * (interrupt-driven completion, not busy-poll). */
static void blk_test_thread(void *arg) {
    (void)arg;
    if (blk_count() == 0) {
        kputs("[blk] no block device\r\n");
        return;
    }
    uint64_t buf = pmm_alloc_page();
    if (blk_read(0, 0, (void *)(uintptr_t)buf, 1) == 0) {
        uint16_t sig = *(volatile uint16_t *)(uintptr_t)(buf + 510);
        kputs("[blk] read sector 0, boot sig=");
        kputhex(sig);
        kputs(sig == 0xAA55 ? "  (MBR OK)\r\n" : "  (?)\r\n");
    } else {
        kputs("[blk] read sector 0 failed\r\n");
    }

    /* DDR-831: last sector of the 2 MiB (4096-sector) boot image. Past any
     * kernel that fits in the image by construction; `make image` enforces it. */
#define BLK_SCRATCH_LBA 4095u
    /* Write/read round-trip on a scratch sector in the boot disk's padding.
     *
     * DDR-831: this MUST stay past the kernel's on-disk extent. QEMU persists
     * writes back to the image file, so a write inside the kernel region corrupts
     * the kernel — including the probe ELFs incbin'd into .rodata — for every
     * subsequent boot. That is exactly what OPEN-11 was: this test wrote to a
     * hardcoded LBA 1500 chosen when the kernel was capped at 512 sectors; after
     * DDR-827 raised the cap the kernel reached LBA ~1666 and the self-test began
     * writing into it.
     *
     * The scratch sector is now the LAST sector of the image, which is past any
     * kernel that fits in the image by construction, and `make image` enforces
     * that the kernel cannot reach it. Do not replace this with a literal. */
    uint64_t w = pmm_alloc_page(), r = pmm_alloc_page();
    for (int i = 0; i < 512; i++)
        ((volatile uint8_t *)(uintptr_t)w)[i] = (uint8_t)(i * 7 + 3);
    if (!testdisks()) {                  /* DDR-1224: not ours to write */
        kputs(blk_read(0, BLK_SCRATCH_LBA, (void *)(uintptr_t)r, 1) == 0
              ? "[blk] scratch read OK, write skipped: no test disks\r\n"
              : "[blk] scratch read failed, write skipped: no test disks\r\n");
        pmm_free_page(w);
        pmm_free_page(r);
        return;
    }
    int wr = blk_write(0, BLK_SCRATCH_LBA, (void *)(uintptr_t)w, 1);
    int rd = blk_read(0, BLK_SCRATCH_LBA, (void *)(uintptr_t)r, 1);
    int ok = (wr == 0 && rd == 0);
    for (int i = 0; ok && i < 512; i++)
        if (((volatile uint8_t *)(uintptr_t)r)[i] != ((volatile uint8_t *)(uintptr_t)w)[i])
            ok = 0;
    kputs(ok ? "[blk] write/read round-trip OK\r\n" : "[blk] write/read round-trip FAILED\r\n");
}

/* List up to 32 entries of a directory by path (cap-gated). */
static void fs_list(cap_t cap, int mnt, const char *path) {
    char name[VFS_NAME_MAX + 1];               /* DDR-1237 */
    uint32_t sz;
    kputs("[fs] dir ");
    kputs(path);
    kputs(":\r\n");
    for (int i = 0; i < 32 && vfs_readdir(cap, mnt, path, i, name, &sz) == 0; i++) {
        /* DDR-1237 A1: one write, or another task's output can split the line. */
        char line[4 + VFS_NAME_MAX + 2 + 10 + 8];
        uint32_t n = 0, d = 1;
        for (int k = 0; k < 4; k++) line[n++] = ' ';
        for (const char *c = name; *c; c++) line[n++] = *c;
        line[n++] = ' '; line[n++] = ' ';
        while (sz / d >= 10) d *= 10;
        for (; d; d /= 10) line[n++] = (char)('0' + sz / d % 10);
        for (const char *c = " bytes\r\n"; *c; c++) line[n++] = *c;
        kwrite(line, n);
    }
}

/* Open a file by path, read it, and echo its contents (cap-gated). */
static void fs_print_file(cap_t cap, int mnt, const char *path) {
    struct vfs_file f;
    if (vfs_open(cap, mnt, path, &f) != 0) {
        kputs("[fs] ");
        kputs(path);
        kputs(" not found\r\n");
        return;
    }
    uint64_t buf = pmm_alloc_page();
    uint32_t want = (f.size < 4095) ? (uint32_t)f.size : 4095;
    int n = vfs_read(cap, &f, 0, (void *)(uintptr_t)buf, want);
    ((char *)(uintptr_t)buf)[(n > 0) ? n : 0] = 0;
    kputs("[fs] ");
    kputs(path);
    kputs(": \"");
    kputs((char *)(uintptr_t)buf);
    kputs("\"\r\n");
}

/* Exercise the write path: create a file, write to it, read it back, and
 * create+delete a scratch file — all capability-gated (CAP_FS_WRITE). The
 * persistent file (/KOUT.TXT) is left on disk for host-side fsck validation. */
/* DDR-890 A1: what PRADYOS Drive holds stays inside its limit. One line for smoke-fs. */
static __attribute__((noinline, minsize)) void pdrive_limit_proof(cap_t cap, int mnt) {
    enum { BIG = 129 * 1024 };
    static const uint32_t rest[5] = { 65 * 1024, 33 * 1024, 17 * 1024, 9 * 1024, 1 };
    static char name[] = "/LIMIT.A";
    uint64_t saved = current_thread->fs_write_budget;       /* DDR-1214 */
    uint64_t page = pmm_alloc_pages(6);
    const unsigned at = sizeof name - 2;
    struct vfs_file f;
    int held = 0, again = 0, late = -1, hole = -1;
    if (page) {
        uint8_t *b = (uint8_t *)(uintptr_t)page;
        memset(b, 0xA5, BIG);
        current_thread->fs_write_budget = ~0ull;
        /* 129 KiB take 256 KiB of memory: four fit into 1 MiB. */
        for (int i = 0; i < 8; i++) {
            name[at] = (char)('A' + i);
            if (vfs_create(cap, mnt, name, &f) == 0 && vfs_write(cap, &f, 0, b, BIG) == BIG)
                held++;
        }
        /* One goes, one fits. */
        name[at] = 'A';
        (void)vfs_unlink(cap, mnt, name);
        for (int i = 0; i < 3; i++) {
            name[at] = (char)('I' + i);
            if (vfs_create(cap, mnt, name, &f) == 0 && vfs_write(cap, &f, 0, b, BIG) == BIG)
                again++;
        }
        /* Leave 12 KiB. A file of 9,000 bytes takes 16: its last append is refused now, not at write-back. */
        name[at] = 'B';
        (void)vfs_unlink(cap, mnt, name);
        int left = 1;
        for (int i = 0; i < 5; i++) {
            name[at] = (char)('L' + i);
            left = left && vfs_create(cap, mnt, name, &f) == 0 &&
                   vfs_write(cap, &f, 0, b, rest[i]) == (int)rest[i] && vfs_fsync(&f) == 0;
        }
        name[at] = 'Q';
        if (left && vfs_create(cap, mnt, name, &f) == 0 && vfs_write(cap, &f, 0, b, 8000) == 8000) {
            int r = vfs_write(cap, &f, 8000, b, 1000);
            late = vfs_fsync(&f) != 0 || r == 1000;
        }
        for (char c = 'A'; c <= 'Q'; c++) {
            name[at] = c;
            (void)vfs_unlink(cap, mnt, name);
        }
        /* A gap shows zeros, not what the file held before. */
        name[at] = 'Z';
        if (vfs_create(cap, mnt, name, &f) == 0 && vfs_write(cap, &f, 0, b, BIG) == BIG &&
            vfs_create(cap, mnt, name, &f) == 0 && vfs_write(cap, &f, 100 * 1024, b, 1) == 1 &&
            vfs_read(cap, &f, 50000, b, 1) == 1)
            hole = b[0];
        (void)vfs_unlink(cap, mnt, name);
        current_thread->fs_write_budget = saved;
        (void)pmm_free_pages(page, 6);
    }
    kline kl;
    kline_init(&kl);
    kline_s(&kl, "[pdrive] limit held=");  kline_d(&kl, (uint64_t)held);
    kline_s(&kl, " again=");               kline_d(&kl, (uint64_t)again);
    kline_s(&kl, " late=");                kline_s(&kl, late < 0 ? "-" : late ? "1" : "0");
    kline_s(&kl, " hole=");
    if (hole < 0) kline_s(&kl, "-"); else kline_d(&kl, (uint64_t)hole);
    kline_s(&kl, held == 4 && again == 1 && late == 0 && hole == 0 ? " ok=1 .\n" : " ok=0 .\n");
    kline_emit(&kl);
}

/* ADR-032: FS write-budget token-bucket proof (deterministic — no wall-clock
 * loop). (a) A fully DRAINED bucket, after simulated elapsed ticks, refills
 * and permits a write — impossible under the old LIFETIME cap (a spent budget
 * never returned). (b) A drained bucket with NO elapsed ticks still rejects —
 * the rate limit holds (anti-flood). We simulate elapsed time by rewinding
 * fs_budget_tick; the lazy refill in vfs_write does the rest.
 *
 * DDR-1214: the refused write in (b) still stamps fs_budget_tick with the
 * current tick, so the proof used to leave the init thread with an empty bucket
 * dated now: its next writes in that tick failed with -EAGAIN (on the ISO, the
 * SFS self-test and the ELF placement). The proof now saves both fields and
 * gives them back, and OK requires that it did. Out of line and minsize: it
 * runs once, and the LOCKDEP=1 build has little .text to spare. */
static __attribute__((noinline, minsize)) void fs_budget_proof(cap_t cap, int mnt) {
    uint64_t bp = pmm_alloc_page();              /* 4 KiB */
    if (!bp)
        return;
    uint64_t saved_budget = current_thread->fs_write_budget;   /* DDR-1214 */
    uint64_t saved_tick   = current_thread->fs_budget_tick;
    memset((void *)(uintptr_t)bp, 0xB6, 4096);
    struct vfs_file bf;
    int ok_refill = 0, ok_limit = 0;
    if (vfs_create(cap, mnt, "/BUDGET.TMP", &bf) == 0) {
        current_thread->fs_write_budget = 0;                 /* spent */
        current_thread->fs_budget_tick  =
            (g_ticks > 8) ? g_ticks - 8 : 0;                 /* 8 ticks elapsed */
        ok_refill = (vfs_write(cap, &bf, 0, (void *)(uintptr_t)bp, 4096) == 4096);

        current_thread->fs_write_budget = 0;                 /* spent again */
        current_thread->fs_budget_tick  = g_ticks + 1000000; /* no time can have
                                                elapsed past a far-future mark →
                                                no refill (race-free) */
        ok_limit = (vfs_write(cap, &bf, 0, (void *)(uintptr_t)bp, 4096) < 0);
        vfs_unlink(cap, mnt, "/BUDGET.TMP");
    }
    pmm_free_page(bp);
    current_thread->fs_write_budget = saved_budget;            /* DDR-1214 */
    current_thread->fs_budget_tick  = saved_tick;
    int ok_restore = current_thread->fs_write_budget == saved_budget &&
                     current_thread->fs_budget_tick == saved_tick;
    kputs((ok_refill && ok_limit && ok_restore) ? "PRADYOS_FS_BUDGET_OK\r\n"
                                                : "PRADYOS_FS_BUDGET_FAIL\r\n");
}

static void fs_write_test(cap_t cap, int mnt) {
    const char *msg = "kernel wrote this";
    uint32_t mlen = 0;
    while (msg[mlen]) mlen++;

    struct vfs_file f;
    if (vfs_create(cap, mnt, "/KOUT.TXT", &f) != 0) {
        kputs("[fs] create /KOUT.TXT failed\r\n");
    } else {
        int w = vfs_write(cap, &f, 0, msg, mlen);
        kputs("[fs] wrote /KOUT.TXT (");
        kputdec((w > 0) ? (uint64_t)w : 0);
        kputs(" bytes)\r\n");
        struct vfs_file g;
        if (vfs_open(cap, mnt, "/KOUT.TXT", &g) == 0) {
            uint64_t buf = pmm_alloc_page();
            int n = vfs_read(cap, &g, 0, (void *)(uintptr_t)buf, 4095);
            ((char *)(uintptr_t)buf)[(n > 0) ? n : 0] = 0;
            kputs("[fs] /KOUT.TXT readback: \"");
            kputs((char *)(uintptr_t)buf);
            kputs("\"\r\n");
        }
    }

    /* exercise create + delete on a scratch file */
    if (vfs_create(cap, mnt, "/TMP.TXT", &f) == 0) {
        vfs_write(cap, &f, 0, "temp", 4);
        if (vfs_unlink(cap, mnt, "/TMP.TXT") == 0)
            kputs("[fs] created+deleted /TMP.TXT OK\r\n");
    }
}

/* VFS/FAT32 test: mount, list directories, read files — including a nested
 * path through a subdirectory — all capability-gated. */
/* DDR-1143 §4.1 — partition sub-device + MBR parser self-test (smoke-part).
 *
 * Built on a private 256 KiB ramdisk so it writes nothing a gate owns. Every
 * arm prints what it measured and the gate judges (DDR-1020): no arm returns
 * early, so a failure in one cannot hide another.
 *
 * Layout: 512 sectors; P1 type 0xEF at 64+128, P2 type 0xDA at 192+320 (which
 * ends exactly at the disk end), and a third entry at 400+200 that overruns the
 * disk and MUST be skipped by the parser.
 *
 * The arms and the mutant each exists for:
 *   mbr    parse finds exactly the two in-range entries        (entry trusted)
 *   sig    a table without 0x55AA is refused                   (sig not checked)
 *   mk     creation past the parent end / at LBA 2^64-1 refused (create unchecked)
 *   off    P2 LBA 0 is parent LBA 192, and sector 0 survives   (offset dropped)
 *   bnd    P1 LBA 128 is refused even though the PARENT has it (bound = parent)
 *   wrap   LBA 2^64-1 count 1 refused                          (lba+count form)
 *   sfs    SFS formats and mounts on P2, and P1 is untouched   (the §4.1 claim)
 */
static uint64_t g_bc_t0, g_bc_b0;           /* DDR-1143 §10.2 cost stamp */

/* DDR-1143 §10.2 -- the ORDERING trace device. A blk_device that forwards to a
 * parent and records every WRITE and FLUSH as one letter, classifying a write
 * by the SFS block it lands in against the mounted volume's own layout:
 *   S = block 0 (superblock, the commit point)   J = the journal block
 *   L = a free-list block                        D = anything else
 * The list alternates between two blocks (DDR-1213 P2a) and the superblock
 * names only one, so a block that starts with the list magic is also L
 * (DDR-1213 P2a.4).
 *   F = a flush
 * Reads are not recorded; they order nothing. The letters, not a count, are
 * the assertion: "one flush happened" is satisfied by a flush in the wrong
 * place, and the defect a barrier prevents is precisely an ordering. */
struct trace_dev {
    struct blk_device  bd;
    struct blk_device *parent;
    uint64_t           jblk, lblk;
    char               log[96];
    unsigned           n;
};
static struct trace_dev g_trace;

static void trace_put(struct trace_dev *t, char c) {
    if (t->n + 1 < sizeof t->log) { t->log[t->n++] = c; t->log[t->n] = 0; }
    else t->log[sizeof t->log - 2] = '+';        /* overflow names itself */
}
static int trace_read(struct blk_device *bd, uint64_t lba, void *buf, uint32_t count) {
    struct trace_dev *t = (struct trace_dev *)bd->drv;
    return t->parent->read(t->parent, lba, buf, count);
}
static int trace_write(struct blk_device *bd, uint64_t lba, const void *buf, uint32_t count) {
    struct trace_dev *t = (struct trace_dev *)bd->drv;
    uint64_t blk = lba / 8;                       /* SFS: 8 sectors per block */
    int lst = blk == t->lblk || *(const uint32_t *)buf == SFS_FREELIST_MAGIC;
    trace_put(t, blk == 0 ? 'S' : blk == t->jblk ? 'J' : lst ? 'L' : 'D');
    return t->parent->write(t->parent, lba, buf, count);
}
static int trace_flush(struct blk_device *bd) {
    struct trace_dev *t = (struct trace_dev *)bd->drv;
    trace_put(t, 'F');
    return t->parent->flush ? t->parent->flush(t->parent) : -ENOSYS;
}
static void trace_reset(struct trace_dev *t) { t->n = 0; t->log[0] = 0; }

/* 1 iff every S in the log is immediately followed by F (the tail barrier). */
static int trace_tail_ok(const struct trace_dev *t) {
    int seen = 0;
    for (unsigned i = 0; i < t->n; i++)
        if (t->log[i] == 'S') { seen = 1; if (i + 1 >= t->n || t->log[i + 1] != 'F') return 0; }
    return seen;
}

static void part_selftest(cap_t cap) {
    int rd = ramdisk_init(6);                       /* 64 pages = 512 sectors */
    uint64_t pg = pmm_alloc_page();
    if (rd < 0 || !pg) {
        kputs("PART FAIL: no scratch ramdisk or page\r\n");
        return;
    }
    uint8_t *b = (uint8_t *)(uintptr_t)pg;
    struct blk_device *pd = blk_get((unsigned)rd);
    int ok = 1;

    /* mbr / sig */
    memset(b, 0, 512);
    blk_mbr_set(b, 0, 0xEF, 0x80, 64, 128);
    blk_mbr_set(b, 1, 0xDA, 0x00, 192, 320);
    blk_mbr_set(b, 2, 0x83, 0x00, 400, 200);        /* overruns: must be skipped */
    pd->write(pd, 0, b, 1);
    memset(b, 0, 512);
    pd->read(pd, 0, b, 1);
    struct mbr_part mp[4];
    int n = blk_mbr_parse(b, pd->capacity_sectors, mp);
    int mbr_ok = n == 2 && mp[0].index == 0 && mp[0].type == 0xEF && mp[0].lba == 64 &&
                 mp[0].count == 128 && mp[0].boot == 0x80 && mp[1].index == 1 &&
                 mp[1].type == 0xDA && mp[1].lba == 192 && mp[1].count == 320;
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] mbr n=");
      kline_d(&k, (uint64_t)(n < 0 ? 99 : n));
      kline_s(&k, mbr_ok ? " ok\r\n" : " BAD\r\n");
      kline_emit(&k); }
    b[511] = 0x00;
    int sig = blk_mbr_parse(b, pd->capacity_sectors, mp);
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] sig rc=");
      kline_s(&k, sig == -EINVAL ? "-EINVAL" : "accepted");
      kline_s(&k, "\r\n");
      kline_emit(&k); }
    ok &= mbr_ok && sig == -EINVAL;

    /* mk */
    int mk1 = blk_part_create((unsigned)rd, 192, 321);
    int mk2 = blk_part_create((unsigned)rd, ~0ull, 1);
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] mk over=");
      kline_s(&k, mk1 == -EINVAL ? "-EINVAL" : "created");
      kline_s(&k, " wrap=");
      kline_s(&k, mk2 == -EINVAL ? "-EINVAL" : "created");
      kline_s(&k, "\r\n");
      kline_emit(&k); }
    ok &= mk1 == -EINVAL && mk2 == -EINVAL;

    int p1 = blk_part_create((unsigned)rd, 64, 128);
    int p2 = blk_part_create((unsigned)rd, 192, 320);
    if (p1 < 0 || p2 < 0) {
        kputs("PART FAIL: create p1/p2\r\n");
        return;
    }
    struct blk_device *d1 = blk_get((unsigned)p1), *d2 = blk_get((unsigned)p2);

    /* off: a marker through P2 LBA 0 must land on parent LBA 192, and parent
     * sector 0 (the table) must still carry its signature. */
    memset(b, 0xB2, 512);
    int w = d2->write(d2, 0, b, 1);
    memset(b, 0, 512);
    pd->read(pd, 192, b, 1);
    int at192 = b[0] == 0xB2 && b[511] == 0xB2;
    pd->read(pd, 0, b, 1);
    int mbr_intact = b[510] == 0x55 && b[446 + 4] == 0xEF;
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] off w=");
      kline_d(&k, (uint64_t)(w == 0 ? 0 : 1));
      kline_s(&k, " parent192=");
      kline_s(&k, at192 ? "marker" : "missing");
      kline_s(&k, " sector0=");
      kline_s(&k, mbr_intact ? "intact" : "clobbered");
      kline_s(&k, "\r\n");
      kline_emit(&k); }
    ok &= w == 0 && at192 && mbr_intact;

    /* bnd: P1 is 128 sectors, so LBA 128 is P2's first sector in the parent.
     * A bound taken from the PARENT would let this write through and
     * overwrite the marker at parent 192. */
    memset(b, 0x11, 512);
    int bw = d1->write(d1, 128, b, 1);
    int br = d1->read(d1, 127, b, 2);
    int last = d1->read(d1, 127, b, 1);
    memset(b, 0, 512);
    pd->read(pd, 192, b, 1);
    int kept = b[0] == 0xB2;
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] bnd w128=");
      kline_s(&k, bw == -EINVAL ? "-EINVAL" : "written");
      kline_s(&k, " r127x2=");
      kline_s(&k, br == -EINVAL ? "-EINVAL" : "read");
      kline_s(&k, " r127=");
      kline_d(&k, (uint64_t)(last == 0 ? 0 : 1));
      kline_s(&k, " neighbour=");
      kline_s(&k, kept ? "kept" : "overwritten");
      kline_s(&k, "\r\n");
      kline_emit(&k); }
    ok &= bw == -EINVAL && br == -EINVAL && last == 0 && kept;

    /* wrap */
    int wr = d2->read(d2, ~0ull, b, 1);
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] wrap rc=");
      kline_s(&k, wr == -EINVAL ? "-EINVAL" : "read");
      kline_s(&k, "\r\n");
      kline_emit(&k); }
    ok &= wr == -EINVAL;

    /* sfs: format and mount on P2; P1 must be untouched by it. */
    memset(b, 0x5A, 512);
    for (unsigned s = 0; s < 128; s++) d1->write(d1, s, b, 1);
    int f  = sfs_format(d2);
    int mt = vfs_mount((unsigned)p2);
    unsigned p1bad = 0;
    for (unsigned s = 0; s < 128; s++) {
        d1->read(d1, s, b, 1);
        for (unsigned k = 0; k < 512; k++) if (b[k] != 0x5A) { p1bad++; break; }
    }
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] sfs format=");
      kline_d(&k, (uint64_t)(f == 0 ? 0 : 1));
      kline_s(&k, " mount=");
      kline_s(&k, mt >= 0 ? "ok" : "fail");
      kline_s(&k, " p1_dirty=");
      kline_d(&k, p1bad);
      kline_s(&k, "\r\n");
      kline_emit(&k); }
    ok &= f == 0 && mt >= 0 && p1bad == 0;

    /* DDR-1143 §10.2 -- barrier ORDER at the block interface. The trace device
     * wraps P2 and SFS is re-formatted THROUGH it, so every write and flush SFS
     * issues is recorded. P2's earlier mount is released first: two live
     * contexts on one volume would each keep their own allocator. */
    if (mt >= 0) vfs_unmount(mt);
    struct trace_dev *t = &g_trace;
    t->parent = d2;
    t->jblk = 0; t->lblk = 0;
    t->bd.name = "trace";
    t->bd.capacity_sectors = d2->capacity_sectors;
    t->bd.read = trace_read; t->bd.write = trace_write; t->bd.flush = trace_flush;
    t->bd.drv = t;
    unsigned tidx = blk_count();
    blk_register(&t->bd);
    int tm = -1;
    int tr_ok = blk_count() == tidx + 1 && sfs_format(&t->bd) == 0 &&
                (tm = vfs_mount(tidx)) >= 0;
    /* One warm-up commit allocates the free-list block; read the layout back
     * off the device so the classifier uses the volume's OWN numbers. */
    struct vfs_file tf;
    if (tr_ok) tr_ok = vfs_create(cap, tm, "/W.TXT", &tf) == 0;
    if (tr_ok) {
        d2->read(d2, 0, b, 1);
        const struct sfs_superblock *sb = (const struct sfs_superblock *)b;
        t->jblk = sb->txn_log_start;
        t->lblk = sb->free_extent_tree;
        tr_ok = t->jblk != 0 && t->lblk != 0;
    }
    char plain[96], txn[96];
    plain[0] = txn[0] = 0;
    int ptail = 0, ttail = 0;
    if (tr_ok) {                                  /* plain: one non-txn create */
        trace_reset(t);
        tr_ok = vfs_create(cap, tm, "/P.TXT", &tf) == 0;
        memcpy(plain, t->log, t->n + 1);
        ptail = trace_tail_ok(t);
    }
    if (tr_ok) {                                  /* txn: the COMMIT window only */
        tr_ok = vfs_txn_begin(cap, tm) == 0 && vfs_create(cap, tm, "/T.TXT", &tf) == 0;
        trace_reset(t);
        if (tr_ok) tr_ok = vfs_txn_commit(cap, tm) == 0;
        memcpy(txn, t->log, t->n + 1);
        ttail = trace_tail_ok(t);
    }
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] trace plain=");
      kline_s(&k, plain[0] ? plain : "-");
      kline_s(&k, " txn=");
      kline_s(&k, txn[0] ? txn : "-");
      kline_s(&k, " tail=");
      kline_s(&k, ptail && ttail ? "ok" : "BAD");
      kline_s(&k, " setup=");
      kline_s(&k, tr_ok ? "ok" : "fail");
      kline_s(&k, "\r\n");
      kline_emit(&k); }
    ok &= tr_ok && ptail && ttail;

    /* virtio: a flush on a REAL device is accepted, and every flush the
     * system has issued so far completed with status 0. That it reached stable
     * media is not observable from a guest (DDR-1143 §7). */
    int neg = -1, vrc = -1;
    uint32_t iss = 0, fok = 0;
    for (unsigned i = 0; i < blk_count(); i++) {
        struct blk_device *vd = blk_get(i);
        if (vd && vd->name && strcmp(vd->name, "virtio-blk") == 0) { vrc = blk_flush(i); break; }
    }
    virtio_blk_flush_stats(&neg, &iss, &fok);
    { kline k; kline_init(&k);                     /* DDR-1055, DDR-1194 */
      kline_s(&k, "[part] virtio neg=");
      kline_d(&k, (uint64_t)(neg < 0 ? 9 : neg));
      kline_s(&k, " flush=");
      kline_s(&k, vrc == 0 ? "0" : "FAIL");
      kline_s(&k, " issued=ok=");
      kline_s(&k, iss == fok && iss > 0 ? "yes" : "NO");
      kline_s(&k, "\r\n");
      kline_emit(&k); }
    ok &= neg == 1 && vrc == 0 && iss == fok && iss > 0;

    pmm_free_page(pg);
    kputs(ok ? "PRADYOS_PART_OK\r\n" : "PART FAIL: an arm above did not hold\r\n");
}

/* DDR-1143 sec.10.9 / piece 6: the ONE-DISK decisions. They live HERE, not
 * beside DDR-972's kmain branch, because virtio-blk reads sleep on their
 * completion IRQ through the scheduler and kmain runs before it is live.
 * Taken only with exactly ONE disk -- every gate boots with pradyos.img (an MBR
 * WITHOUT the 'PRDI' signature) as blk0 plus data disks, so no gate takes
 * either branch. Both branches rebuild the ISO topology exactly:
 * blk0 = the real disk (not mountable), blk1 = the SFS root, blk2 = scratch.
 *
 *   sector 0 all zero           -> the blank-disk widening: blk1/blk2 ramdisks
 *   'PRDI' + P2 0xDA + PRDYVOL1 -> an INSTALLED disk: blk1 = P2's SFS, NEVER
 *                                  formatted; blk2 = a scratch ramdisk
 *
 * Returns 1 when the installed root was selected (so fs_test_thread prints
 * the install mark after mounting it). */
/* DDR-1153: load the install's ledger seed from P2 sector 1, kernel-side.
 * The seed never enters a ring-3 buffer; the buffer is zeroed before return.
 * The key is kept only if sha256(keygen(seed).pk) equals the stored digest. */
static void ledger_seed_boot(uint64_t p2, uint8_t *buf) {
    static const char hx[] = "0123456789abcdef";
    if (blk_read(0, p2 + INST_SEED_LBA_OFF, buf, 1) != 0 ||
        memcmp(buf, INST_SEED_MAGIC, 8) != 0 ||
        ((uint32_t)buf[8] | ((uint32_t)buf[9] << 8) |
         ((uint32_t)buf[10] << 16) | ((uint32_t)buf[11] << 24)) != INST_SEED_VER) {
        kputs("[ledger] no seed\r\n");
        memset(buf, 0, 512);
        return;
    }
    int r = ledger_load_seed_verified(buf + INST_SEED_OFF, buf + INST_SEED_FP_OFF);
    if (r == 0) {
        char line[64] = "[ledger] loaded fp=";
        unsigned n = 19;
        for (unsigned i = 0; i < 8; i++) {
            line[n++] = hx[buf[INST_SEED_FP_OFF + i] >> 4];
            line[n++] = hx[buf[INST_SEED_FP_OFF + i] & 15];
        }
        line[n++] = '\r'; line[n++] = '\n'; line[n] = 0;
        kputs(line);
    } else {
        kputs("[ledger] seed REFUSED\r\n");
    }
    memset(buf, 0, 512);
}

/* DDR-1224: attached disks that are neither test fixtures nor a PRADYOS
 * installation are never mounted or written at boot. The root and the scratch
 * volume are RAM disks registered after them. Without the marker, disk numbers
 * therefore are not fixed: g_root_blk >= 0 means "mount only this one". */
static int      g_root_blk = -1;
static unsigned g_scratch_blk = 2;
static int      g_ram_only;              /* no disk at all: the ISO's three RAM disks */

static void ram_root(void) {
    if (testdisks() || g_ram_only)
        return;
    int root = ramdisk_init(10), scratch = ramdisk_init(10);
    struct blk_device *bd = root >= 0 ? blk_get((unsigned)root) : 0;
    /* A number past the registry when a RAM disk failed: nothing is mounted. */
    g_root_blk = bd && sfs_format(bd) == 0 ? root : (int)blk_count();
    g_scratch_blk = scratch >= 0 ? (unsigned)scratch : blk_count();
    kline k; kline_init(&k);
    kline_s(&k, "[root] RAM root, disks not ours: blk="); kline_d(&k, (uint64_t)g_root_blk);
    kline_s(&k, " scratch blk=");                       kline_d(&k, g_scratch_blk);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

static int disk_root_select(void) {
    if (blk_count() != 1) {
        ram_root();
        return 0;
    }
    uint64_t pg = pmm_alloc_page();
    if (!pg) {
        ram_root();                          /* DDR-1224: unread is not ours */
        return 0;
    }
    const uint8_t *s0 = (const uint8_t *)(uintptr_t)pg;
    int rd = blk_read(0, 0, (void *)(uintptr_t)pg, 1);
    int blank = rd == 0;
    for (unsigned k = 0; blank && k < 512; k++)
        if (s0[k]) blank = 0;
    int installed = 0;
    uint64_t p2 = 0, p2n = 0;
    if (rd == 0 && !blank && s0[510] == 0x55 && s0[511] == 0xAA &&
        memcmp(s0 + DISK_INSTALL_SIG_OFF, DISK_INSTALL_SIG, 4) == 0) {
        struct mbr_part mp[4];
        int n = blk_mbr_parse(s0, blk_get(0)->capacity_sectors, mp);
        for (int i = 0; i < n; i++)
            if (mp[i].index == 1 && mp[i].type == 0xDA) { p2 = mp[i].lba; p2n = mp[i].count; }
        if (p2n > INST_P2_SFS_OFF && blk_read(0, p2, (void *)(uintptr_t)pg, 1) == 0 &&
            memcmp(s0, INST_VOL_MAGIC, 8) == 0) {
            uint32_t flags = (uint32_t)s0[12] | ((uint32_t)s0[13] << 8) |
                             ((uint32_t)s0[14] << 16) | ((uint32_t)s0[15] << 24);
            uint32_t off = (uint32_t)s0[16] | ((uint32_t)s0[17] << 8) |
                           ((uint32_t)s0[18] << 16) | ((uint32_t)s0[19] << 24);
            if (flags != INST_VOL_PLAINTEXT) {
                kputs("[root] encrypted volume: unlock not built\r\n");   /* DDR-1144 hook */
            } else if (off != INST_P2_SFS_OFF) {
                kputs("[root] refused: unknown volume layout\r\n");
            } else {
                installed = 1;
                ledger_seed_boot(p2, (uint8_t *)(uintptr_t)pg);   /* DDR-1153 */
            }
        }
    }
    pmm_free_page(pg);
    if (installed) {
        int pi = blk_part_create(0, p2 + INST_P2_SFS_OFF, p2n - INST_P2_SFS_OFF);   /* blk1 */
        ramdisk_init(10);                                                           /* blk2 */
        if (pi != 1) {
            kputs("[root] P2 sub-device FAILED\r\n");
            return 0;
        }
        kputs("[root] disk p2 lba=");
        kputdec(p2);
        kputs("\r\n");
        return 1;
    }
    if (!blank) {
        ram_root();
        return 0;
    }
    kputs("[ramdisk] blank disk blk0 kept as boot-disk stand-in\r\n");
    int rd_root = ramdisk_init(10);              /* blk1: the root  */
    ramdisk_init(10);                            /* blk2: scratch   */
    /* DDR-1224: "blank" means sector 0 is zero, and a whole-disk ext4 has a zero
     * sector 0. Mount only the RAM disk, never blk0. */
    g_root_blk = rd_root >= 0 ? rd_root : (int)blk_count();
    struct blk_device *rbd = rd_root >= 0 ? blk_get((unsigned)rd_root) : 0;
    if (rbd && sfs_format(rbd) == 0)
        kputs("[ramdisk] formatted SFS — ISO root ready\r\n");
    else
        kputs("[ramdisk] SFS format FAILED — root unusable\r\n");
    return 0;
}

/* Arm P of smoke-install: the mark boot 1's RNG wrote can only be read back
 * if the root really is the installed P2. */
static void install_mark_print(cap_t cap, int mnt) {
    struct vfs_file f;
    char m[17];
    memset(m, 0, sizeof m);
    if (vfs_open(cap, mnt, INST_MARK_PATH, &f) == 0 && vfs_read(cap, &f, 0, m, 16) == 16) {
        kputs("[install] mark nonce=");
        kputs(m);
        kputs("\r\n");
    } else {
        kputs("[install] mark MISSING\r\n");
    }
}

/* DDR-1261, probe `idlewake`: how long the first processor takes to run a thread that an interrupt
 * has made ready while nothing else runs. 300 reads from a disk that answers 1000 times a second at
 * most, then 50 sleeps of 1 ms. Called before anything else is ready. */
static __attribute__((minsize)) void idle_wake_probe(void) {
    static spinlock_t lk = SPINLOCK_INIT;
    uint64_t page = pmm_alloc_page();
    void *sector = (void *)(uintptr_t)page;
    if (!page)
        return;
    int bad = 0, shots = 0;
    uint64_t t0 = ktime_mono_ns(), most = 0;
    for (uint64_t i = 0; i < 300 && !bad; i++) {
        uint64_t t = ktime_mono_ns();
        bad = blk_read(1, i, sector, 1) != 0;
        t = ktime_mono_ns() - t;
        if (t > most)
            most = t;
    }
    uint64_t reads = ktime_mono_ns() - t0;
    t0 = ktime_mono_ns();
    for (int i = 0; i < 50; i++) {
        uint64_t end = ktime_mono_ns() + 1000000;
        int hr = hrt_arm(current_thread, end);
        shots += hr != 0;
        uint64_t fl = spin_lock_irqsave(&lk);
        while (ktime_mono_ns() < end) {
            volatile int done = 0;
            __atomic_store_n(&current_thread->fx_lock, &lk, __ATOMIC_SEQ_CST);
            sched_block_timeout(&lk, &done, 2);
        }
        __atomic_store_n(&current_thread->fx_lock, (spinlock_t *)0, __ATOMIC_SEQ_CST);
        spin_unlock_irqrestore(&lk, fl);
        if (hr)
            hrt_cancel(current_thread);
    }
    uint64_t sleeps = ktime_mono_ns() - t0;
    pmm_free_page(page);
    reads /= 1000000;
    sleeps /= 1000000;
    kline k;
    kline_init(&k);
    kline_s(&k, "[idle] W1 disk ok=");
    kline_d(&k, !bad && reads >= 150 && reads <= 1500);
    kline_s(&k, " . ms=");
    kline_d(&k, reads);
    kline_s(&k, " most_us=");
    kline_d(&k, most / 1000);
    kline_s(&k, " bad=");
    kline_d(&k, (uint64_t)bad);
    kline_s(&k, "\r\n[idle] W2 timer ok=");
    kline_d(&k, shots == 50 && sleeps >= 50 && sleeps <= 500);
    kline_s(&k, " . ms=");
    kline_d(&k, sleeps);
    kline_s(&k, " shots=");
    kline_d(&k, (uint64_t)shots);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}

/* DDR-1214: compiled for size. Boot self-tests only; the LOCKDEP=1 build has
 * little .text before the next 4 KiB step of the size gate. */
static __attribute__((minsize)) void fs_test_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    char dn[VFS_NAME_MAX + 1];                 /* one name from a listing (DDR-1237) */
    if (probe_enabled("idlewake"))
        idle_wake_probe();
#if ZANCHOR_TEST
    /* DDR-1201 §5 (#115), `make smoke-zanchor` only. Run first: the APs are
     * idle (so they steal the collector and this thread off a held CPU) and
     * init does not exist yet (so an exiting kernel thread reparents nobody). */
    {
        struct za_result zr;
        unsigned zcpus = smp_online();
        if (zcpus < 2) {
            kputs("ZANCHOR FAIL: needs 2 CPUs, the unlink must come from another one\r\n");
        } else {
            sched_zanchor_probe(8, &zr);
            kline k; kline_init(&k);
            kline_s(&k, "[zanchor] cpus=");          kline_d(&k, zcpus);
            kline_s(&k, " rounds=");                 kline_d(&k, zr.rounds);
            kline_s(&k, " reap_held=");              kline_d(&k, zr.reap_held);
            kline_s(&k, " destroy_held=");           kline_d(&k, zr.destroy_held);
            kline_s(&k, " hits=");                   kline_d(&k, zr.hits);
            kline_s(&k, " escaped=");                kline_d(&k, zr.escaped);
            kline_s(&k, " aborted=");                kline_d(&k, zr.aborted);
            kline_s(&k, " ring_max=");               kline_d(&k, (uint64_t)ZANCHOR_RING_MAX);
            kline_s(&k, "\r\n"); kline_emit(&k);
            /* Arm A: the state #115 needs was produced, on both unlink paths. */
            kline_init(&k);
            kline_s(&k, "PRADYOS_ZANCHOR_A reap_hit=");   kline_d(&k, zr.reap_hit);
            kline_s(&k, " destroy_hit=");                 kline_d(&k, zr.destroy_hit);
            kline_s(&k, "\r\n"); kline_emit(&k);
            /* Arm B: every sweep on that state came back to its start. It means
             * nothing unless arm A held, so it is withheld otherwise. */
            if (zr.reap_hit != zr.rounds || zr.destroy_hit != zr.rounds) {
                kputs("ZANCHOR FAIL: the window was not forced; arm B would be vacuous\r\n");
            } else if (zr.escaped != 0) {
                kputs("ZANCHOR FAIL: a tick sweep started off the ring and never came back\r\n");
            } else {
                kputs("PRADYOS_ZANCHOR_B escaped=0\r\n");
            }
        }
    }
#endif
#if RCU_TORTURE
    /* DDR-1200 §7 (P5a: arms RA, RB, RC), `make smoke-rcu` only. Run before init
     * exists, while the APs are idle, so each pinned reader owns its CPU. The
     * lines carry the measured values; the gate matches them exactly, so a
     * stall line or an RCU FAIL during the run (stalls, fails) also fails it. */
    {
        struct rcu_torture_result rr;
        rcu_torture(RCU_T_SWAPS, &rr);
        kline k; kline_init(&k);
        kline_s(&k, "[rcu] cpus=");          kline_d(&k, rr.cpus);
        kline_s(&k, " swaps=");              kline_d(&k, rr.swaps);
        kline_s(&k, " poison_seen=");        kline_d(&k, rr.poison_seen);
        kline_s(&k, " sections_min=");       kline_d(&k, rr.sections_min);
        kline_s(&k, " stalls=");             kline_d(&k, rr.stalls);
        kline_s(&k, " fails=");              kline_d(&k, rr.fails);
        kline_s(&k, " aborted=");            kline_d(&k, rr.aborted);
        kline_s(&k, "\r\n"); kline_emit(&k);
        /* Arm RA (and RB: every section is longer than a tick): no reader ever
         * saw its node change, across every swap, on every CPU. */
        kline_init(&k);
        kline_s(&k, "PRADYOS_RCU_A swaps=");  kline_d(&k, rr.swaps);
        kline_s(&k, " poison_seen=");          kline_d(&k, rr.poison_seen);
        kline_s(&k, " cpus=");                 kline_d(&k, rr.cpus);
        kline_s(&k, " stalls=");               kline_d(&k, rr.stalls);
        kline_s(&k, " fails=");                kline_d(&k, rr.fails);
        kline_s(&k, " aborted=");              kline_d(&k, rr.aborted);
        kline_s(&k, "\r\n"); kline_emit(&k);
        /* Arm RC: a reader ran on every ticking CPU, often enough to matter. */
        kline_init(&k);
        kline_s(&k, "PRADYOS_RCU_C seen_cpus=");  kline_d(&k, rr.seen_cpus);
        kline_s(&k, "\r\n"); kline_emit(&k);
    }
    /* DDR-1200 §7 (P5b: arms RD, RE, RF; Amendment 3). Each line starts with
     * the asserted fields, computed here from the measured values, and ends
     * with the values themselves as data. stalls and fails cover the whole
     * run, so a stall line or an RCU FAIL during P5b also fails the gate. */
    {
        struct rcu_p5b_result pr;
        rcu_torture_p5b(&pr);
        uint64_t sweeps = __atomic_load_n(&g_rcu_sw.sweeps, __ATOMIC_RELAXED);
        uint64_t tlock  = __atomic_load_n(&g_rcu_sw.tick_lock, __ATOMIC_RELAXED);
        kline k; kline_init(&k);
        /* RD: no sweep, on any CPU, ever took g_sched_lock. */
        kline_s(&k, "PRADYOS_RCU_D tick_lock="); kline_d(&k, tlock);
        kline_s(&k, " sweeps_ok=");             kline_d(&k, sweeps >= 1000);
        kline_s(&k, " | sweeps=");              kline_d(&k, sweeps);
        kline_s(&k, "\r\n"); kline_emit(&k);
        /* RE: timed waits time out, on time, in every sub-arm. */
        kline_init(&k);
        kline_s(&k, "PRADYOS_RCU_E woke=");     kline_d(&k, pr.woke);
        kline_s(&k, " late_ok=");               kline_d(&k, pr.late_max <= 1);
        kline_s(&k, " sat_armed=");             kline_d(&k, pr.sat_armed);
        kline_s(&k, " sat_woke=");              kline_d(&k, pr.sat_woke);
        kline_s(&k, " sat_late_ok=");           kline_d(&k, pr.sat_late_max <= 1);
        kline_s(&k, " sat_acts_ok=");           kline_d(&k, pr.sat_acts_max > 32);
        kline_s(&k, " rewait_ok=");             kline_d(&k, pr.rewait_ok);
        kline_s(&k, " hol_ok=");                kline_d(&k, pr.hol_woke && pr.hol_late <= 1);
        kline_s(&k, " churn_ok=");              kline_d(&k, pr.churn_woke && pr.churn_late <= 1 && pr.churn_overlap > 0);
        kline_s(&k, " rq_woke_ok=");            kline_d(&k, pr.rq_woke_ok);
        kline_s(&k, " rq_late_ok=");            kline_d(&k, pr.rq_late <= 2);
        kline_s(&k, " rq_contended_ok=");       kline_d(&k, pr.rq_contended > 0);
        kline_s(&k, " aborted=");               kline_d(&k, pr.aborted);
        kline_s(&k, "\r\n"); kline_emit(&k);
        /* RE, the measured values (data; a kline holds 256 bytes). */
        kline_init(&k);
        kline_s(&k, "[rcu] E late_max=");       kline_d(&k, pr.late_max);
        kline_s(&k, " sat_late_max=");          kline_d(&k, pr.sat_late_max);
        kline_s(&k, " sat_acts_max=");          kline_d(&k, pr.sat_acts_max);
        kline_s(&k, " rewait_early=");          kline_d(&k, pr.rewait_early);
        kline_s(&k, " hol_late=");              kline_d(&k, pr.hol_late);
        kline_s(&k, " churn_late=");            kline_d(&k, pr.churn_late);
        kline_s(&k, " churn_waits=");           kline_d(&k, pr.churn_waits);
        kline_s(&k, " churn_overlap=");         kline_d(&k, pr.churn_overlap);
        kline_s(&k, " rq_woke=");               kline_d(&k, pr.rq_woke);
        kline_s(&k, " rq_rounds=");             kline_d(&k, pr.rq_rounds);
        kline_s(&k, " rq_late=");               kline_d(&k, pr.rq_late);
        kline_s(&k, " rq_contended=");          kline_d(&k, pr.rq_contended);
        kline_s(&k, " sweep_max=");             kline_d(&k, __atomic_load_n(&g_rcu_sw.sweep_max_tsc, __ATOMIC_RELAXED));
        kline_s(&k, " late_tsc_max=");          kline_d(&k, pr.late_tsc_max);
        kline_s(&k, "\r\n"); kline_emit(&k);
        kline_init(&k);
        kline_s(&k, "[rcu] E2 f_armed=");       kline_d(&k, pr.f_armed);
        kline_s(&k, " f_fin=");                 kline_d(&k, pr.f_fin);
        kline_s(&k, " f_live=");                kline_d(&k, pr.f_live);
        kline_s(&k, " spawn_fail=");            kline_d(&k, rcu_torture_spawn_fail());
        kline_s(&k, " ring_base=");             kline_d(&k, pr.ring_base);
        kline_s(&k, " settle_max=");            kline_d(&k, pr.settle_max);
        kline_s(&k, "\r\n"); kline_emit(&k);
        /* RF: no tcb was freed under a sweep standing on it. */
        kline_init(&k);
        kline_s(&k, "PRADYOS_RCU_F rounds=");   kline_d(&k, pr.rounds);
        kline_s(&k, " bad_node=");              kline_d(&k, __atomic_load_n(&g_rcu_sw.bad_node, __ATOMIC_RELAXED));
        kline_s(&k, " hold_rounds=");           kline_d(&k, pr.hold_rounds);
        kline_s(&k, " stalls=");                kline_d(&k, rcu_stalls());
        kline_s(&k, " fails=");                 kline_d(&k, rcu_fail_bits());
        kline_s(&k, " | deferred_max=");        kline_d(&k, __atomic_load_n(&g_rcu_sw.deferred_max, __ATOMIC_RELAXED));
        kline_s(&k, " ring_len_max=");          kline_d(&k, __atomic_load_n(&g_rcu_sw.ring_len_max, __ATOMIC_RELAXED));
        kline_s(&k, " zhits=");                 kline_d(&k, __atomic_load_n(&g_rcu_sw.rf_zhits, __ATOMIC_RELAXED));
        kline_s(&k, "\r\n"); kline_emit(&k);
    }
#endif
#if LOCKDEP
    /* DDR-1209 D7 (`make smoke-lockdep` only): arms LB-LE, while the APs are
     * idle and before init, as the RCU self-test above; then ldsum. */
    lockdep_selftest();
#endif
    int mnt = -1, blk = -1;
    int inst_root = disk_root_select();
    for (unsigned j = 0; j < blk_count(); j++) {
        if (g_root_blk >= 0 && (int)j != g_root_blk)
            continue;                        /* DDR-1224: not ours to mount */
        if (g_root_blk < 0 && j == g_scratch_blk)
            continue;                        /* DDR-1223 A2: the self-tests format it */
        int id = vfs_mount(j);
        if (id >= 0) { mnt = id; blk = (int)j; break; }
    }
    if (mnt < 0) {
        kputs("[fs] no mountable filesystem found\r\n");
        return;
    }
    /* 5b: this stable FAT32 mount is the process root for the syscall layer
     * (the SFS mount is later reformatted by the destructive self-tests). */
    vfs_set_default_mnt(mnt);
    /* DDR-1213 P4.1: the operator's mount points (#45 7600369636 Q2). A
     * name binds to its device's newest mount as it is made below. */
    vfs_mount_point("fat", (unsigned)blk);
    vfs_mount_point("sfs", g_scratch_blk);
    if (g_root_blk < 0)
        vfs_mount_point("ext4", 3);
    if (inst_root)
        install_mark_print(cap, mnt);        /* DDR-1143 arm P */
    kputs("[fs] mounted ");
    kputs(vfs_fs_name(mnt));
    kputs(" on blk");
    kputdec((uint64_t)blk);
    kputs(" (mnt ");
    kputdec((uint64_t)mnt);
    kputs(")\r\n");

    fs_list(cap, mnt, "/");
    fs_print_file(cap, mnt, "/HELLO.TXT");
    fs_list(cap, mnt, "/DOCS");
    fs_print_file(cap, mnt, "/DOCS/NOTE.TXT");
    fs_print_file(cap, mnt, "/LongFileName.txt");   /* VFAT long-name read (4j) */

    /* RTC wall-clock (4j): the kernel now has a real date for FS timestamps. */
    {
        struct rtc_time t;
        rtc_now(&t);
        kline k; kline_init(&k);                     /* DDR-1055 */
        kline_s(&k, "[rtc] ");
        kline_d(&k, t.year); kline_c(&k, '-'); kline_d(&k, t.month);
        kline_c(&k, '-');    kline_d(&k, t.day);
        kline_c(&k, ' ');    kline_d(&k, t.hour); kline_c(&k, ':');
        kline_d(&k, t.minute); kline_s(&k, "\r\n"); kline_emit(&k);
    }
    fs_write_test(cap, mnt);
    fat_place_exec_image(cap, mnt);   /* 5b slice 7: /EXECTEST.ELF for systest's execve */

    fs_budget_proof(cap, mnt);   /* ADR-032; DDR-1214 */

    /* DDR-739: mount ext4 (blk3) ONCE, early, if present — read-only and never
     * unmounted, so it survives to scheduler time (unlike SFS). Reused below by
     * both the ext4 read self-test AND the per-process root-mount probe. */
    int ext4_mnt = (g_root_blk < 0 && blk_count() > 3) ? vfs_mount_shared(3) : -1;   /* DDR-1223 */

    /* DDR-770: mount id of a pre-provisioned SFS root (a host mkfs.sfs image
     * carrying a real /etc/aether/config), or -1. Set by the peek below and used
     * further down to root the AETHER daemon there instead of the kernel
     * reformatting+provisioning blk2 (DDR-760/761). */
    int prov_mnt = -1;

    /* DDR-768: cross-reboot persistence proof. A host mkfs.sfs image (attached
     * LAST via QEMU_SFS2/QEMU_SFSROOT) is peeked at the highest blk index — block
     * 0 for the SFS magic — then mounted
     * and read back, proving the kernel decodes a host-authored SFS volume. */
    if (blk_count() >= 1 && blk_count() - 1 == g_scratch_blk) {
        /* DDR-1223 A1: from its second boot on an image, that disk holds an SFS
         * too. The self-tests below format it, so nobody may have it mounted. */
        kline k; kline_init(&k);
        kline_s(&k, "[fs] no /persist: blk="); kline_d(&k, g_scratch_blk);
        kline_s(&k, " is the scratch disk .\r\n");
        kline_emit(&k);
    } else if (blk_count() >= 1) {
        unsigned pi = blk_count() - 1;
        uint8_t sb0[512];
        uint64_t magic = 0;
        if (blk_get(pi) && blk_read(pi, 0, sb0, 1) == 0) {
            memcpy(&magic, sb0, sizeof magic);
            if (magic == SFS_MAGIC) {
                vfs_mount_point("persist", pi);   /* DDR-1213 P4.1 */
                int pmnt = vfs_mount_shared(pi);  /* DDR-1223 */
                { kline k; kline_init(&k);
                  kline_s(&k, "[fs] persist blk="); kline_d(&k, pi);
                  kline_s(&k, " mounts=");
                  kline_d(&k, (uint64_t)vfs_mounts_on(pi));
                  kline_s(&k, " .\r\n");
                  kline_emit(&k); }
                /* DDR-1221: the durable audit log lives on /persist. The
                 * probes auditlog1 and trim1 keep the periodic thread off
                 * (§2.3, §2.7: smoke-trim counts this disk's blocks). */
                if (pmnt >= 0)
                    auditlog_init(cap, pmnt, !probe_enabled("auditlog1") &&
                                             !probe_enabled("trim1"));
                struct vfs_file pf;
                if (pmnt >= 0 && vfs_open(cap, pmnt, "/PERSIST.TXT", &pf) == 0) {
                    static const char mark[] = "PRADYOS-SFS-PERSIST-DDR768-OK";
                    char pbuf[64];
                    int n = vfs_read(cap, &pf, 0, pbuf, sizeof pbuf - 1);
                    int ok = (n == (int)(sizeof mark - 1));
                    for (int i = 0; ok && i < n; i++)
                        if (pbuf[i] != mark[i]) ok = 0;
                    kputs(ok ? "PRADYOS_SFS_PERSIST_OK\r\n"
                             : "PRADYOS_SFS_PERSIST_FAIL\r\n");
                }
                /* DDR-769: nested-dir provisioning — read a host-authored file at
                 * a nested path, proving the kernel traverses mkfs.sfs-built
                 * directory hierarchies. Uses /etc/test/config (distinct from the
                 * real /etc/aether/config, which DDR-770 reserves for rooting). */
                if (pmnt >= 0 && vfs_open(cap, pmnt, "/etc/test/config", &pf) == 0) {
                    static const char nmark[] = "PRADYOS-SFS-NESTED-DDR769-OK";
                    char nbuf[64];
                    int n = vfs_read(cap, &pf, 0, nbuf, sizeof nbuf - 1);
                    int ok = (n == (int)(sizeof nmark - 1));
                    for (int i = 0; ok && i < n; i++)
                        if (nbuf[i] != nmark[i]) ok = 0;
                    kputs(ok ? "PRADYOS_SFS_NESTED_OK\r\n"
                             : "PRADYOS_SFS_NESTED_FAIL\r\n");
                }
                /* DDR-770: if this host image carries a real /etc/aether/config
                 * (a valid policy starts with "mode="), remember its mount so the
                 * AETHER daemon can root here — no kernel format/provision. */
                if (pmnt >= 0 && vfs_open(cap, pmnt, "/etc/aether/config", &pf) == 0) {
                    char cbuf[8];
                    int n = vfs_read(cap, &pf, 0, cbuf, 5);
                    if (n == 5 && cbuf[0]=='m' && cbuf[1]=='o' && cbuf[2]=='d' &&
                        cbuf[3]=='e' && cbuf[4]=='=')
                        prov_mnt = pmnt;                /* keep this mount */
                }
            } else {
                kputs("[auditlog] off: no /persist\r\n");   /* DDR-1221 */
            }
        }
    }

    /* SFS: format a blank disk in-kernel, mount it (FAT32 declines, SFS claims
     * it by superblock magic), then exercise the CoW B+tree — create 10 files,
     * look each up by name, and verify the inode numbers round-trip. */
    if (blk_count() > g_scratch_blk) {
        struct blk_device *sbd = blk_get(g_scratch_blk);
        if (sbd && sfs_format(sbd) == 0) {
            int smnt = vfs_mount(g_scratch_blk);
            /* DDR-967: pids of the ring-3 probes rooted at smnt (fsrm,
             * ftruncate, rename-sfs). The destructive self-test block further
             * down REFORMATS this volume, so it waits on these before
             * umounting. 0 = that probe was never spawned. Locals, not a
             * writable global (DDR-826). */
            uint32_t smnt_pid[14] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }; /* DDR-1225 P6a: +mac; P4b: +userns; P3: +mountns; DDR-1222 A1 item 17: +dac; DDR-1020: +actionhypo; DDR-1182: +accmode; DDR-1190 A3.17: +pcache SFS; DDR-1213 P2b: +vfs SFS; P4.2: +vfs M; DDR-1213 P4.5: +VFSTEST4 */
            if (smnt >= 0) {
                kputs("[sfs] mounted ");
                kputs(vfs_fs_name(smnt));
                kputs(" on blk");
                kputdec(g_scratch_blk);
                kputs("\r\n");

                uint32_t created[10];
                char nm[8] = "FILE0";
                int made = 0;
                for (int i = 0; i < 10; i++) {
                    nm[4] = (char)('0' + i);
                    struct vfs_file f;
                    if (vfs_create(cap, smnt, nm, &f) != 0)
                        break;
                    created[i] = f.cookie;     /* SFS inode number */
                    made++;
                }
                int verified = 0;
                for (int i = 0; i < made; i++) {
                    nm[4] = (char)('0' + i);
                    struct vfs_file f;
                    if (vfs_open(cap, smnt, nm, &f) == 0 && f.cookie == created[i])
                        verified++;
                }
                uint32_t rs;
                int dcount = 0;
                for (int i = 0; i < 32 && vfs_readdir(cap, smnt, "/", i, dn, &rs) == 0; i++)
                    dcount++;

                kputs("[sfs] created ");
                kputdec((uint64_t)made);
                kputs(", verified ");
                kputdec((uint64_t)verified);
                kputs(", dir entries ");
                kputdec((uint64_t)dcount);
                kputs((made == 10 && verified == 10 && dcount == 10)
                          ? " - create/lookup OK\r\n" : " - FAIL\r\n");

                /* Slice 4f: 64 KiB extent write -> read-back -> grow past EOF.
                 * Buffers (64 KiB each, order-4) intentionally leaked — one-shot
                 * self-test, matching the other demo threads. */
                uint64_t wbuf = pmm_alloc_pages(4);
                uint64_t rbuf = pmm_alloc_pages(4);
                if (wbuf && rbuf) {
                    uint8_t *w = (uint8_t *)(uintptr_t)wbuf;
                    for (int i = 0; i < 65536; i++) w[i] = (uint8_t)(i * 31 + 7);
                    int rw_ok = 0, grow_ok = 0;
                    struct vfs_file df;
                    if (vfs_create(cap, smnt, "DATA", &df) == 0 &&
                        vfs_write(cap, &df, 0, (void *)(uintptr_t)wbuf, 65536) == 65536) {
                        struct vfs_file rf;
                        if (vfs_open(cap, smnt, "DATA", &rf) == 0 &&
                            vfs_read(cap, &rf, 0, (void *)(uintptr_t)rbuf, 65536) == 65536 &&
                            memcmp((void *)(uintptr_t)wbuf, (void *)(uintptr_t)rbuf, 65536) == 0)
                            rw_ok = 1;
                        if (vfs_write(cap, &rf, 65536, (void *)(uintptr_t)wbuf, 4096) == 4096) {
                            struct vfs_file gf;
                            if (vfs_open(cap, smnt, "DATA", &gf) == 0 && gf.size == 65536 + 4096)
                                grow_ok = 1;
                        }
                    }
                    kputs("[sfs] 64K write/read ");
                    kputs(rw_ok ? "byte-exact OK" : "FAIL");
                    kputs(", grow ");
                    kputs(grow_ok ? "to 69632 OK\r\n" : "FAIL\r\n");
                }

                /* DDR-738: hierarchical directories — create/read a deep path,
                 * re-open it from a fresh walk, reject a dir-as-file and a
                 * missing intermediate, and enumerate each level. */
                {
                    static const char CFGTEXT[] = "mode=sovereign\n";
                    int ok = 1;
                    struct vfs_file f;
                    /* (1) mkdir -p /etc/aether + create the file, write+read back. */
                    char rb[32];
                    if (vfs_create(cap, smnt, "/etc/aether/config", &f) == 0 &&
                        vfs_write(cap, &f, 0, (void *)CFGTEXT, sizeof CFGTEXT - 1)
                            == (int)(sizeof CFGTEXT - 1)) {
                        struct vfs_file g;   /* (2) fresh walk resolves the same file */
                        if (vfs_open(cap, smnt, "/etc/aether/config", &g) == 0 &&
                            g.size == sizeof CFGTEXT - 1 &&
                            vfs_read(cap, &g, 0, rb, sizeof CFGTEXT - 1) == (int)(sizeof CFGTEXT - 1) &&
                            memcmp(rb, CFGTEXT, sizeof CFGTEXT - 1) == 0)
                            ; else ok = 0;
                    } else ok = 0;
                    /* (3) negative: a directory is not openable as a file, and a
                     * missing intermediate fails. */
                    struct vfs_file nf;
                    if (vfs_open(cap, smnt, "/etc", &nf) == 0) ok = 0;
                    if (vfs_open(cap, smnt, "/etc/nope/x", &nf) == 0) ok = 0;
                    /* (4) enumerate each level. */
                    uint32_t sz;
                    int saw_aether = 0, saw_config = 0;
                    for (int i = 0; vfs_readdir(cap, smnt, "/etc", i, dn, &sz) == 0; i++)
                        if (dn[0]=='a'&&dn[1]=='e'&&dn[2]=='t'&&dn[3]=='h'&&dn[4]=='e'&&dn[5]=='r'&&!dn[6]) saw_aether = 1;
                    for (int i = 0; vfs_readdir(cap, smnt, "/etc/aether", i, dn, &sz) == 0; i++)
                        if (dn[0]=='c'&&dn[1]=='o'&&dn[2]=='n'&&dn[3]=='f'&&dn[4]=='i'&&dn[5]=='g'&&!dn[6]) saw_config = 1;
                    if (!saw_aether || !saw_config) ok = 0;
                    kputs(ok ? "[sfs] hier dirs OK\r\n" : "[sfs] hier dirs FAIL\r\n");
                }

                /* DDR-741: unlink (files) + rmdir (empty dirs) via tombstones. */
                {
                    /* DDR-984: this probe used to collapse twelve assertions into
                     * one `ok` flag and print a single word, so a failure said
                     * only THAT it broke, never WHICH step or with what rc. That
                     * is the DDR-824 lesson (the op= line naming the broken
                     * operation contains none of the forbidden string, so it was
                     * never printed) applied to a second probe — and it cost a
                     * real CI capture: shard 4 on 0480657 reddened smoke-percpu
                     * via GLOBAL_FORBIDDEN with nothing to diagnose, and 6/6
                     * local re-runs did not reproduce it.
                     *
                     * Record the first failing step and its return code instead.
                     * FAILURE PATH ONLY: the healthy boot still prints the same
                     * single OK line, so no gate parser changes and no extra
                     * steady-state output. */
                    int ok = 1, badstep = 0; long badrc = 0;
                    struct vfs_file f;
                    long rc;
#define SFS_UNLINK_STEP(n, expr, want)                                        \
                    do { rc = (long)(expr);                                   \
                         if (ok && !(want)) { ok = 0; badstep = (n); badrc = rc; } \
                    } while (0)
                    /* (1) create -> unlink -> gone from open + readdir. */
                    SFS_UNLINK_STEP(1, vfs_create(cap, smnt, "/A.TXT", &f), rc == 0);
                    SFS_UNLINK_STEP(2, vfs_unlink(cap, smnt, "/A.TXT"), rc == 0);
                    SFS_UNLINK_STEP(3, vfs_open(cap, smnt, "/A.TXT", &f), rc != 0);  /* must be gone */
                    /* (2) re-create the tombstoned name. */
                    SFS_UNLINK_STEP(4, vfs_create(cap, smnt, "/A.TXT", &f), rc == 0);
                    SFS_UNLINK_STEP(5, vfs_open(cap, smnt, "/A.TXT", &f), rc == 0);  /* back */
                    /* (3) rmdir requires empty: /D/E/F -> /D not empty; leaf-first. */
                    SFS_UNLINK_STEP(6, vfs_create(cap, smnt, "/D/E/F", &f), rc == 0);
                    SFS_UNLINK_STEP(7, vfs_unlink(cap, smnt, "/D"), rc != 0);        /* ENOTEMPTY */
                    SFS_UNLINK_STEP(8, vfs_unlink(cap, smnt, "/D/E/F"), rc == 0);
                    SFS_UNLINK_STEP(9, vfs_unlink(cap, smnt, "/D/E"), rc == 0);
                    SFS_UNLINK_STEP(10, vfs_unlink(cap, smnt, "/D"), rc == 0);
                    uint32_t sz; int saw_d = 0;
                    for (int i = 0; vfs_readdir(cap, smnt, "/", i, dn, &sz) == 0; i++)
                        if (dn[0]=='D'&&!dn[1]) saw_d = 1;
                    SFS_UNLINK_STEP(11, saw_d, rc == 0);                  /* /D gone from readdir */
                    /* (4) absent name. */
                    SFS_UNLINK_STEP(12, vfs_unlink(cap, smnt, "/NOPE"), rc != 0);
#undef SFS_UNLINK_STEP
                    if (ok) {
                        kputs("[sfs] unlink/rmdir OK\r\n");
                    } else {
                        /* step= names WHICH assertion; rc= is what it returned.
                         * Printed BEFORE the summary line the gates match on, so
                         * GLOBAL_FORBIDDEN's 40-lines-of-context window carries
                         * it (DDR-824). */
                        kputs("[sfs] unlink/rmdir detail step="); kputdec((uint64_t)badstep);
                        kputs(" rc="); kputdec((uint64_t)badrc); kputs("\r\n");
                        kputs("[sfs] unlink/rmdir FAIL\r\n");
                    }
                }

                /* Phase 5a: write each embedded static ELF to SFS, read it BACK
                 * from SFS, and load it into a fresh W^X address space as a ring-3
                 * process (ADR-021). Done while SFS is still mounted, i.e. before
                 * the destructive journal/snapshot tests below.
                 *   1. hello   — prints "HELLO FROM RING-3", exits via sys_exit.
                 *   2. wxviol  — writes to its own RX text page; the W^X negative
                 *      regression. The kernel must turn that ring-3 #PF into a
                 *      clean process kill and keep running (the SFS self-tests
                 *      after this still pass, proving survival). */
                /* DDR-713 root-cause fix: register the SYS_SPAWN_AGENT hook BEFORE
                 * any user thread exists. The preemptive scheduler runs spawned
                 * threads while kmain is still booting (the remaining ELF loads +
                 * self-tests take seconds of virtio I/O), so a sovereign UI could
                 * otherwise call SYS_SPAWN_AGENT before a late-registered hook and
                 * get -ENOSYS. The hook needs only the embedded agent image;
                 * g_aether_daemon_pid (the agents' parent) is filled in when the
                 * daemon is loaded below — earlier spawns parent to 0 (reaper). */
                aether_set_spawn_hook(aether_spawn_agent_hook);
                crosswake_proof();   /* DDR-SMP-3c-locks-1: AP wakes a BSP thread
                                        (needs the live scheduler — this thread) */
                smpsched_proof();    /* ADR-031 cap-2b: a ring thread runs on an AP */
                smppreempt_proof();  /* ADR-031 cap-3: an AP's timer preempts */
                smpresched_proof();  /* DDR-SMP-rq-3: unblock kicks an idle AP */
                /* DDR-1188 A7 (C1.5 P6). T2 (a): APs may stop their tick when
                 * idle only after the proofs above measured a ticking AP.
                 * T8: report the frequency-control features; no control. */
                __atomic_store_n(&g_nohz, 1, __ATOMIC_RELEASE);
                {
                    uint32_t a, b, c, d;
                    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0u), "c"(0u));
                    uint32_t maxl = a, hwp = 0;
                    if (maxl >= 6) {
                        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(6u), "c"(0u));
                        hwp = (a >> 7) & 1u;
                    }
                    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u), "c"(0u));
                    kputs("[cpufreq] hwp="); kputdec(hwp);
                    kputs(" eist="); kputdec((c >> 7) & 1u);
                    kputs(" nohz=1\r\n");
                }
                /* DDR-734: egress-allowlist match/deny self-test. Install one
                 * test rule directly (kernel-side; ring 3 uses SYS_NET_ALLOW)
                 * and prove exact-match allow + wrong-host/port deny. The rule
                 * is a REAL entry that stays installed — harmless (192.0.2.1 is
                 * TEST-NET-1, RFC 5737; nothing routes there in the guest). */
                {
                    int netallow_check(uint32_t host_be, uint16_t port);
                    int netallow_add(uint32_t host_be, uint16_t port);
                    int ok = (netallow_add(0xC0000201u, 9999) == 0)          /* 192.0.2.1:9999 */
                          && (netallow_check(0xC0000201u, 9999) == 0)        /* exact match    */
                          && (netallow_check(0xC0000201u, 9998) != 0)        /* wrong port     */
                          && (netallow_check(0xC0000202u, 9999) != 0);       /* wrong host     */
                    kputs(ok ? "[net] allowlist OK\r\n" : "[net] allowlist FAIL\r\n");
                }
                /* DDR-806 settling measurement (stamp A). Pure instrumentation:
                 * two prints, no behaviour change, no lock, no wait. Pairs with
                 * stamp B just before smpuser_proof(). The surviving candidate is
                 * that fs_test_thread never reaches B inside the gate window
                 * because the ~30 user_boot_from_sfs() calls between A and B each
                 * block on SFS I/O over contended virtio-blk under -smp 4.
                 * B absent in a failing run confirms it; B early refutes it. */
                kputs("[boot-stamp] A probe-block-begin t="); kputdec(g_ticks); kputs("\r\n");
                /* DDR-812: commit the lockbox AFTER the boot self-tests and
                 * BEFORE the first user process exists, so no ring-3 code has
                 * ever run when the authoritative record is written. */
                metric_lockbox_commit_boot();
                kputs("[lockbox] committed at boot\r\n");
                user_boot_from_sfs(cap, smnt, "HELLO.ELF", hello_elf, hello_elf_end, 0);
                kputs("[wx] spawning W^X violator (expect a clean user-kill)\r\n");
                user_boot_from_sfs(cap, smnt, "WXVIOL.ELF", wx_elf, wx_elf_end, 0);
                /* Phase 5b: the syscall test program (read/write/open/... grows
                 * per slice). Runs in ring 3 and prints SYS* sentinels. */
                user_boot_from_sfs(cap, smnt, "SYSTEST.ELF", systest_elf, systest_elf_end, 0);
                /* L7 (DDR-703): ring-3 keyboard reader. Polls SYS_INPUT_POLL;
                 * the smoke-input gate injects keys via QEMU sendkey. */
                if (!probe_enabled("keyhelp"))          /* it would take the keys */
                    user_boot_from_sfs(cap, smnt, "INPUTTST.ELF", inputtest_elf, inputtest_elf_end, 0);
                /* L7 (DDR-704): the in-house compositor, spawned with CAP_SOVEREIGN
                 * so it may flip the mode via SYS_SET_MODE. With a GPU it renders
                 * the sovereign desktop and reacts to the keyboard; without one it
                 * exits via SYS_FB_INFO -> -ENODEV. Exercised by smoke-compositor.
                 * rq-1: spawned BEFORE the surface client — per-CPU runqueues let
                 * the client sprint through its whole setup+close before a later-
                 * spawned compositor even initializes, so the compositor never saw
                 * the 3-surface set and smoke-winops' SURFACE_GONE never fired. The
                 * desktop-first order is also the natural one. */
                if (!probe_enabled("display") && !probe_enabled("pointer") &&
                    !probe_enabled("monitors") && !probe_enabled("suspend") &&
                    !probe_enabled("sususb") && !probe_enabled("touch") &&
                    !probe_enabled("keyhelp"))   /* they draw or read keys alone */
                    user_boot_from_sfs(cap, smnt, "COMPOSIT.ELF",
                                       compositor_elf, compositor_elf_end,
                                       1 /* CAP_SOVEREIGN before first run */);
                /* L7 (DDR-706): a client window — creates + commits a surface that
                 * the compositor composites onto the desktop. Exercised by smoke-surface. */
                user_boot_from_sfs(cap, smnt, "SURFTEST.ELF", surfacetest_elf, surfacetest_elf_end, 0);
                /* L7 (DDR-729): surface lifecycle/destroy test — proves the table
                 * reclaims slots on close AND on process exit (a client that dies
                 * without SYS_SURFACE_CLOSE). Exercised by smoke-surfdestroy. */
                user_boot_from_sfs(cap, smnt, "SURFDEST.ELF", surfdestroytest_elf, surfdestroytest_elf_end, 0);
                /* L7 (DDR-730): per-agent live-metrics probe — polls SYS_AGENT_METRICS
                 * and asserts the daemon's KRYOS agent reports live. Exercised by
                 * smoke-agentmetrics. */
                user_boot_from_sfs(cap, smnt, "AGMETRIC.ELF", agentmetricstest_elf, agentmetricstest_elf_end, 0);
                /* L6/7 (DDR-731): CAP_NET probe — spawned CAP-less; asserts the
                 * socket NSI refuses it (-EPERM on connect, and on touching a
                 * slot it doesn't own). Exercised by smoke-capnet. */
                user_boot_from_sfs(cap, smnt, "CAPNET.ELF", capnettest_elf, capnettest_elf_end, 0);
                /* sys (DDR-748): SYS_SYSINFO introspection probe — default root,
                 * no special caps; prints CPU vendor/brand + PRADYOS_SYSINFO_OK.
                 * Gate smoke-sysinfo. */
                user_boot_from_sfs(cap, smnt, "SYSINFO.ELF", sysinfotest_elf, sysinfotest_elf_end, 0);
                /* F#68/DDR-795: reads the sealed objective root, then stores to
                 * it. The store must fault — idt.c kills the process, so
                 * METRIC_WX_FAIL is never printed. */
                user_boot_from_sfs(cap, smnt, "METRIC.ELF", metrictest_elf, metrictest_elf_end, 0);
                /* DDR-796 (BUG-1): asserts SYS_CLOCK never runs backwards. The
                 * CMOS index/data pair is chipset-global; unserialised, two CPUs
                 * read each other's register. */
                user_boot_from_sfs(cap, smnt, "RTCMONO.ELF", rtcmonotest_elf, rtcmonotest_elf_end, 0);
                /* DDR-800 (R1): spawned SOVEREIGN with is_net = 0 (the default
                 * from sched_create) — the exact shape the audit is about: no
                 * CAP_NET, destination off the allowlist, allowed anyway by the
                 * operator flag. It asserts the connect is still permitted AND
                 * that AR_SOVEREIGN_BYPASS recorded where it went. */
                user_boot_from_sfs(cap, smnt, "SOVEGRESS.ELF",
                                   sovegresstest_elf, sovegresstest_elf_end, 1);
                /* DDR-801 (R3): spawned with CAP_NET but NOT sovereign — so
                 * neither record it asserts can come from the DDR-800 bypass
                 * path. user_boot_from_sfs cannot grant is_net, so this uses the
                 * elf_load + set-flag-before-unblock pattern (cap-2a D3). */
                {
                    struct tcb *ea = 0;
                    uint64_t ealen = (uint64_t)((uintptr_t)egressaudittest_elf_end - (uintptr_t)egressaudittest_elf);
                    if (elf_load((void *)(uintptr_t)egressaudittest_elf, ealen,
                                 "EGRESSAUD", &ea) == ELF_OK && ea) {
                        ea->is_net = 1;          /* CAP_NET, no sovereign */
                        sched_unblock(ea);
                        kputs("[user] ELF loaded (embedded); egress-audit probe spawned\r\n");
                    }
                }
                /* DDR-802 gate, opt-in via DDR-804. This probe switches PRIVACY
                 * MODE — global kernel state — on and off. Spawning it in every
                 * gate would refuse the concurrent connects in capnettest /
                 * sovegresstest / egressaudittest and fail THEIR gates at
                 * random, so it runs only when smoke-privacy-netfilter selects
                 * it. Sovereign AND CAP_NET: the strongest credential the
                 * machine issues, so refusing it proves everyone is refused. */
                /* DDR-805 gate, opt-in via DDR-804. Self-contained: it writes
                 * to its own pipes and is expected to be KILLED by SIGPIPE, so
                 * it mutates no global state — but it is gated anyway, because
                 * a probe that dies by signal in every boot would add a corpse
                 * and its markers to all ~113 gates for no benefit. */
                /* DDR-811: SHA-256 vector probe, opt-in via DDR-804. */
                /* DDR-812: lockbox read/verify. Spawned SOVEREIGN because
                 * SYS_METRIC_READ is sovereign-gated — the record is the
                 * owner's ground truth, so a non-sovereign reader gets
                 * -EPERM and an audit entry. */
                /* DDR-996: force the freed-while-queued window deterministically.
                 * The CI artefact arose from a spawn/exit storm (init respawning
                 * a failing service), which is rare by nature. This drives the
                 * IDENTICAL path — sched_free_tcb reached with rq_on still set —
                 * without depending on a race: create a thread, make it runnable
                 * so it is pushed onto a runqueue, and destroy it before it is
                 * ever dispatched. That is a real scenario in its own right
                 * (spawn-failure cleanup), and it is the same defect: a TCB
                 * freed while a queue still points at it.
                 *
                 * IRQs off across the unblock/destroy pair so this CPU cannot
                 * reschedule into the victim. Another CPU may still steal and
                 * run it, which is why the gate asserts caught > 0 rather than
                 * caught == N — the point is that the state ARISES, and an
                 * exact count would be asserting the absence of work stealing. */
                if (probe_enabled("part"))           /* DDR-1143 §4.1 */
                    part_selftest(cap);
                if (probe_enabled("vblklate"))       /* DDR-1160 */
                    virtio_blk_late_selftest();
                if (probe_enabled("usbdisk")) {      /* DDR-1235 section 14.3 */
                    extern void usb_disk_selftest(void);
                    usb_disk_selftest();
                }
                if (probe_enabled("disk")) {         /* DDR-1143 sec.10.8: NSI 104 */
                    /* AFTER part_selftest, so the list holds every device class
                     * (virtio, ramdisk, part, trace). Waited on by pid, not by
                     * THREAD_ZOMBIE (DDR-967): the reaper may free the TCB. */
                    struct tcb *dk = probe_spawn("disktest", "DISK");
                    if (dk) {
                        uint32_t dkpid = dk->pid;
                        sched_unblock(dk);
                        kputs("[user] ELF loaded (embedded); disk-list probe spawned\r\n");
                        uint64_t dkdl = g_ticks + 1500;
                        while (sched_find_pid(dkpid) && g_ticks < dkdl)
                            yield();
                    }
                }
                if (probe_enabled("rqfree")) {
                    extern volatile uint32_t g_rqfree_caught, g_rqfree_leaked;
                    int made = sched_rqfree_probe(16);
                    kputs("[rqfree] made=");   kputdec((uint64_t)made);
                    kputs(" caught=");
                    kputdec((uint64_t)__atomic_load_n(&g_rqfree_caught, __ATOMIC_RELAXED));
                    kputs("\r\n");
                    /* Arm B: the queues must still be walkable afterwards. On an
                     * unfixed kernel this is where the poison surfaces. */
                    kputs("[rqfree] leaked=");
                    kputdec((uint64_t)__atomic_load_n(&g_rqfree_leaked, __ATOMIC_RELAXED));
                    kputs("\r\n");
                    if (__atomic_load_n(&g_rqfree_leaked, __ATOMIC_RELAXED) != 0 || !sched_rq_walk_ok())
                        kputs("RQFREE FAIL: a runqueue still points at a freed TCB\r\n");
                    else
                        kputs("PRADYOS_RQFREE_OK\r\n");
                }
                if (probe_enabled("blkslotwait")) {  /* DDR-1156 §4 */
                    extern void vblk_slotwait_selftest(void);
                    vblk_slotwait_selftest();
                }
                if (probe_enabled("netring")) {      /* DDR-1239 A1 */
                    extern void net_ring_selftest(void);
                    net_ring_selftest();
                }
                if (probe_enabled("nvmeio"))         /* DDR-1241 §3 */
                    nvme_io_probe();
                if (probe_enabled("nvmeslow"))
                    nvme_slow_probe();
                if (probe_enabled("susdisk")) {      /* DDR-1243 §9.3 */
                    power_disk_probe();
                }
                if (probe_enabled("sususb")) {       /* DDR-1243 §10.4 */
                    power_usb_probe();
                }
                if (probe_enabled("iosched")) {      /* DDR-1219 A1 §7.3 */
                    extern void vblk_iosched_selftest(void);
                    vblk_iosched_selftest();
                }
                /* DDR-994: the yield-stall detector. Two arms, and arm A
                 * alone would be vacuous — it proves the reporter works, not
                 * that anything CALLS it. See vfs.c for why arm B uses a
                 * private scratch mount rather than a live one.
                 *
                 * Opt-in (DDR-804): arm B holds a waiter spinning for ~7 s by
                 * design, which the other 152 gates must not pay for. */
                if (probe_enabled("yieldstall")) {
                    /* Arm A — the reporter fires ONCE, not once per spin. Called
                     * three times with one `noted`; exactly one line must appear.
                     * A reporter that printed every iteration would bury the
                     * boot in UART traffic and move the timing it measures,
                     * which is why DDR-980 removed the cputicks heartbeat. */
                    int noted = 0;
                    yield_stall_note("selftest", 12345u, 678u, &noted);
                    yield_stall_note("selftest", 99999u, 999u, &noted);
                    yield_stall_note("selftest", 11111u, 111u, &noted);

                    /* Arm B — through the REAL mnt_lock. Arm the scratch mount
                     * as held, spawn a waiter, let it cross the threshold, then
                     * release it so the boot continues. */
                    vfs_yieldstall_arm(1);
                    struct tcb *ys = sched_create_blocked(yieldstall_waiter_thread, 0, "yieldstall");
                    if (ys) {
                        sched_unblock(ys);
                        /* YIELD_STALL_TICKS is 500 (5 s); wait past it with
                         * margin, then release. The waiter reports at the
                         * threshold and exits once the lock is free. */
                        uint64_t deadline = g_ticks + 700;
                        while (g_ticks < deadline)
                            yield();
                        vfs_yieldstall_arm(0);
                        kputs("PRADYOS_YIELDSTALL_RELEASED\r\n");
                    }
                }
                /* DDR-991: PS/2 modifier / extended-key probe. Opt-in — it
                 * announces PRADYOS_MODKEYS_WAIT and then spins polling for
                 * injected keys, so running it in every gate would add a
                 * spinning process to all 150 boots for no benefit. */
                if (probe_enabled("modkeys")) {
                    struct tcb *mk = 0;
                    /* DDR-993 §3: the paired-modifier arm runs HERE, in ring 0,
                     * and not as a sixth arm of the ring-3 probe. QEMU's HMP
                     * `sendkey` couples every press to its own release, so the
                     * one sequence that reaches the defect — two keys of a pair
                     * held at once, then ONE released — cannot be injected at
                     * all. Driving ps2kbd_feed directly is the only way to
                     * assert it, which is why DDR-993 §2 split the decode out
                     * of the port read. Runs before the probe is spawned and
                     * before any key is injected; it restores every byte of
                     * decoder state either way. */
                    int kst = ps2kbd_selftest();
                    if (kst) {
                        kputs("MODKEYS FAIL: kernel arm — ps2kbd_selftest step ");
                        kputdec((uint64_t)kst);
                        kputs(" (paired modifier / make-break identity)\r\n");
                    } else {
                        kputs("PRADYOS_MODKEYS_PAIR_OK\r\n");
                    }
                    mk = probe_spawn("modkeystest", "MODKEYS");
                    if (mk) {
                        sched_unblock(mk);
                        kputs("[user] ELF loaded (embedded); modkeys probe spawned\r\n");
                    }
                }
                /* DDR-990: the two-CPU connect/close hammer. Opt-in via DDR-804
                 * and gated for a reason: it issues 20,000 connect/close pairs
                 * per instance, so spawning it in all 149 gates would add load
                 * and jitter to every one of them for no benefit — the same
                 * reasoning recorded above for the privacy-netfilter probe.
                 *
                 * TWO instances, because a single-CPU hammer proves NOTHING
                 * about a cross-CPU race. smp_resched_all() after spawning is
                 * the DDR-966 lesson: workers spawned without it sit on halted
                 * APs while the BSP burns the deadline, and both hammers would
                 * end up serialised on one CPU — a green run that measured the
                 * wrong thing entirely.
                 *
                 * is_net = 1 and NOT sovereign. Sovereign would bypass the
                 * allowlist for free, but it audits every connect
                 * (AR_SOVEREIGN_BYPASS, DDR-800); at 40,000 connects that churn
                 * would dominate the timing this probe exists to measure —
                 * DDR-947's lesson, where printing a thread name per heartbeat
                 * moved a failure rate from 2/12 to 9/14.
                 *
                 * The allowlist row is seeded HERE rather than assumed. Without
                 * it every connect returns an audited -EPERM, the probe hammers
                 * nothing, and it still prints its OK sentinel — a green result
                 * from a probe that never entered lwIP. The gate asserts
                 * conn_err=0, which is what turns that from a hope into a
                 * check (DDR-990 §5). */
                if (probe_enabled("nethammer")) {
                    int netallow_add(uint32_t host_be, uint16_t port);
                    (void)netallow_add(0x7F000001u, 8007);   /* 127.0.0.1:8007 */
                    int spawned = 0;
                    for (int nh_i = 0; nh_i < 2; nh_i++) {
                        struct tcb *nh = probe_spawn("nethammer", "NETHAMMER");
                        if (nh) {
                            nh->is_net = 1;      /* CAP_NET, deliberately not sovereign */
                            sched_unblock(nh);
                            spawned++;
                        }
                    }
                    smp_resched_all();           /* DDR-966: wake idle APs to take them */
                    /* DDR-1055: `net hammer spawned=2/2` is a REQUIRED gate
                     * sentinel and was assembled from three unlocked calls; a
                     * ring-3 probe's write landed between them and produced
                     * `... spawned=PRADYOS_SOVEGRESS_AUDITED`. One kwrite. */
                    { kline k; kline_init(&k);
                      kline_s(&k, "[user] ELF loaded (embedded); net hammer spawned=");
                      kline_d(&k, (uint64_t)spawned);
                      kline_s(&k, "/2\r\n"); kline_emit(&k); }
                }
                /* DDR-818: HKDF RFC 5869 vector probe, opt-in via DDR-804. */
                if (probe_enabled("hkdf")) {
                    struct tcb *hk = probe_spawn("hkdftest", "HKDFTEST");   /* DDR-1215 P1 */
                    if (hk) {
                        sched_unblock(hk);
                        kputs("[user] ELF loaded (pack); HKDF vector probe spawned\r\n");
                    }
                }
                /* DDR-820: X25519 RFC 7748 vector probe, opt-in via DDR-804. */
                if (probe_enabled("x25519")) {
                    struct tcb *xk = probe_spawn("x25519test", "X25519");   /* DDR-1215 P1 */
                    if (xk) {
                        sched_unblock(xk);
                        kputs("[user] ELF loaded (pack); X25519 vector probe spawned\r\n");
                    }
                }
                /* DDR-821: SHA-512 FIPS 180-4 vector probe, opt-in via DDR-804. */
                if (probe_enabled("sha512")) {
                    struct tcb *s5 = probe_spawn("sha512test", "SHA512");   /* DDR-1215 P1 */
                    if (s5) {
                        sched_unblock(s5);
                        kputs("[user] ELF loaded (pack); SHA-512 vector probe spawned\r\n");
                    }
                }
                /* DDR-819: ChaCha20-Poly1305 vector probe, opt-in via DDR-804.
                 * Closes the gap where aead.c was host-verified only, with no
                 * gate and no build wiring — DDR-813 must not consume it
                 * ungated. */
                if (probe_enabled("aead")) {
                    struct tcb *ae = probe_spawn("aeadtest", "AEAD");   /* DDR-1215 P1 */
                    if (ae) {
                        sched_unblock(ae);
                        kputs("[user] ELF loaded (pack); AEAD vector probe spawned\r\n");
                    }
                }
                /* DDR-821: Ed25519 RFC 8032 vector probe, opt-in via DDR-804. */
                if (probe_enabled("ed25519")) {
                    struct tcb *ed = probe_spawn("ed25519test", "ED25519");   /* DDR-1215 P1 */
                    if (ed) {
                        sched_unblock(ed);
                        kputs("[user] ELF loaded (pack); Ed25519 vector probe spawned\r\n");
                    }
                }
                /* DDR-813: ACC envelope gate, opt-in via DDR-804. */
                if (probe_enabled("acc")) {
                    struct tcb *ac = probe_spawn("acctest", "ACCTEST");   /* DDR-1215 A4 */
                    if (ac) {
                        sched_unblock(ac);
                        kputs("[user] ELF loaded (pack); ACC gate probe spawned\r\n");
                    }
                }
                if (probe_enabled("lockbox")) {
                    struct tcb *lb = probe_spawn("lockboxtest", "LOCKBOX");
                    if (lb) {
                        lb->is_sovereign = 1;
                        sched_unblock(lb);
                        kputs("[user] ELF loaded (embedded); lockbox probe spawned\r\n");
                    }
                }
                /* DDR-844: S1-S8 attack gate. Spawned as an AGENT with
                 * CAP_MEMORY and nothing else, DELIBERATELY — a sovereign probe
                 * would be permitted to do most of what this attempts and the
                 * gate would assert nothing. */
                if (probe_enabled("invariants")) {
                    struct tcb *iv = probe_spawn("invarianttest", "INVARIANT");
                    if (iv) {
                        iv->is_agent = 1;
                        iv->is_memory = 1;   /* so the S2/S6 memory arms reach the bounds checks */
                        sched_unblock(iv);
                        kputs("[user] invariant attack probe spawned (agent)\r\n");
                    } else {
                        kputs("[user] INVARIANT elf_load FAILED\r\n");
                    }
                }
                /* DDR-842 item 6: FOUR roles. The capability split IS the
                 * feature, and no single privilege level can test it. */
                if (probe_enabled("coderewrite")) {
                    struct tcb *ag = 0, *ap = 0, *so = 0, *rw = 0;
                    ag = probe_spawn("coderewritetest", "CRW_AG");
                    if (ag) {
                        ag->is_agent = 1; ag->is_memory = 1; sched_unblock(ag);
                    } else { kputs("[user] CRW agent elf_load FAILED\r\n"); }
                    ap = probe_spawn("coderewritetest", "CRW_AP");
                    if (ap) {
                        ap->is_sovereign = 1; ap->is_rewrite = 1; ap->is_memory = 1; sched_unblock(ap);
                    } else { kputs("[user] CRW approver elf_load FAILED\r\n"); }
                    so = probe_spawn("coderewritetest", "CRW_SO");
                    if (so) {
                        so->is_sovereign = 1; so->is_memory = 1;   /* NO is_rewrite */
                        sched_unblock(so);
                    } else { kputs("[user] CRW sovonly elf_load FAILED\r\n"); }
                    rw = probe_spawn("coderewritetest", "CRW_RW");
                    if (rw) {
                        rw->is_rewrite = 1;                        /* NO is_sovereign */
                        sched_unblock(rw);
                    } else { kputs("[user] CRW rwonly elf_load FAILED\r\n"); }
                    kputs("[user] code-rewrite probes spawned (4 roles)\r\n");
                }
                /* DDR-842 item 7. audittamper is a SEPARATE probe flag so one
                 * binary serves both the intact and the tampered gate. */
                if (probe_enabled("auditchain")) {
                    if (probe_enabled("audittamper"))
                        aether_audit_tamper();
                    struct tcb *ac = probe_spawn("auditchaintest", "AUDITCHAIN");   /* DDR-1215 A3 */
                    if (ac) {
                        ac->is_sovereign = 1;
                        sched_unblock(ac);
                        kputs("[user] audit-chain probe spawned\r\n");
                    }
                }
                /* DDR-839: DAG action queue. TWO roles — submission is CAP_AGENT
                 * and approval is CAP_SOVEREIGN, so no single privilege level can
                 * drive this gate alone. Both hold CAP_MEMORY to rendezvous on
                 * the action ids. */
                if (probe_enabled("actiondag")) {
                    struct tcb *d_ag = 0, *d_sov = 0;
                    d_ag = probe_spawn("actiondagtest", "DAG_A");
                    if (d_ag) {
                        d_ag->is_agent = 1;
                        d_ag->is_memory = 1;
                        sched_unblock(d_ag);
                        kputs("[user] action-DAG agent spawned\r\n");
                    } else {
                        kputs("[user] ACTIONDAG agent elf_load FAILED\r\n");
                    }
                    d_sov = probe_spawn("actiondagtest", "DAG_S");
                    if (d_sov) {
                        d_sov->is_sovereign = 1;
                        d_sov->is_memory = 1;
                        sched_unblock(d_sov);
                        kputs("[user] action-DAG sovereign spawned\r\n");
                    } else {
                        kputs("[user] ACTIONDAG sovereign elf_load FAILED\r\n");
                    }
                }
                /* DDR-838: spawn-depth cap. Spawned as an AGENT, because the cap
                 * only applies to agent lineages — a non-agent founder would sit
                 * at depth 0 forever and the gate would prove nothing. */
                if (probe_enabled("spawndepth")) {
                    struct tcb *sd = probe_spawn("spawndepthtest", "SPAWNDEPTH");
                    if (sd) {
                        sd->is_agent = 1;
                        sched_unblock(sd);
                        kputs("[user] spawn-depth probe spawned (agent)\r\n");
                    } else {
                        kputs("[user] SPAWNDEPTH elf_load FAILED\r\n");
                    }
                }
                /* DDR-837: checkpoint/resume gate. THREE instances — a sovereign
                 * controller, a plain target named CKPT_T that the controller
                 * finds by name, and an agent that must be denied. The target is
                 * deliberately NOT an agent: agents are capped at 60 syscalls/s
                 * and its yield loop would be killed at 137 mid-gate. */
                if (probe_enabled("ckpt")) {
                    struct tcb *c_ctl = 0, *c_tgt = 0, *c_deny = 0;
                    c_tgt = probe_spawn("ckpttest", "CKPT_T");
                    if (c_tgt) {
                        sched_unblock(c_tgt);
                        kputs("[user] checkpoint target spawned\r\n");
                    } else {
                        kputs("[user] CKPT target elf_load FAILED\r\n");
                    }
                    c_ctl = probe_spawn("ckpttest", "CKPT_C");
                    if (c_ctl) {
                        c_ctl->is_sovereign = 1;
                        sched_unblock(c_ctl);
                        kputs("[user] checkpoint controller spawned\r\n");
                    } else {
                        kputs("[user] CKPT controller elf_load FAILED\r\n");
                    }
                    c_deny = probe_spawn("ckpttest", "CKPT_D");
                    if (c_deny) {
                        c_deny->is_agent = 1;
                        sched_unblock(c_deny);
                        kputs("[user] checkpoint deny probe spawned\r\n");
                    } else {
                        kputs("[user] CKPT deny elf_load FAILED\r\n");
                    }
                }
                /* DDR-1159 (Fix 3): SYS_KILL_AGENT gate. TWO instances — a
                 * sovereign controller and a plain target named KA_T the
                 * controller finds by name and kills. The target is NOT an agent
                 * (agents are capped at 60 syscalls/s and its yield loop would be
                 * killed at 137 mid-gate) and NOT sovereign (it must be denied). */
                if (probe_enabled("killagent")) {
                    struct tcb *ka_ctl = 0, *ka_tgt = 0;
                    ka_tgt = probe_spawn("killagenttest", "KA_T");
                    if (ka_tgt) {
                        sched_unblock(ka_tgt);
                        kputs("[user] killagent target spawned\r\n");
                    } else {
                        kputs("[user] KILLAGENT target elf_load FAILED\r\n");
                    }
                    ka_ctl = probe_spawn("killagenttest", "KA_C");
                    if (ka_ctl) {
                        ka_ctl->is_sovereign = 1;
                        sched_unblock(ka_ctl);
                        kputs("[user] killagent controller spawned\r\n");
                    } else {
                        kputs("[user] KILLAGENT controller elf_load FAILED\r\n");
                    }
                }
                /* DDR-836: agent memory gate. Spawned TWICE — one instance holds
                 * CAP_MEMORY, the other does not — because the capability check
                 * is half of what is under test. */
                if (probe_enabled("agentmem")) {
                    struct tcb *m_cap = probe_spawn("agentmemtest", "AGENTMEM_C");
                    if (m_cap) {
                        m_cap->is_agent = 1;
                        m_cap->is_memory = 1;
                        sched_unblock(m_cap);
                        kputs("[user] agent-memory probe spawned (CAP_MEMORY)\r\n");
                    } else {
                        kputs("[user] AGENTMEM cap elf_load FAILED\r\n");
                    }
                    struct tcb *m_no = probe_spawn("agentmemtest", "AGENTMEM_N");
                    if (m_no) {
                        m_no->is_agent = 1;      /* an agent, but WITHOUT CAP_MEMORY */
                        sched_unblock(m_no);
                        kputs("[user] agent-memory probe spawned (no CAP_MEMORY)\r\n");
                    } else {
                        kputs("[user] AGENTMEM nocap elf_load FAILED\r\n");
                    }
                }
                /* DDR-834: credential vault gate. Spawned TWICE at different
                 * privilege for the same reason as the rotation probe: the
                 * capability split is part of what is under test. */
                if (probe_enabled("vault")) {
                    struct tcb *v_sov = probe_spawn("vaulttest", "VAULT_S");
                    if (v_sov) {
                        v_sov->is_sovereign = 1;
                        sched_unblock(v_sov);
                        kputs("[user] vault probe spawned (sovereign)\r\n");
                    } else {
                        kputs("[user] VAULT sovereign elf_load FAILED\r\n");
                    }
                    struct tcb *v_ag = probe_spawn("vaulttest", "VAULT_A");
                    if (v_ag) {
                        v_ag->is_agent = 1;
                        sched_unblock(v_ag);
                        kputs("[user] vault probe spawned (agent)\r\n");
                    } else {
                        kputs("[user] VAULT agent elf_load FAILED\r\n");
                    }
                }
                /* DDR-815: ACC rotation gate. The SAME ELF is spawned TWICE —
                 * once sovereign, once agent-only — because the capability split
                 * is the thing under test and one privilege level can only ever
                 * test half of it. The probe tells the instances apart from
                 * rotate's return code (-ENOENT vs -EPERM), so no argument
                 * channel is needed. */
                if (probe_enabled("accrot")) {
                    struct tcb *ar_sov = probe_spawn("accrottest", "ACCROT_S");   /* DDR-1215 A4 */
                    if (ar_sov) {
                        ar_sov->is_sovereign = 1;
                        sched_unblock(ar_sov);
                        kputs("[user] ACC rotation probe spawned (sovereign)\r\n");
                    }
                    struct tcb *ar_ag = probe_spawn("accrottest", "ACCROT_A");
                    if (ar_ag) {
                        ar_ag->is_agent = 1;
                        sched_unblock(ar_ag);
                        kputs("[user] ACC rotation probe spawned (agent)\r\n");
                    }
                }
                /* DDR-814: AGS goal-signing gate, opt-in via DDR-804. Sovereign
                 * because arm 1 calls SYS_GOAL_SIGN, which is CAP_SOVEREIGN. */
                if (probe_enabled("ags")) {
                    struct tcb *ag = probe_spawn("agstest", "AGS");   /* DDR-1215 A3 */
                    if (ag) {
                        ag->is_sovereign = 1;
                        sched_unblock(ag);
                        kputs("[user] ELF loaded (pack); AGS goal probe spawned\r\n");
                    }
                }
                if (probe_enabled("sha256")) {
                    struct tcb *sh = probe_spawn("sha256test", "SHA256");   /* DDR-1215 P1 */
                    if (sh) {
                        sched_unblock(sh);
                        kputs("[user] ELF loaded (pack); SHA-256 vector probe spawned\r\n");
                    }
                }
                if (probe_enabled("shake")) {
                    struct tcb *sk = probe_spawn("shaketest", "SHAKE");   /* DDR-1215 P1 */
                    if (sk) {
                        sched_unblock(sk);
                        kputs("[user] ELF loaded (pack); FIPS 202 SHAKE vector probe spawned\r\n");
                    }
                }
                /* DDR-1235 P3: what a program sees of the pointer, gate smoke-usbmouse. */
                if (probe_enabled("ptr")) {
                    struct tcb *pt = probe_spawn("ptrtest", "PTR");
                    if (pt) {
                        sched_unblock(pt);
                        kputs("[user] ELF loaded (pack); pointer probe spawned\r\n");
                    } else {
                        kputs("[user] pointer probe FAILED to load\r\n");
                    }
                }
                /* DDR-1235 P6: files on a stick, gate smoke-usbfat, a probe name for each
                 * boot. Sovereign for the names /usb0 to /usb3, and four of them for the
                 * first boot: nothing that a program starts is sovereign (Y4). */
                for (int b = 0; b < 3; b++) {
                    static const char *const on[3] = { "usbfat", "usbfat2", "usbfat3" };
                    for (int i = 0; probe_enabled(on[b]) && i < (b ? 1 : 4); i++) {
                        const char blob[] = { 'U', 'S', 'B', 'F', 'A', 'T', 0, (char)('A' + b), 0, (char)('0' + i), 0 };
                        struct exec_args ua = { blob, sizeof blob, 3, 0 };
                        struct tcb *uf = probe_spawn_args("usbfattest", "USBFAT", &ua);
                        if (uf) {
                            uf->is_sovereign = 1;         /* authority BEFORE the first run */
                            sched_unblock(uf);
                        } else {
                            kputs("[user] usbfat probe FAILED to load\r\n");
                        }
                    }
                }
                /* DDR-1234: BLAKE2b and Argon2id, gate smoke-argon2. */
                if (probe_enabled("argon2")) {
                    struct tcb *a2 = probe_spawn("argon2test", "ARGON2");
                    if (a2) {
                        sched_unblock(a2);
                        kputs("[user] ELF loaded (pack); argon2 probe spawned\r\n");
                    } else {
                        kputs("[user] argon2 probe FAILED to load\r\n");
                    }
                }
                if (probe_enabled("mldsa")) {
                    struct tcb *md = probe_spawn("mldsatest", "MLDSA");   /* DDR-1215 P1 */
                    if (md) {
                        sched_unblock(md);
                        kputs("[user] ELF loaded (pack); FIPS 204 ML-DSA-44 keyGen+sign probe spawned\r\n");
                    }
                }
                if (probe_enabled("sigpipe")) {
                    struct tcb *sp = probe_spawn("sigpipetest", "SIGPIPE");
                    if (sp) {
                        sched_unblock(sp);
                        kputs("[user] ELF loaded (embedded); SIGPIPE probe spawned\r\n");
                    }
                }
                if (probe_enabled("privnet")) {
                    /* DDR-1070 phase 4 opens a REAL socket to the in-kernel echo
                     * server so egress can be tested on an already-open
                     * connection. Seeded here so that connect takes the ORDINARY
                     * policy-permitted path rather than the DDR-800 sovereign
                     * bypass this probe would otherwise ride -- egress on a
                     * socket no ordinary agent could have opened would be
                     * testing the wrong connection. */
                    int netallow_add(uint32_t host_be, uint16_t port);
                    (void)netallow_add(0x7F000001u, 8007);   /* 127.0.0.1:8007 */
                    struct tcb *pn = probe_spawn("privacynettest", "PRIVNET");   /* DDR-1215 A3 */
                    if (pn) {
                        pn->is_net = 1;
                        pn->is_sovereign = 1;
                        sched_unblock(pn);
                        kputs("[user] ELF loaded (pack); privacy-netfilter probe spawned\r\n");
                    }
                }
                if (probe_enabled("taskbudget")) {
                    /* DDR-1170: a SOVEREIGN launcher, because SYS_SPAWN_TASK is
                     * sovereign-only. It spawns the four budgeted agent tasks and
                     * reads every verdict back out of the kernel audit log. */
                    struct tcb *bp = probe_spawn("budgettest", "BUDGET");
                    if (bp) {
                        bp->is_sovereign = 1;
                        sched_unblock(bp);
                        kputs("[user] ELF loaded (embedded); task-budget probe spawned\r\n");
                    }
                }
                if (probe_enabled("rollback")) {
                    /* DDR-1171: sovereign, because SYS_SPAWN_TASK and
                     * SYS_REJECT_ACTION are sovereign-only. */
                    struct tcb *rp = probe_spawn("rbtest", "RBTEST");
                    if (rp) {
                        rp->is_sovereign = 1;
                        sched_unblock(rp);
                        kputs("[user] ELF loaded (embedded); rollback probe spawned\r\n");
                    }
                }
                if (probe_enabled("queue")) {
                    /* DDR-1253: four at once, then F, then C, each after the last. */
                    static const char part[] = "0123FC";
                    uint32_t pids[6] = { 0 };
                    for (int i = 0; part[i]; i++) {
                        char blob[8] = { 'Q', 0, part[i], 0 };
                        struct exec_args ea = { blob, 4, 2, 0 };
                        uint64_t until = g_ticks + 6000;
                        for (int j = 0; j < i && i >= 4; j++)
                            while (pids[j] && sched_find_pid(pids[j]) && g_ticks < until)
                                yield();
                        struct tcb *qt = probe_spawn_args("queuetest", "QUEUETEST", &ea);
                        if (!qt)
                            break;
                        qt->is_agent = 1;
                        pids[i] = qt->pid;
                        sched_unblock(qt);
                    }
                }
                if (probe_enabled("dns")) {
                    /* DDR-1141 sec.4/sec.6. Three images in SERIES. Phase 1 runs
                     * BEFORE 10.77.0.2:53 is on the allowlist, so its refused
                     * query names the very resolver that would answer it -- which
                     * is what lets the host-side arm H see a missing allowlist
                     * check. Then the row is seeded, then phase 2 (allowed), then
                     * the sovereign phase 3 (privacy), which must not overlap
                     * phase 2. Waiting on the pid, not on THREAD_ZOMBIE, is
                     * DDR-967's rule: the reaper may free the TCB mid-poll. */
                    static const struct { const char *pin, *nm; int sov; } ph[3] = {
                        { "dnstest1", "DNS1", 0 },
                        { "dnstest2", "DNS2", 0 },
                        { "dnstest3", "DNS3", 1 },
                    };
                    int netallow_add(uint32_t host_be, uint16_t port);
                    for (int i = 0; i < 3; i++) {
                        if (i == 1)
                            (void)netallow_add(0x0A4D0002u, 53);   /* 10.77.0.2:53 */
                        struct tcb *dt = probe_spawn(ph[i].pin, ph[i].nm);   /* DDR-1215 A3 */
                        if (!dt)
                            break;
                        uint32_t dpid = dt->pid;
                        dt->is_net = 1;
                        dt->is_sovereign = (uint32_t)ph[i].sov;
                        sched_unblock(dt);
                        kputs("[user] ELF loaded (pack); DNS probe phase spawned\r\n");
                        uint64_t ddl = g_ticks + 1500;       /* bounded: 15 s per phase */
                        while (sched_find_pid(dpid) && g_ticks < ddl)
                            yield();
                    }
                }
                /* sys (DDR-749): SYS_TIME wall-clock probe — default root, no caps;
                 * prints TIME YYYY-MM-DD HH:MM:SS + PRADYOS_TIME_OK. Gate smoke-time. */
                user_boot_from_sfs(cap, smnt, "TIME.ELF", timetest_elf, timetest_elf_end, 0);
                /* sys (DDR-750): SYS_DMESG probe — writes a marker then reads the
                 * kernel log back and confirms it. Gate smoke-dmesg. */
                user_boot_from_sfs(cap, smnt, "DMESG.ELF", dmesgtest_elf, dmesgtest_elf_end, 0);
                /* proc (DDR-755): fork/kill/reap probe — forks a child that spins
                 * forever, SIGKILLs it, reaps it -> PRADYOS_KILL_OK. Gate smoke-kill. */
                user_boot_from_sfs(cap, smnt, "KILL.ELF", killtest_elf, killtest_elf_end, 0);
                /* proc (DDR-756): self-rename probe — SYS_SETNAME then verifies the
                 * new name via SYS_GETPROCS -> PRADYOS_SETNAME_OK. Gate smoke-setname. */
                user_boot_from_sfs(cap, smnt, "SETNAME.ELF", setnametest_elf, setnametest_elf_end, 0);
                /* sec (DDR-758): hostile-syscall fuzz — 3000 bad NSI numbers +
                 * wild pointers; kernel must survive -> PRADYOS_FUZZ_OK. Gate
                 * smoke-syscallfuzz. */
                user_boot_from_sfs(cap, smnt, "FUZZ.ELF", syscallfuzz_elf, syscallfuzz_elf_end, 0);
                /* fs (DDR-739): per-process root-mount probe. Spawned from its
                 * embedded bytes (not via SFS — root_mnt is set BEFORE unblock,
                 * which user_boot_from_sfs doesn't allow) with root_mnt pointed at
                 * the ext4 mount, only when blk3 is present. It proves SYS_OPEN
                 * resolves against the selected root. Exercised by smoke-rootmount. */
                if (ext4_mnt >= 0) {
                    struct tcb *rmp = 0;
                    uint64_t rlen = (uint64_t)((uintptr_t)rootmounttest_elf_end - (uintptr_t)rootmounttest_elf);
                    if (elf_load((void *)(uintptr_t)rootmounttest_elf, rlen,
                                 "ROOTMNT", &rmp) == ELF_OK && rmp) {
                        rmp->root_mnt = ext4_mnt;     /* select before unblock (cap-2a D3) */
                        sched_unblock(rmp);
                        kputs("[user] ELF loaded (embedded); ext4-rooted probe spawned\r\n");
                    }
                }
                /* fs (DDR-744): ring-3 file-lifecycle probe (O_CREAT open +
                 * SYS_UNLINK). Spawned with root_mnt = the SFS volume (the
                 * writable CoW root; FAT has no ring-3 create/unlink here), set
                 * before unblock like the ext4 probe. Proves the two new VFS
                 * mutations across the syscall boundary. Gate: smoke-fsrm. */
                /* DDR-880: stamp C. Every captured failure so far stops between
                 * stamp A and stamp B with the ext4 probe as the last thing
                 * spawned — a ~90-line window. This narrows it to one statement:
                 * if C prints and B does not, the thread is lost AFTER the ext4
                 * block and the next elf_load is the suspect; if C never prints,
                 * it is lost inside the ext4 block itself. */
                kputs("[boot-stamp] C ext4-done t="); kputdec(g_ticks); kputs("\r\n");
                {
                    struct tcb *fp = 0;
                    uint64_t flen = (uint64_t)((uintptr_t)fsrmtest_elf_end - (uintptr_t)fsrmtest_elf);
                    if (elf_load((void *)(uintptr_t)fsrmtest_elf, flen,
                                 "FSRMTEST", &fp) == ELF_OK && fp) {
                        fp->root_mnt = smnt;          /* SFS root before unblock  */
                        smnt_pid[0] = fp->pid;        /* DDR-967: wait on it below */
                        sched_unblock(fp);
                        kputs("[user] ELF loaded (embedded); SFS-rooted fsrm probe spawned\r\n");
                    }
                }
                /* DDR-866 (item 20): ring-3 ftruncate probe — shrink, grow
                 * with zero-fill, truncate-to-zero, negative-length refusal.
                 *
                 * OPT-IN via DDR-804, unlike the fsrm probe beside it, because
                 * this one CREATES A FILE ON THE SHARED SFS ROOT. Running it
                 * every boot would change what every other SFS gate sees, so a
                 * failure elsewhere could be this probe's leftovers. */
                /* ADR-038: demand-paged-stack probe. Behind probe_enabled
                 * because arm 3 deliberately overflows the guard page and dies —
                 * an unconditional spawn would put a killed process in every
                 * boot and every other gate's log. */
                if (probe_enabled("stackdemand")) {
                    struct tcb *sp2 = probe_spawn("stackdemand", "STACKDEMAND");   /* DDR-1215 A4 */
                    if (sp2) {
                        sched_unblock(sp2);
                        kputs("[user] ELF loaded (pack); stackdemand probe spawned\r\n");
                    } else {
                        kputs("[user] stackdemand probe FAILED to load\r\n");
                    }
                }
                /* DDR-973: FAT32 multi-cluster read regression probe.
                 *
                 * Rooted at `mnt` -- the FAT32 volume -- not `smnt`, because the
                 * FAT reader is what is under test. Every other probe in this
                 * block roots at SFS, so this one states it: `mnt` is the stable
                 * FAT mount chosen at the top of this function and made the
                 * process root by vfs_set_default_mnt (main.c:1128), and it is
                 * NOT reformatted by the destructive self-tests below.
                 *
                 * Opt-in (DDR-804) for the reason the ftruncate probe beside it
                 * is: its arm C execve's /CMUSL.ELF, whose PRADYOS_MUSL_OK would
                 * otherwise appear a second time in every other gate's log. The
                 * gate asserts that marker's COUNT, so the extra copy is the
                 * signal -- it must not be background noise.
                 *
                 * root_mnt is set BEFORE sched_unblock (DDR-957 ordering): this
                 * uses the raw elf_load path, so the assignment and the unblock
                 * are separate statements and the order is the whole point. */
                if (probe_enabled("fat32mc")) {
                    /* DDR-970: cast to uintptr_t first -- two distinct linker
                     * symbols, so subtracting them as pointers is undefined
                     * (C11 6.5.6). */
                    struct tcb *fm = probe_spawn("fat32mctest", "FAT32MC");
                    if (fm) {
                        fm->root_mnt = mnt;           /* FAT root before unblock */
                        sched_unblock(fm);
                        kputs("[user] ELF loaded (embedded); FAT-rooted multi-cluster probe spawned\r\n");
                    } else {
                        kputs("[user] FAT32 multi-cluster probe FAILED to load\r\n");
                    }
                }
                /* DDR-1015: Section 3C ACTION_READ_FILE, end to end. Rooted at
                 * the FAT mount so the approved read has a real file to open,
                 * and root_mnt is set BEFORE sched_unblock for the DDR-957
                 * ordering reason spelled out above.
                 *
                 * is_agent, deliberately: an agent is the actor that holds no
                 * authority of its own, which is the property the pipeline
                 * exists to enforce. Sovereign mode is the ADR-026 D2 default
                 * (aether_queue.c:37), and ACTION_READ_FILE is not in
                 * aether_action_forces_pending(), so it auto-approves and this
                 * probe needs no second privileged actor -- unlike the four
                 * force-pending types, whose gates must assert PENDING instead
                 * (DDR-1013 §2.1). */
                if (probe_enabled("actionread")) {
                    struct tcb *ar = probe_spawn("actionreadtest", "ACTIONREAD");
                    if (ar) {
                        ar->is_agent = 1;
                        ar->root_mnt = mnt;           /* FAT root before unblock */
                        sched_unblock(ar);
                        kputs("[user] 3C ACTION_READ_FILE probe spawned (agent, FAT-rooted)\r\n");
                    } else {
                        kputs("[user] ACTIONREAD probe FAILED to load\r\n");
                    }
                }
                /* DDR-1016: Section 3C ACTION_DELETE_FILE -- the FIRST
                 * force-pending type. Rooted at the SFS mount, not the FAT one:
                 * this probe creates and deletes files, so it needs the writable
                 * CoW root, and root_mnt is set BEFORE sched_unblock for the
                 * DDR-957 ordering reason.
                 *
                 * Its pid goes in smnt_pid so the destructive umount below waits
                 * for it (DDR-967) -- without that, the umount can land while the
                 * probe still holds the root and the failure reads as a delete
                 * bug rather than a teardown race.
                 *
                 * is_agent, and no approver anywhere in this boot: that is the
                 * measurement. aether_action_forces_pending() keeps DELETE_FILE
                 * PENDING even in sovereign mode (DDR-842 S4), so the gate
                 * asserts the verdict never arrives and the file survives. */
                if (probe_enabled("actiondel")) {
                    struct tcb *ad = probe_spawn("actiondeltest", "ACTIONDEL");
                    if (ad) {
                        ad->is_agent  = 1;
                        ad->root_mnt  = smnt;         /* SFS root before unblock */
                        smnt_pid[3]   = ad->pid;      /* DDR-967 */
                        sched_unblock(ad);
                        kputs("[user] 3C ACTION_DELETE_FILE probe spawned (agent, SFS-rooted)\r\n");
                    } else {
                        kputs("[user] ACTIONDEL probe FAILED to load\r\n");
                    }
                }
                /* DDR-1031: SYS_MPROTECT. FAT-rooted and NOT in smnt_pid -- it
                 * touches no files, so it neither needs the writable SFS root
                 * nor belongs in the DDR-967 umount wait. Not an agent: it
                 * exercises a plain POSIX syscall, not the AETHER surface. */
                /* DDR-1181 (C1.4 P1): threads. FAT-rooted and NOT in smnt_pid:
                 * it creates no file on the SFS root. Opt-in: it forks 34
                 * children and runs spinning threads on every vCPU, which would
                 * perturb every timing-sensitive gate if it ran each boot. */
                if (probe_enabled("thread")) {
                    kheap_large_selftest(300);  /* DDR-1207 arm KL (#135) */
                    struct tcb *th = probe_spawn("threadtest", "THREADTEST");   /* DDR-1215 A6 */
                    if (th) {
                        sched_unblock(th);
                        kputs("[user] thread probe spawned\r\n");
                    } else {
                        kputs("[user] thread probe FAILED to load\r\n");
                    }
                }
                /* DDR-1188 (C1.5 P1): smoke-schedclass. FAT-rooted, not in
                 * smnt_pid: it touches no files. Opt-in: it pins spinning
                 * threads to CPU 0 and CPU 1 for several seconds. */
                if (probe_enabled("schedclass")) {
                    struct tcb *sc = probe_spawn("schedtest", "SCHEDTEST");     /* DDR-1215 A6 */
                    if (sc) {
                        /* Arm H: a second, agent copy with no RES_SCHED. It is
                         * loaded and marked an agent while SCHEDTEST is still
                         * blocked, so SCHEDTEST can never find it without
                         * is_agent and grant it RT (CodeRabbit on #138). */
                        struct tcb *sa = probe_spawn("schedagt", "SCHEDAGT");
                        int sa_ok = sa != 0;
                        if (sa_ok)
                            sa->is_agent = 1;       /* authority BEFORE anyone runs */
                        /* DDR-1188 A4 S3: this launcher plays init (K1). It
                         * grants RES_SCHED, with the right to grant on, to
                         * the probe only, and opens the arm-P test hooks. */
                        g_sched_probe = 1;
                        if (sched_grant(sc, CAP_SCHED_RT | CAP_SCHED_GRANT) != 0)
                            kputs("[user] schedclass RES_SCHED grant FAILED\r\n");
                        sched_unblock(sc);
                        kputs("[user] schedclass probe spawned\r\n");
                        if (sa_ok)
                            sched_unblock(sa);
                        else
                            kputs("[user] schedclass agent copy FAILED to load\r\n");
                    } else {
                        kputs("[user] schedclass probe FAILED to load\r\n");
                    }
                }
                if (probe_enabled("mprotect")) {
                    struct tcb *mp = probe_spawn("mprotecttest", "MPROTECT");
                    if (mp) {
                        sched_unblock(mp);
                        kputs("[user] SYS_MPROTECT probe spawned\r\n");
                    } else {
                        kputs("[user] MPROTECT probe FAILED to load\r\n");
                    }
                }
                /* DDR-1090: is SIGKILL deliverable to a thread blocked in an
                 * unbounded kernel wait? FAT-rooted and NOT in smnt_pid -- it
                 * touches no files, only a pipe. Not an agent: AETHER_RATE_MAX
                 * would be irrelevant (the probe spends no syscalls in its
                 * spins) but the surface under test is plain POSIX. */
                if (probe_enabled("killblock")) {
                    struct tcb *kb = probe_spawn("killblocktest", "KILLBLOCK");
                    if (kb) {
                        sched_unblock(kb);
                        kputs("[user] KILLBLOCK probe spawned\r\n");
                    } else {
                        kputs("[user] KILLBLOCK probe FAILED to load\r\n");
                    }
                }
                /* DDR-1174 (C1.1): POSIX signal semantics. FAT-rooted, pipes
                 * only, not an agent. */
                if (probe_enabled("sigsem")) {
                    struct tcb *ss = probe_spawn("sigsemtest", "SIGSEM");
                    if (ss) {
                        sched_unblock(ss);
                        kputs("[user] SIGSEM probe spawned\r\n");
                    } else {
                        kputs("[user] SIGSEM probe FAILED to load\r\n");
                    }
                }
                /* DDR-1178 (C1.3 P1): anonymous MAP_SHARED across fork.
                 * A4.5 (P4): FAT-rooted, so arms FA-FG map a FAT32 file (a
                 * process reaches only its root mount); arms A-T touch no
                 * files. Root before unblock, as fat32mc. */
                if (probe_enabled("shm")) {
                    struct tcb *sm = probe_spawn("shmtest", "SHMTEST");   /* DDR-1215 A4 */
                    if (sm) {
                        sm->root_mnt = mnt;
                        sched_unblock(sm);
                        kputs("[user] SHM probe spawned\r\n");
                    } else {
                        kputs("[user] SHM probe FAILED to load\r\n");
                    }
                }
                /* DDR-1032: SYS_EXECVE argv/envp. FAT-rooted -- it execve's
                 * /ARGTEST.ELF, which is placed on the FAT volume because execve
                 * resolves against the PROCESS root (the same reason
                 * /EXECTEST.ELF lives there). Not in smnt_pid: it touches no
                 * files on the SFS root. */
                /* DDR-1189 Amendment 1 (C1.6 P1): smoke-dynlink arms A and B. */
                if (probe_enabled("dynlink")) {
                    struct tcb *dy = probe_spawn("dyntest", "DYNTEST");   /* DDR-1215 A4 */
                    if (dy) {
                        sched_unblock(dy);
                        kputs("[user] user ASLR probe spawned\r\n");
                    } else {
                        kputs("[user] DYNTEST probe FAILED to load\r\n");
                    }
                }
                if (probe_enabled("argv")) {
                    struct tcb *av = probe_spawn("argvtest", "ARGVTEST");
                    if (av) {
                        sched_unblock(av);
                        kputs("[user] execve argv/envp probe spawned\r\n");
                    } else {
                        kputs("[user] ARGVTEST probe FAILED to load\r\n");
                    }
                }
                /* DDR-1033: the ring-3 IPC door, spawned TWICE. is_ipc is a
                 * PER-PROCESS flag, so one process cannot exercise both the
                 * granted and the refused path -- and without the refused one
                 * the gate could be hardcoded open and still pass. The second
                 * spawn is deliberately NOT granted. */
                if (probe_enabled("ipc")) {
                    struct tcb *ig = 0, *ing = 0;
                    ig = probe_spawn("ipctest", "IPCGRANT");
                    if (ig) {
                        ipc_grant(ig);                 /* the door, kernel-side only */
                        sched_unblock(ig);
                    } else {
                        kputs("[user] IPC granted probe FAILED to load\r\n");
                    }
                    ing = probe_spawn("ipctest", "IPCDENY");
                    if (ing) {
                        /* THE DENY PROCESS HOLDS THE CAPABILITY AND NOT THE
                         * FLAG, and that is the whole point of this arm.
                         *
                         * Spawning it with neither made the arm pass for the
                         * WRONG REASON: ipc_send's own cap_authorize refuses a
                         * process with no handle, so `is_ipc` could have been
                         * deleted outright and the gate would still have gone
                         * green. Measured -- a mutant that defeated the is_ipc
                         * check still produced rc=-1. Granting the capability
                         * and then shutting the door is what makes arm B a test
                         * of the door rather than of the capability. */
                        ipc_grant(ing);
                        ing->is_ipc = 0;
                        sched_unblock(ing);
                    } else {
                        kputs("[user] IPC un-granted probe FAILED to load\r\n");
                    }
                    kputs("[user] ring-3 IPC door probes spawned (granted + un-granted)\r\n");

                    /* DDR-1084: the ACTION path into the same door. A THIRD
                     * process for DDR-1083's reason: it needs is_agent (to
                     * submit at all) AND the door, and IPCDENY exists precisely
                     * to lack the door, so neither existing spawn could carry
                     * it. Same probe key, so the arms land on smoke-sendipc and
                     * no new gate is created (DDR-1039's reasoning). It uses
                     * endpoint slots 4 and 5; ipctest uses slot 2. */
                    struct tcb *ia = probe_spawn("actionipctest", "ACTIONIPC");
                    if (ia) {
                        ia->is_agent = 1;              /* authority to PROPOSE */
                        ipc_grant(ia);                 /* authority to SEND */
                        sched_unblock(ia);
                        kputs("[user] 3C SEND_IPC probe spawned (agent + ipc door)\r\n");
                    } else {
                        kputs("[user] ACTIONIPC probe FAILED to load\r\n");
                    }
                }
                /* DDR-1034: the bounded experiment executor, spawned TWICE for
                 * the same reason and with the same fixture shape. is_exec is
                 * PER-PROCESS, so one process cannot exercise both paths. */
                if (probe_enabled("exp")) {
                    struct tcb *xg = 0, *xng = 0;
                    xg = probe_spawn("exptest", "EXPGRANT");
                    if (xg) {
                        exec_grant(xg);                /* the door, kernel-side only */
                        sched_unblock(xg);
                    } else {
                        kputs("[user] EXP granted probe FAILED to load\r\n");
                    }
                    xng = probe_spawn("exptest", "EXPDENY");
                    if (xng) {
                        /* HOLDS THE CAPABILITY, LACKS ONLY THE DOOR -- built
                         * this way from the start because DDR-1033 measured the
                         * alternative: with neither, cap_authorize refuses the
                         * call on its own and the is_exec check could be
                         * deleted outright with the gate still green. */
                        exec_grant(xng);
                        xng->is_exec = 0;
                        sched_unblock(xng);
                    } else {
                        kputs("[user] EXP un-granted probe FAILED to load\r\n");
                    }
                    kputs("[user] experiment executor probes spawned (granted + un-granted)\r\n");

                    /* DDR-1083: the ACTION path into the same executor. A THIRD
                     * process, not a flag on the two above: it needs is_agent
                     * (to submit at all -- sys_submit_action:117) AND the door,
                     * and the un-granted probe exists precisely to lack the
                     * door, so neither could carry this. It is spawned under the
                     * same probe key so its arms land on smoke-runexp and no new
                     * gate is created (DDR-1039's reasoning). */
                    struct tcb *xa = probe_spawn("actionexptest", "ACTIONEXP");
                    if (xa) {
                        xa->is_agent = 1;              /* authority to PROPOSE */
                        exec_grant(xa);                /* authority to RUN */
                        sched_unblock(xa);
                        kputs("[user] 3C RUN_EXPERIMENT probe spawned (agent + exec door)\r\n");
                    } else {
                        kputs("[user] ACTIONEXP probe FAILED to load\r\n");
                    }
                }
                /* DDR-1149: the domain capabilities, checked at submission.
                 * FOUR processes, one per role, because each flag and each
                 * handle is per-process and the gate must see every layer fail
                 * on its own (DDR-1033). Every role is is_agent: without it
                 * NSI 31/92 refuse before the domain check is ever reached, and
                 * the arms would be vacuous. argv[1] carries the role. */
                if (probe_enabled("domcap")) {
                    static const char *const roles[5] = { "GRANT", "NODOOR", "NOCAP", "DOORX", "CAPX" };
                    uint64_t dclen = (uint64_t)((uintptr_t)domcaptest_elf_end -
                                                (uintptr_t)domcaptest_elf);
                    for (int r = 0; r < 5; r++) {
                        char blob[24];
                        uint32_t n = 0;
                        const char *a0 = "DOMCAP";
                        for (const char *q = a0; *q; q++) blob[n++] = *q;
                        blob[n++] = 0;
                        for (const char *q = roles[r]; *q; q++) blob[n++] = *q;
                        blob[n++] = 0;
                        struct exec_args ea = { blob, n, 2, 0 };
                        struct tcb *dt = 0;
                        if (elf_load_args((void *)(uintptr_t)domcaptest_elf, dclen,
                                          "DOMCAP", &ea, &dt) != ELF_OK || !dt) {
                            kputs("[user] DOMCAP probe FAILED to load\r\n");
                            continue;
                        }
                        dt->is_agent = 1;                 /* authority to PROPOSE */
                        ocr_grant(dt); scene_grant(dt); browse_grant(dt);
                        if (r == 1) {                     /* NODOOR: caps, no flags */
                            dt->is_ocr = 0; dt->is_scene = 0; dt->is_browse = 0;
                        } else if (r == 2) {              /* NOCAP: flags, no caps */
                            dt->ocr_cap = CAP_NULL; dt->scene_cap = CAP_NULL;
                            dt->browse_cap = CAP_NULL;
                        } else if (r == 3) {              /* DOORX: OCR door, ALL caps */
                            dt->is_scene = 0; dt->is_browse = 0;
                        } else if (r == 4) {              /* CAPX: ALL doors, OCR cap */
                            dt->scene_cap = CAP_NULL; dt->browse_cap = CAP_NULL;
                        }
                        /* DOORX / CAPX, not one 'OCR only' role: DDR-1149 sec.4.1
                         * measured that with BOTH layers narrowed, a wrong
                         * per-type FLAG mapping is masked by the capability
                         * refusal (M3 passed). Each role narrows ONE layer. */
                        sched_unblock(dt);                /* authority BEFORE the first run */
                    }
                    kputs("[user] domain-capability probes spawned (GRANT NODOOR NOCAP DOORX CAPX)\r\n");
                }
                /* DDR-1150: SYS_LEDGER. Two processes by role (argv[1]): SOV is
                 * sovereign and stands in for the installer's KEYGEN; PLAIN is
                 * not, and must be refused on every op. Two processes rather than
                 * a fork, so the refused caller's authority is set here, by the
                 * kernel, and cannot be inherited by accident. */
                if (probe_enabled("ledger")) {
                    static const char *const lroles[2] = { "SOV", "PLAIN" };
                    uint64_t lglen = (uint64_t)((uintptr_t)ledgertest_elf_end -
                                                (uintptr_t)ledgertest_elf);
                    for (int r = 0; r < 2; r++) {
                        char blob[16];
                        uint32_t n = 0;
                        for (const char *q = "LEDGER"; *q; q++) blob[n++] = *q;
                        blob[n++] = 0;
                        for (const char *q = lroles[r]; *q; q++) blob[n++] = *q;
                        blob[n++] = 0;
                        struct exec_args ea = { blob, n, 2, 0 };
                        struct tcb *lt = 0;
                        if (elf_load_args((void *)(uintptr_t)ledgertest_elf, lglen,
                                          "LEDGER", &ea, &lt) != ELF_OK || !lt) {
                            kputs("[user] LEDGER probe FAILED to load\r\n");
                            continue;
                        }
                        if (r == 0)
                            lt->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(lt);
                    }
                    kputs("[user] ledger probes spawned (SOV PLAIN)\r\n");
                }
                /* DDR-1190 A1.11/A1.12: C2.1 P1a, gate smoke-swapent. One
                 * process per role (argv[1]); TAMPER, REPLAY and C2 are meant
                 * to be killed, so they cannot share a process with the arms
                 * that must finish. LEDGER is sovereign (SYS_LEDGER, arm N3). */
                if (probe_enabled("swap")) {
                    static const char *const sroles[5] = { "MAIN", "TAMPER", "REPLAY", "C2", "LEDGER" };
                    for (int r = 0; r < 5; r++) {
                        char blob[16];
                        uint32_t n = 0;
                        for (const char *q = "SWAP"; *q; q++) blob[n++] = *q;
                        blob[n++] = 0;
                        for (const char *q = sroles[r]; *q; q++) blob[n++] = *q;
                        blob[n++] = 0;
                        struct exec_args ea = { blob, n, 2, 0 };
                        struct tcb *st = probe_spawn_args("swaptest", "SWAP", &ea);  /* DDR-1215 A6 */
                        if (!st) {
                            kputs("[user] SWAP probe FAILED to load\r\n");
                            continue;
                        }
                        if (r == 4)
                            st->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(st);
                    }
                    kputs("[user] swap probes spawned (MAIN TAMPER REPLAY C2 LEDGER)\r\n");
                }
                /* DDR-1190 A2.7: C2.1 P1b, gate smoke-mempressure. MAIN is
                 * sovereign: SWAP_PROBE_SWAPON changes global state (A2.5). */
                if (probe_enabled("mem")) {
                    static const char mblob[] = "MEM\0MAIN";
                    struct exec_args ea = { mblob, sizeof mblob, 2, 0 };
                    struct tcb *mt = probe_spawn_args("memtest", "MEM", &ea);   /* DDR-1215 A6 */
                    if (mt) {
                        mt->is_sovereign = 1;             /* authority BEFORE the first run */
                        sched_unblock(mt);
                        kputs("[user] mem probe spawned (MAIN)\r\n");
                    } else {
                        kputs("[user] MEM probe FAILED to load\r\n");
                    }
                }
                if (probe_enabled("cputest")) {      /* DDR-1260 P1 */
                    struct tcb *ct = probe_spawn("cputest", "CPUTEST");
                    if (ct)
                        sched_unblock(ct);
                }
#if SAN_FUZZ
                for (int i = 0; i < 4 && probe_enabled("fuzzexec"); i++) {   /* DDR-1264: one for each slot */
                    char fblob[4] = { 'F', 0, (char)('0' + i), 0 };
                    struct exec_args ea = { fblob, sizeof fblob, 2, 0 };
                    struct tcb *fx = probe_spawn_args("fuzzexec", "FUZZEXEC", &ea);
                    if (fx)
                        sched_unblock(fx);
                }
#endif
                if (probe_enabled("fpustate")) {     /* DDR-1250 */
                    struct tcb *fs = probe_spawn("fpustate", "FPUSTATE");
                    if (fs)
                        sched_unblock(fs);
                }
                /* DDR-1213 P1: C2.2, gate smoke-vfs (open file descriptions).
                 * P2b: sovereign, for SYS_PCACHE_PROBE's DISCARD, DIRTY,
                 * FSKIND and FREE ops (P2b.1); FAT32-rooted. */
                if (probe_enabled("vfs")) {
                    struct tcb *vt = probe_spawn("vfstest", "VFSTEST");   /* DDR-1215 A3 */
                    if (vt) {
                        vt->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(vt);
                        kputs("[user] vfs probe spawned\r\n");
                    } else {
                        kputs("[user] vfs probe FAILED to load\r\n");
                    }
                }
                /* DDR-1222 §9.3: C3.1 P1, gate smoke-dac. A pack probe.
                 * Sovereign only so /sfs routes (DDR-1213 P4.5; A1 item 15):
                 * no discretionary check reads is_sovereign. */
                if (probe_enabled("dac")) {
                    struct tcb *dt = probe_spawn("dactest", "DACTEST");
                    if (dt) {
                        dt->is_sovereign = 1;         /* authority BEFORE the first run */
                        smnt_pid[10] = dt->pid;       /* DDR-967; A1 item 17 */
                        sched_unblock(dt);
                        kputs("[user] ELF loaded (pack); dac probe spawned\r\n");
                    } else {
                        kputs("[user] dac probe FAILED to load\r\n");
                    }
                }
                /* DDR-1225 P1: C3.2, gate smoke-scfilter. A pack probe with no
                 * special authority; it uses the root disk only. */
                if (probe_enabled("scfilter")) {
                    struct tcb *sf = probe_spawn("scftest", "SCFTEST");
                    if (sf) {
                        sched_unblock(sf);
                        kputs("[user] ELF loaded (pack); scfilter probe spawned\r\n");
                    } else {
                        kputs("[user] scfilter probe FAILED to load\r\n");
                    }
                }
                /* DDR-1225 P2a: C3.2, gate smoke-pidns. As above. */
                if (probe_enabled("pidns")) {
                    struct tcb *np = probe_spawn("nstest", "NSTEST");
                    if (np) {
                        sched_unblock(np);
                        kputs("[user] ELF loaded (pack); pidns probe spawned\r\n");
                    } else {
                        kputs("[user] pidns probe FAILED to load\r\n");
                    }
                }
                /* DDR-1225 P2b: C3.2, gate smoke-hostname. As above. */
                if (probe_enabled("hostname")) {
                    struct tcb *hp = probe_spawn("hosttest", "HOSTTEST");
                    if (hp) {
                        sched_unblock(hp);
                        kputs("[user] ELF loaded (pack); hostname probe spawned\r\n");
                    } else {
                        kputs("[user] hostname probe FAILED to load\r\n");
                    }
                }
                /* DDR-1225 P3: C3.2, gate smoke-mountns. Sovereign so /fat and
                 * /sfs route (DDR-1213 P4.5); it uses /sfs, so the umount
                 * below waits for it. */
                if (probe_enabled("mountns")) {
                    struct tcb *mp = probe_spawn("mnttest", "MNTTEST");
                    if (mp) {
                        mp->is_sovereign = 1;         /* authority BEFORE the first run */
                        smnt_pid[11] = mp->pid;       /* DDR-967 */
                        sched_unblock(mp);
                        kputs("[user] ELF loaded (pack); mountns probe spawned\r\n");
                    } else {
                        kputs("[user] mountns probe FAILED to load\r\n");
                    }
                }
                /* DDR-1225 P4b: C3.2, gate smoke-userns. On the SFS disk, which
                 * stores owners, and sovereign: U0 is that refusal, and its
                 * children, which do the rest, are not. */
                if (probe_enabled("userns")) {
                    struct tcb *up = probe_spawn("usernstest", "USERNSTEST");
                    if (up) {
                        up->root_mnt = smnt;          /* SFS root before unblock */
                        up->is_sovereign = 1;         /* authority BEFORE the first run */
                        smnt_pid[12] = up->pid;       /* DDR-967 */
                        sched_unblock(up);
                        kputs("[user] ELF loaded (pack); userns probe spawned\r\n");
                    } else {
                        kputs("[user] userns probe FAILED to load\r\n");
                    }
                }
                /* DDR-1225 P5a: C3.2, gate smoke-rgroup. On the FAT disk, where a
                 * write over cached bytes waits for the kernel's own thread and a
                 * file can be mapped shared; so NOT in smnt_pid. Sovereign: G6
                 * empties the page cache. */
                if (probe_enabled("rgroup")) {
                    struct tcb *rp = probe_spawn("rgrouptest", "RGROUPTEST");
                    if (rp) {
                        rp->root_mnt = mnt;           /* FAT root before unblock */
                        rp->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(rp);
                        kputs("[user] ELF loaded (pack); rgroup probe spawned\r\n");
                    } else {
                        kputs("[user] rgroup probe FAILED to load\r\n");
                    }
                }
                /* DDR-1232 P3: canaries in programs, gate smoke-harden. */
                if (probe_enabled("ssp")) {
                    struct tcb *sc = probe_spawn("ssptest", "SSPTEST");
                    if (sc) {
                        sc->root_mnt = mnt;           /* FAT root before unblock */
                        sched_unblock(sc);
                        kputs("[user] ELF loaded (pack); ssp probe spawned\r\n");
                    } else {
                        kputs("[user] ssp probe FAILED to load\r\n");
                    }
                }
                /* DDR-1225 P5b: C3.2, gate smoke-memlimit. On the FAT disk, where
                 * the copy of this program is that it executes. */
                if (probe_enabled("memlimit")) {
                    struct tcb *ml = probe_spawn("memlimittest", "MEMLIMTEST");
                    if (ml) {
                        ml->root_mnt = mnt;           /* FAT root before unblock */
                        sched_unblock(ml);
                        kputs("[user] ELF loaded (pack); memlimit probe spawned\r\n");
                    } else {
                        kputs("[user] memlimit probe FAILED to load\r\n");
                    }
                }
                /* DDR-1225 P4a: C3.2, gate smoke-netns. One program, twice in
                 * turn: an ordinary process, then a sovereign one. */
                if (probe_enabled("netns")) {
                    int netallow_add(uint32_t host_be, uint16_t port);
                    (void)netallow_add(0x7F000001u, 8007);   /* the echo server */
                    (void)netallow_add(0x7F000001u, 53);     /* nobody answers  */
                    for (uint32_t i = 0; i < 2; i++) {
                        struct tcb *np = probe_spawn("netnstest", "NETNSTEST");
                        if (!np) {
                            kputs("[user] netns probe FAILED to load\r\n");
                            break;
                        }
                        uint32_t npid = np->pid;      /* DDR-967 */
                        np->is_net = 1;               /* authority BEFORE the first run */
                        np->is_sovereign = i;
                        sched_unblock(np);
                        kputs("[user] ELF loaded (pack); netns probe spawned\r\n");
                        uint64_t ddl = g_ticks + 3000;       /* at most 30 s each */
                        while (sched_find_pid(npid) && g_ticks < ddl)
                            yield();
                    }
                }
                /* DDR-1239 P3: C4.2, gate smoke-ipv6. One program, five parts in
                 * turn, each with its own authority (user/net6test.c). */
                for (int i = 0; probe_enabled("net6") && i < 5; i++) {
                    const char blob[] = { 'N', 'E', 'T', '6', 0, (char)('a' + i), 0 };
                    struct exec_args na = { blob, sizeof blob, 2, 0 };
                    struct tcb *n6 = probe_spawn_args("net6test", "NET6TEST", &na);
                    if (!n6) {
                        kputs("[user] net6 probe FAILED to load\r\n");
                        break;
                    }
                    uint32_t npid = n6->pid;              /* DDR-967 */
                    n6->is_net = i == 1 || i == 3;        /* authority BEFORE the first run */
                    n6->is_sovereign = i == 0 || i >= 3;
                    sched_unblock(n6);
                    uint64_t ddl = g_ticks + 4000;        /* at most 40 s each */
                    while (sched_find_pid(npid) && g_ticks < ddl)
                        yield();
                }
                /* DDR-1240 P1: C3.4, gate smoke-firewall. One program, three parts in
                 * turn: without authority, in its own namespace, and the operator's
                 * (user/fwtest.c). */
                for (int i = 0; probe_enabled("fw") && i < 3; i++) {
                    const char blob[] = { 'F', 'W', 0, (char)('a' + i), 0 };
                    struct exec_args fa = { blob, sizeof blob, 2, 0 };
                    struct tcb *ft = probe_spawn_args("fwtest", "FWTEST", &fa);
                    if (!ft) {
                        kputs("[user] fw probe FAILED to load\r\n");
                        break;
                    }
                    uint32_t fpid = ft->pid;              /* DDR-967 */
                    ft->is_net = i == 0;                  /* authority BEFORE the first run */
                    ft->is_sovereign = i > 0;
                    sched_unblock(ft);
                    uint64_t ddl = g_ticks + 20000;       /* at most 200 s each */
                    while (sched_find_pid(fpid) && g_ticks < ddl)
                        yield();
                }
                if (probe_enabled("agentui")) {
                    /* DDR-1254 P2: one process per role, as in domcap. The one with both
                     * the flag and the handle first; the reader of the audit log last. */
                    static const char part[] = "bdhpa";
                    for (int i = 0; part[i]; i++) {
                        char blob[8] = { 'U', 0, part[i], 0 };
                        struct exec_args ea = { blob, 4, 2, 0 };
                        struct tcb *wt = probe_spawn_args("agentui", "AGENTUI", &ea);
                        if (!wt)
                            break;
                        if (part[i] == 'b' || part[i] == 'd' || part[i] == 'h') {
                            wt->is_agent = 1;
                            uiread_grant(wt);
                        }
                        if (part[i] == 'd')
                            wt->uiread_cap = CAP_NULL;
                        if (part[i] == 'h')
                            wt->is_uiread = 0;
                        sched_unblock(wt);
                    }
                }
                if (probe_enabled("agenttype")) {
                    /* DDR-1254 P3: a window, the operator, an agent that may only read,
                     * and the agent under test. */
                    static const char part[] = "wonb";
                    for (int i = 0; part[i]; i++) {
                        char blob[8] = { 'T', 0, part[i], 0 };
                        struct exec_args ea = { blob, 4, 2, 0 };
                        struct tcb *yt = probe_spawn_args("agenttype", "AGENTTYPE", &ea);
                        if (!yt)
                            break;
                        yt->is_sovereign = part[i] == 'o';
                        if (part[i] == 'n' || part[i] == 'b') {
                            yt->is_agent = 1;
                            uiread_grant(yt);
                        }
                        if (part[i] == 'b')
                            uiinput_grant(yt);
                        sched_unblock(yt);
                    }
                }
                /* DDR-1256: what the domain agents did, and the human who decides. One
                 * part for each gate: two of them would both answer. */
                for (int i = 0; i < 9; i++) {
                    char name[] = "rolewatch-?", blob[8] = { 'W', 0, "ivchwdusl"[i], 0 };
                    name[10] = blob[2];
                    if (!probe_enabled(name))
                        continue;
                    struct exec_args ea = { blob, 4, 2, 0 };
                    struct tcb *wt = probe_spawn_args("rolewatch", "ROLEWATCH", &ea);
                    if (!wt)
                        break;
                    wt->is_sovereign = 1;
                    sched_unblock(wt);
                }
                if (probe_enabled("agenttune")) {
                    /* DDR-1254 P5: the operator, an agent without the right, and the
                     * agent under test. */
                    static const char part[] = "onb";
                    for (int i = 0; part[i]; i++) {
                        char blob[8] = { 'T', 0, part[i], 0 };
                        struct exec_args ea = { blob, 4, 2, 0 };
                        struct tcb *tt = probe_spawn_args("agenttune", "AGENTTUNE", &ea);
                        if (!tt)
                            break;
                        tt->is_sovereign = part[i] == 'o';
                        tt->is_agent = part[i] != 'o';
                        if (part[i] == 'b')
                            tune_grant(tt);
                        sched_unblock(tt);
                    }
                }
                if (probe_enabled("agentshell")) {
                    /* DDR-1254 P4: the operator, an agent without the right, and the
                     * agent under test. */
                    static const char part[] = "onb";
                    for (int i = 0; part[i]; i++) {
                        char blob[8] = { 'B', 0, part[i], 0 };
                        struct exec_args ea = { blob, 4, 2, 0 };
                        struct tcb *bt = probe_spawn_args("agentshell", "AGENTSHELL", &ea);
                        if (!bt)
                            break;
                        bt->is_sovereign = part[i] == 'o';
                        bt->is_agent = part[i] != 'o';
                        if (part[i] == 'b')
                            shell_grant(bt);
                        sched_unblock(bt);
                    }
                }
                if (probe_enabled("agentroot")) {
                    /* DDR-1254 P1: user 0 as a process, an agent, an agent's child. */
                    static const char part[] = "rac";
                    for (int i = 0; part[i]; i++) {
                        char blob[8] = { 'A', 0, part[i], 0 };
                        struct exec_args ea = { blob, 4, 2, 0 };
                        struct tcb *rt = probe_spawn_args("agentroot", "AGENTROOT", &ea);
                        if (!rt)
                            break;
                        uint32_t rpid = rt->pid;              /* DDR-967 */
                        rt->is_agent = part[i] != 'r';
                        sched_unblock(rt);
                        uint64_t ddl = g_ticks + 8000;
                        while (sched_find_pid(rpid) && g_ticks < ddl)
                            yield();
                    }
                }
                if (probe_enabled("guest")) {              /* DDR-1249: C5.2, gate smoke-guest */
                    struct tcb *gt = probe_spawn("guesttest", "GUESTTEST");
                    if (!gt) {
                        kputs("[user] guest probe FAILED to load\r\n");
                    } else {
                        uint32_t gpid = gt->pid;              /* DDR-967 */
                        sched_unblock(gt);
                        uint64_t ddl = g_ticks + 20000;
                        while (sched_find_pid(gpid) && g_ticks < ddl)
                            yield();
                    }
                }
                /* DDR-1241 P2: C4.4, gate smoke-audio: sovereign, then not. */
                for (int i = 0; probe_enabled("audio") && i < 2; i++) {
                    const char blob[] = { 'A', 'U', 0, i ? 'n' : 's', 0 };
                    struct exec_args aa = { blob, sizeof blob, 2, 0 };
                    struct tcb *at = probe_spawn_args("audiotest", "AUDIOTEST", &aa);
                    if (!at) {
                        kputs("[user] audio probe FAILED to load\r\n");
                        break;
                    }
                    uint32_t apid = at->pid;              /* DDR-967 */
                    at->is_sovereign = i == 0;            /* authority BEFORE the first run */
                    sched_unblock(at);
                    uint64_t ddl = g_ticks + 20000;
                    while (sched_find_pid(apid) && g_ticks < ddl)
                        yield();
                }
                /* DDR-1242: C4.5, gates smoke-display, -pointer and -monitors. */
                char part = probe_enabled("display") ? 'd' : probe_enabled("pointer") ? 'p'
                            : probe_enabled("monitors") ? 'm' : 0;
                if (part) {
                    const char blob[] = { 'D', 0, part, 0 };
                    struct exec_args da = { blob, sizeof blob, 2, 0 };
                    struct tcb *dt = probe_spawn_args("displaytest", "DISPTEST", &da);
                    if (!dt)
                        kputs("[user] display probe FAILED to load\r\n");
                    else
                        sched_unblock(dt);
                }
                /* DDR-1245: C4.5, gate smoke-touch. */
                if (probe_enabled("touch")) {
                    struct tcb *tt = probe_spawn("touchtest", "TOUCHTST");
                    if (!tt) {
                        kputs("[user] touch probe FAILED to load\r\n");
                    } else {
                        tt->is_sovereign = 1;             /* only to suspend */
                        sched_unblock(tt);
                    }
                }
                /* DDR-1245: C4.5, gate smoke-keyhelp. */
                if (probe_enabled("keyhelp")) {
                    struct tcb *kt = probe_spawn("keyhelptest", "KEYHTST");
                    if (!kt) {
                        kputs("[user] keyhelp probe FAILED to load\r\n");
                    } else {
                        kt->is_sovereign = 1;             /* only to suspend */
                        sched_unblock(kt);
                    }
                }
                /* DDR-1244: C4.5, gate smoke-battery. */
                if (probe_enabled("battery") || probe_enabled("batsleep")) {
                    static const char sleeps[] = "BATTTEST\0S";
                    const struct exec_args sa = { sleeps, sizeof sleeps, 2, 0 };
                    int s = probe_enabled("batsleep");
                    struct tcb *bt = probe_spawn_args("batterytest", "BATTTEST", s ? &sa : 0);
                    if (!bt) {
                        kputs("[user] battery probe FAILED to load\r\n");
                    } else {
                        bt->is_sovereign = s;             /* only to suspend */
                        sched_unblock(bt);
                    }
                }
                /* DDR-1243: C4.5, gate smoke-suspend. */
                if (probe_enabled("suspend") || probe_enabled("sususb")) {
                    /* S13: lock inc byte [cs:0x10]; cli; 1: hlt; jmp 1b */
                    static const uint8_t trap[17] = { 0xF0, 0x2E, 0xFE, 0x06, 0x10, 0x00,
                                                      0xFA, 0xF4, 0xEB, 0xFD };
                    memcpy((void *)(uintptr_t)0x10000u, trap, sizeof trap);
                    static const char usb[] = "SUSPTEST\0U";
                    const struct exec_args ua = { usb, sizeof usb, 2, 0 };
                    struct tcb *pt = probe_spawn_args("suspendtest", "SUSPTEST",
                                                      probe_enabled("sususb") ? &ua : 0);
                    if (!pt) {
                        kputs("[user] suspend probe FAILED to load\r\n");
                    } else {
                        pt->is_sovereign = 1;             /* authority BEFORE the first run */
                        sched_unblock(pt);
                    }
                }
                /* DDR-1225 P6a: C3.2, gate smoke-mac. One program on the SFS
                 * disk, three times in turn: sovereign, to load the policy and
                 * fork the arms; then twice with the grants a child never gets. */
                if (probe_enabled("mac")) {
                    int netallow_add(uint32_t host_be, uint16_t port);
                    (void)netallow_add(0x7F000001u, 8007);   /* the echo server */
                    (void)netallow_add(0x7F000001u, 53);     /* nobody answers  */
                    for (int i = 0; i < 3; i++) {
                        struct tcb *mc = probe_spawn("mactest", "MACTEST");
                        if (!mc) {
                            kputs("[user] mac probe FAILED to load\r\n");
                            break;
                        }
                        smnt_pid[13] = mc->pid;       /* DDR-967 */
                        mc->root_mnt = smnt;          /* SFS root before unblock */
                        mc->is_sovereign = i == 0;    /* authority BEFORE the first run */
                        if (i) {
                            mc->is_net = mc->is_memory = 1;
                            ipc_grant(mc);
                        }
                        sched_unblock(mc);
                        kputs("[user] ELF loaded (pack); mac probe spawned\r\n");
                        uint64_t ddl = g_ticks + 3000;       /* at most 30 s each */
                        while (sched_find_pid(smnt_pid[13]) && g_ticks < ddl)
                            yield();
                    }
                }
                /* DDR-1190 A3.7: C2.1 P2, gate smoke-pagecache. Sovereign:
                 * SYS_PCACHE_PROBE's DISCARD drops dirty pages unwritten. */
                if (probe_enabled("pcache")) {
                    struct tcb *pt = probe_spawn("pcachetest", "PCACHE");   /* DDR-1215 A4 */
                    if (pt) {
                        pt->is_sovereign = 1;             /* authority BEFORE the first run */
                        sched_unblock(pt);
                        kputs("[user] pcache probe spawned\r\n");
                    } else {
                        kputs("[user] pcache probe FAILED to load\r\n");
                    }
                }
                /* DDR-1037: POSIX poll(). One process -- unlike is_ipc/is_exec
                 * there is no per-process door here, so a second un-granted
                 * spawn would exercise nothing. */
                if (probe_enabled("poll")) {
                    struct tcb *pp = probe_spawn("polltest", "POLLTEST");
                    if (pp) {
                        sched_unblock(pp);
                        kputs("[user] poll probe spawned\r\n");
                    } else {
                        kputs("[user] POLLTEST probe FAILED to load\r\n");
                    }
                }
                /* DDR-1017: Section 3C ACTION_SPAWN_PROCESS, the second
                 * force-pending type. FAT-rooted (like the actionread probe and
                 * unlike actiondel): it touches no files, so it neither needs
                 * the writable SFS root nor belongs in smnt_pid -- adding it to
                 * that wait would make the destructive umount block on a probe
                 * that has nothing to do with it.
                 *
                 * It FORKS, deliberately: the control arm proves fork+reap work
                 * in this boot, which is what makes "no child after the action"
                 * evidence rather than a tautology. The child exits immediately,
                 * so nothing outlives the probe. */
                if (probe_enabled("actionspawn")) {
                    struct tcb *as = probe_spawn("actionspawntest", "ACTIONSPAWN");
                    if (as) {
                        as->is_agent = 1;
                        as->root_mnt = mnt;           /* FAT root before unblock */
                        sched_unblock(as);
                        kputs("[user] 3C ACTION_SPAWN_PROCESS probe spawned (agent)\r\n");
                    } else {
                        kputs("[user] ACTIONSPAWN probe FAILED to load\r\n");
                    }
                }
                /* DDR-1018: Section 3C ACTION_QUERY_MEMORY. Auto-approving (not
                 * in aether_action_forces_pending), so it needs no second
                 * privileged actor -- DDR-1015's shape.
                 *
                 * is_memory as well as is_agent: sys_memory_read/write require
                 * CAP_MEMORY (sys_agentmem.c:20/48) and return -EPERM otherwise.
                 * NOT is_sovereign, deliberately -- that ALSO satisfies the
                 * check, and then the gate would say nothing about an ordinary
                 * agent's authority, which is the whole subject. */
                if (probe_enabled("actionquery")) {
                    struct tcb *aq = probe_spawn("actionquerytest", "ACTIONQUERY");
                    if (aq) {
                        aq->is_agent  = 1;
                        aq->is_memory = 1;            /* CAP_MEMORY, DDR-836 */
                        aq->root_mnt  = mnt;
                        sched_unblock(aq);
                        kputs("[user] 3C ACTION_QUERY_MEMORY probe spawned (agent+CAP_MEMORY)\r\n");
                    } else {
                        kputs("[user] ACTIONQUERY probe FAILED to load\r\n");
                    }
                }
                /* DDR-1020: 3C PROPOSE_HYPOTHESIS + EVOLVE_GENOME in one probe.
                 * SFS-rooted (it writes /HYPO.TXT and /GENOME.TXT) and therefore
                 * in smnt_pid, so the destructive umount below waits for it
                 * (DDR-967) rather than pulling the root out mid-write and
                 * making a teardown race read as a policy failure. */
                if (probe_enabled("actionhypo")) {
                    struct tcb *ah = probe_spawn("actionhypotest", "ACTIONHYPO");
                    if (ah) {
                        ah->is_agent = 1;
                        ah->root_mnt = smnt;          /* SFS root before unblock */
                        smnt_pid[4]  = ah->pid;       /* DDR-967 */
                        sched_unblock(ah);
                        kputs("[user] 3C HYPOTHESIS+GENOME probe spawned (agent, SFS-rooted)\r\n");
                    } else {
                        kputs("[user] ACTIONHYPO probe FAILED to load\r\n");
                    }
                }
                /* DDR-1190 A3.17: arms G and G2, the page cache's SFS deferral.
                 * A second PCACHE instance run with argument SFS, rooted on the
                 * SFS mount, sovereign (DISCARD drops buffers unwritten), and in
                 * smnt_pid so the destructive umount below waits for it. */
                if (probe_enabled("pcache")) {
                    static const char pblob[] = "PCACHE\0SFS";
                    struct exec_args pa = { pblob, sizeof pblob, 2, 0 };
                    struct tcb *ps = probe_spawn_args("pcachetest", "PCACHESFS", &pa);   /* DDR-1215 A4 */
                    if (ps) {
                        ps->is_sovereign = 1;         /* authority BEFORE the first run */
                        ps->root_mnt = smnt;          /* SFS root before unblock */
                        smnt_pid[6]  = ps->pid;       /* DDR-967 */
                        sched_unblock(ps);
                        kputs("[user] pcache SFS probe spawned (SFS-rooted)\r\n");
                    } else {
                        kputs("[user] pcache SFS probe FAILED to load\r\n");
                    }
                }
                /* DDR-1213 P2b: the vfs probe's SFS arms (I1b, I2, I5). A
                 * second VFSTEST rooted on the SFS mount, sovereign as the
                 * first, in smnt_pid so the destructive umount waits for it. */
                if (probe_enabled("vfs")) {
                    struct tcb *v2 = probe_spawn("vfstest", "VFSTEST2");
                    if (v2) {
                        v2->is_sovereign = 1;         /* authority BEFORE the first run */
                        v2->root_mnt = smnt;          /* SFS root before unblock */
                        smnt_pid[7]  = v2->pid;       /* DDR-967 */
                        sched_unblock(v2);
                        kputs("[user] vfs SFS probe spawned (SFS-rooted)\r\n");
                    } else {
                        kputs("[user] vfs SFS probe FAILED to load\r\n");
                    }
                }
                /* DDR-1213 P4.2, P4.5: the mount-point arms. VFSTEST3 is on
                 * the system root and sovereign (routing is for sovereign
                 * callers until C3.1), argv[1] "M": M1 to M3C, in smnt_pid so
                 * the destructive umount waits for its /sfs reads. VFSTEST4 is
                 * not sovereign, argv[1] "N": M5, in smnt_pid too, as a mutant that
                 * routes it reaches /sfs. */
                if (probe_enabled("vfs")) {
                    static const char mblob[] = "VFSTEST\0M";
                    static const char nblob[] = "VFSTEST\0N";
                    struct exec_args ma = { mblob, sizeof mblob, 2, 0 };
                    struct exec_args na = { nblob, sizeof nblob, 2, 0 };
                    struct tcb *v3 = probe_spawn_args("vfstest", "VFSTEST3", &ma);
                    if (v3) {
                        v3->is_sovereign = 1;         /* authority BEFORE the first run */
                        smnt_pid[8]  = v3->pid;       /* DDR-967 */
                        sched_unblock(v3);
                        kputs("[user] vfs mount-point probe spawned\r\n");
                    } else {
                        kputs("[user] vfs mount-point probe FAILED to load\r\n");
                    }
                    struct tcb *v4 = probe_spawn_args("vfstest", "VFSTEST4", &na);
                    if (v4) {
                        smnt_pid[9]  = v4->pid;       /* DDR-967: it may reach /sfs */
                        sched_unblock(v4);
                        kputs("[user] vfs unrouted probe spawned\r\n");
                    } else {
                        kputs("[user] vfs unrouted probe FAILED to load\r\n");
                    }
                }
                /* DDR-1218 §3: ext4 journaled write. Pack probes, on the
                 * system root and sovereign (the /ext4 mount point and the
                 * VFS_PC_E4CRASH probe op both need it). Phase 1 ends in the
                 * crash hook; phase 2 checks what the mount replayed. */
                if (probe_enabled("ext4w") || probe_enabled("ext4w2") || probe_enabled("ext4w3") ||
                    probe_enabled("ext4w4") || probe_enabled("ext4w5")) {
                    const char *pn = probe_enabled("ext4w2") ? "e4wtest2"   /* A7: ext4w3 */
                                   : probe_enabled("ext4w3") ? "e4wtest3"
                                   : probe_enabled("ext4w4") ? "e4wtest4"   /* A8 */
                                   : probe_enabled("ext4w5") ? "e4wtest5"   /* A12 */
                                   : "e4wtest1";
                    struct tcb *ew = probe_spawn(pn, "E4WTEST");
                    if (ew) {
                        ew->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(ew);
                        kputs("[user] ELF loaded (pack); ext4 write probe spawned\r\n");
                    }
                }
                /* DDR-1219 §3.3: TRIM on /persist, two boots. Pack probes,
                 * sovereign so /persist routes (as the ext4w probe above). */
                if (probe_enabled("trim1") || probe_enabled("trim2")) {
                    const char *tn = probe_enabled("trim2") ? "trimtest2" : "trimtest1";
                    struct tcb *tt = probe_spawn(tn, "TRIMTEST");
                    if (tt) {
                        tt->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(tt);
                        kputs("[user] ELF loaded (pack); trim probe spawned\r\n");
                    }
                }
                if (probe_enabled("killwait")) {     /* DDR-1269 */
                    static const char sblob[] = "KILLWAIT\0S";
                    static const char dblob[] = "KILLWAIT\0D";
                    struct exec_args sa = { sblob, sizeof sblob, 2, 0 };
                    struct exec_args da = { dblob, sizeof dblob, 2, 0 };
                    struct tcb *kw[3] = { probe_spawn("killwait", "KILLWAIT"),
                                          probe_spawn_args("killwait", "KILLWAITS", &sa),
                                          probe_spawn_args("killwait", "KILLWAITD", &da) };
                    for (int i = 0; i < 3; i++)
                        if (kw[i]) {
                            kw[i]->is_sovereign = 1;  /* authority BEFORE the first run */
                            sched_unblock(kw[i]);
                        }
                }
                if (probe_enabled("longcall")) {     /* DDR-1267 */
                    struct tcb *lc = probe_spawn("longcall", "LONGCALL");
                    if (lc) {
                        lc->is_sovereign = 1;     /* DDR-1277: /ext4 routes; before the first run */
                        sched_unblock(lc);
                    }
                }
                if (probe_enabled("conwrite")) {     /* DDR-1265 */
                    struct tcb *cw = probe_spawn("conwrite", "CONWRITE");
                    if (cw)
                        sched_unblock(cw);
                }
                if (probe_enabled("piperace")) {     /* DDR-1255 */
                    struct tcb *pt = probe_spawn("pipetest", "PIPETEST");
                    if (pt)
                        sched_unblock(pt);
                }
                /* DDR-1228: private pages still shared after fork. */
                if (probe_enabled("cowpages")) {
                    struct tcb *cp = probe_spawn("cowpages", "COWPAGES");
                    if (cp) {
                        sched_unblock(cp);
                        kputs("[user] ELF loaded (pack); copy-on-write probe spawned\r\n");
                    }
                }
                /* DDR-1223: one context per disk. On the default root, and
                 * sovereign so /persist routes. */
                if (probe_enabled("dmount")) {
                    struct tcb *dp = probe_spawn("dmnttest", "DMNTTEST");
                    if (dp) {
                        dp->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(dp);
                        kputs("[user] ELF loaded (pack); double-mount probe spawned\r\n");
                    }
                }
                /* DDR-1221 §3: the durable audit log. Pack probes, sovereign
                 * (SYS_VERIFY_AUDIT is). Phase 1 runs with the periodic
                 * flusher off; phase 2 with it on. */
                if (probe_enabled("auditlog1") || probe_enabled("auditlog2")) {
                    struct tcb *al = probe_spawn(probe_enabled("auditlog2") ? "audittest2"
                                                                          : "audittest1",
                                                 "AUDITTEST");
                    if (al) {
                        al->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(al);
                        kputs("[user] ELF loaded (pack); audit log probe spawned\r\n");
                    }
                }
                /* DDR-1219 §8.3: snapshots on /persist, two boots. Pack
                 * probes, sovereign so /persist routes (as trim above). */
                if (probe_enabled("snap1") || probe_enabled("snap2")) {
                    const char *sn = probe_enabled("snap2") ? "snaptest2" : "snaptest1";
                    struct tcb *st = probe_spawn(sn, "SNAPTEST");
                    if (st) {
                        st->is_sovereign = 1;         /* authority BEFORE the first run */
                        sched_unblock(st);
                        kputs("[user] ELF loaded (pack); snapshot probe spawned\r\n");
                    }
                }
                if (probe_enabled("ftruncate")) {
                    struct tcb *tp = probe_spawn("ftrunctest", "FTRUNCTEST");   /* DDR-1215 A3 */
                    if (tp) {
                        tp->root_mnt = smnt;          /* SFS root before unblock */
                        smnt_pid[1] = tp->pid;        /* DDR-967 */
                        sched_unblock(tp);
                        kputs("[user] ELF loaded (pack); ftruncate probe spawned\r\n");
                    }
                }
                /* DDR-1182: fd access mode. SFS-rooted and opt-in for the same
                 * reasons as the ftruncate probe above: it creates files on the
                 * writable root, so the umount below must wait for it. */
                if (probe_enabled("accmode")) {
                    struct tcb *am = probe_spawn("accmodetest", "ACCMODETEST");
                    if (am) {
                        am->root_mnt = smnt;          /* SFS root before unblock */
                        smnt_pid[5] = am->pid;        /* DDR-967 */
                        sched_unblock(am);
                        kputs("[user] accmode probe spawned (SFS-rooted)\r\n");
                    } else {
                        kputs("[user] accmode probe FAILED to load\r\n");
                    }
                }
                /* DDR-962: SYS_RENAME on the SFS root. sfs_rename shipped in
                 * DDR-956 and has never been gated -- PRISM is FAT-rooted, so
                 * DDR-958's shell-driven smoke-rename proves fat32_rename only.
                 * Rooted at smnt for the same reason the ftruncate probe above
                 * is, and opt-in (DDR-804) for the same reason too: it creates
                 * files on the shared SFS root, so running it every boot would
                 * leave its droppings in every other gate's log. */
                if (probe_enabled("rename-sfs")) {
                    /* DDR-970: cast to uintptr_t first. These are two distinct
                     * linker symbols, so subtracting them as pointers is
                     * undefined (C11 6.5.6). 29 pre-existing sites in this file
                     * share the idiom and are left alone -- see DDR-970 §4 --
                     * but this PR should not add a 30th. */
                    struct tcb *rn = probe_spawn("renametest", "RENAMETEST");
                    if (rn) {
                        rn->root_mnt = smnt;          /* SFS root before unblock */
                        smnt_pid[2] = rn->pid;        /* DDR-967 */
                        sched_unblock(rn);
                        kputs("[user] ELF loaded (embedded); SFS rename probe spawned\r\n");
                    } else {
                        kputs("[user] SFS rename probe FAILED to load\r\n");
                    }
                }
                /* DDR-870 (items 44/45): RDTSC benchmark of the syscall and
                 * context-switch paths. Opt-in via DDR-804: it runs thousands
                 * of syscalls, which would perturb the timing-sensitive gates
                 * if it ran on every boot. */
                if (probe_enabled("bench")) {
                    struct tcb *bp = probe_spawn("benchtest", "BENCHTEST");
                    if (bp) {
                        sched_unblock(bp);
                        kputs("[user] ELF loaded (embedded); perf benchmark spawned\r\n");
                    }
                }
                /* PROC-D step 1: SET_TLS thread pointer + WRITEV gather-write.
                 * Prints "PRADYOS_TLS_OK WRITEV_OK" on success. */
                user_boot_from_sfs(cap, smnt, "TLSTEST.ELF", tlstest_elf, tlstest_elf_end, 0);
                /* PROC-D step 3: the first ring-3 C program, statically linked
                 * against musl; its crt/__libc_start_main set up TLS + stdio and
                 * printf flushes via SYS_WRITEV. Prints "PRADYOS_MUSL_OK ...". */
                user_boot_from_sfs(cap, smnt, "CMUSL.ELF", cmusl_elf, cmusl_elf_end, 0);
                /* 5d: two concurrent FPU users sharing XMM0. Each survives only
                 * if the context switch saves/restores FPU state (ADR-023 §D8).
                 * Both print "PRADYOS_FPU_OK"; either prints FAIL on clobber. */
                user_boot_from_sfs(cap, smnt, "FPUTST1.ELF", fputest_elf, fputest_elf_end, 0);
                user_boot_from_sfs(cap, smnt, "FPUTST2.ELF", fputest_elf, fputest_elf_end, 0);
                /* 5d: pradyos-init becomes PID 1 — orphans reparent to it and it
                 * reaps the tree forever. It forks a child that exits 42; init
                 * collects it and logs "init: reaped PID=N exit=42". */
                struct tcb *it = user_boot_from_sfs(cap, smnt, "INIT.ELF",
                                                    init_elf, init_elf_end, 0);
                if (it)
                    sched_set_init_pid(it->pid);
                /* 5e: launch the PRISM shell as init's child (execve-based
                 * respawn is deferred — ADR-024 §D5). It reads commands from the
                 * console; init reaps it on exit. */
                /* DDR-957: PRISM stays on the FAT default root. Rooting it at
                 * `smnt` was tried and reverted -- that volume is REFORMATTED at
                 * sfs_format(sbd) later in boot, and smoke-shell asserts on
                 * FAT-only fixtures (/HELLO.TXT, /BIG8K.TXT, /EXECTEST.ELF).
                 * See DDR-957 sec.9-10 before trying again. */
                struct tcb *pr = user_boot_from_sfs(cap, smnt, "PRISM.ELF",
                                                    prism_elf, prism_elf_end, 0);
                if (pr)
                    install_set_console_pid(pr->pid);   /* DDR-1143: SYS_INSTALL authority */
                if (pr && it)
                    pr->parent_pid = it->pid;

                /* L6: AETHER daemon as init's child, granted CAP_SOVEREIGN (it
                 * owns mode + approve authority). DDR-761: loaded BLOCKED here
                 * (hand-rolled elf_load, DDR-739 pattern) and rooted at the clean
                 * PERSISTENT SFS root + unblocked only AFTER the reformat+provision
                 * below, so it reads /etc/aether/config from the SFS volume. */
                struct tcb *dm = 0;
                {
                    uint64_t dlen = (uint64_t)((uintptr_t)aether_daemon_elf_end - (uintptr_t)aether_daemon_elf);
#if SAN_FUZZ
                    if (!probe_enabled("fuzzexec"))
#endif
                    if (elf_load((void *)(uintptr_t)aether_daemon_elf, dlen,
                                 "AETHERD", &dm) == ELF_OK && dm) {
                        dm->is_sovereign = 1;         /* authority before first run */
                        if (it) dm->parent_pid = it->pid;
                        g_aether_daemon_pid = dm->pid;
                    }
                }
                printd_start(cap, it);
                /* DDR-1258 P1, gate smoke-agent-family: for each part an agent that
                 * attacks and an observer (user/agentfam.c). init runs by now. */
                static const char fam_part[] = "123456e789";
                for (int i = 0; probe_enabled("agentfam") && fam_part[i]; i++) {
                    char blob[24] = { 'F', 0, fam_part[i], 0, 'a', 0 };
                    struct exec_args ea = { blob, 6, 3, 0 };
                    struct tcb *at = probe_spawn_args("agentfam", "AGENTFAM", &ea);
                    if (!at)
                        break;
                    unsigned n = 6, div = 1;
                    blob[4] = 'o';
                    while (at->pid / div >= 10) div *= 10;
                    for (; div; div /= 10) blob[n++] = (char)('0' + at->pid / div % 10);
                    blob[n++] = 0;
                    ea.blob_len = n; ea.argc = 4;
                    struct tcb *ot = probe_spawn_args("agentfam", "AGENTFAM", &ea);
                    at->is_agent = 1;                     /* authority BEFORE the first run */
                    struct task_budget b = { 0, 0, 0, 0 };
                    if (fam_part[i] == '2' || fam_part[i] == '9') b.max_ticks = 100;
                    if (fam_part[i] == '3') b.max_bytes = 5000;
                    aether_budget_arm(at, &b);
                    uint32_t opid = ot ? ot->pid : 0;     /* DDR-967 */
                    if (ot) {
                        ot->is_sovereign = 1;             /* SYS_KILL_AGENT, the audit log */
                        sched_unblock(ot);
                    }
                    sched_unblock(at);
                    uint64_t ddl = g_ticks + 4000;        /* at most 40 s each */
                    while (opid && sched_find_pid(opid) && g_ticks < ddl)
                        yield();
                }
                /* DDR-1258 P2, gate smoke-agent-files: an agent, a normal process,
                 * another agent (user/agentfile.c). */
                for (int i = 0; probe_enabled("agentfile") && i < 3; i++) {
                    char blob[5] = { 'F', 0, (char)('1' + i), 0, 0 };
                    struct exec_args ea = { blob, 4, 2, 0 };
                    struct tcb *at = probe_spawn_args("agentfile", "AGENTFILE", &ea);
                    if (!at)
                        break;
                    at->is_agent = i != 1;                /* authority BEFORE the first run */
                    uint32_t apid = at->pid;
                    sched_unblock(at);
                    uint64_t ddl = g_ticks + 2000;        /* at most 20 s each */
                    while (sched_find_pid(apid) && g_ticks < ddl)
                        yield();
                }
                /* DDR-806 settling measurement (stamp B). Its ABSENCE in a
                 * failing run is the confirmation: it means fs_test_thread never
                 * got here, so the proofs below could not have run — which is
                 * exactly what the missing OK/FAIL sentinels showed. */
                kputs("[boot-stamp] B proofs-begin t="); kputdec(g_ticks); kputs("\r\n");
                smpuser_proof();     /* ADR-031 cap-4: ring 3 runs on an AP */
                blkmq_proof();       /* DDR-BLK-1: concurrent in-flight requests */
                smp_blk_integrity(); /* DDR-759: concurrent-read DATA integrity (M1 audit) */
                rqstress_proof();    /* DDR-SMP-rq-1: thread storm over the rqs */
                /* DDR-895 (item 16 diagnostic): probe-gated, so no default boot
                 * changes. The trace is observation only — the pick is still
                 * FIFO in this build. */
                if (probe_enabled("schedtrace"))
                    sched_trace_dump();
                {
                    /* DDR-885 (item 37). Printed HERE because rqstress is the
                     * only workload that reliably produces steals: 24 threads in
                     * 3 waves across the per-CPU runqueues. Printed after it so
                     * the counts are non-zero and the gate can assert on them. */
                    uint64_t sl = 0, sr = 0;
                    sched_steal_counts(&sl, &sr);
                    kputs("[sched] steal local=");
                    kputdec(sl);
                    kputs(" remote=");
                    kputdec(sr);
                    kputs("\r\n");
                }
                /* DDR-714C3: assert a blk completion ran off the BSP. The old
                 * check-once was racy on slow TCG (the AP-routed completion hadn't
                 * necessarily landed by this boot point — recurring `-smp 4` flake,
                 * SESSION_HANDOFF audit finding). Root fix: poll with a bounded
                 * deadline while ISSUING blk0 reads — unit 0's MSI-X vector targets
                 * an AP, so each completion sets compl_ap. Deterministic: the loop
                 * forces the very event it waits for. */
                if (g_smp_have_aps) {
                    struct blk_device *b0 = blk_get(0);
                    uint64_t sbuf = pmm_alloc_page();
                    uint64_t dl = g_ticks + 200;             /* <= 2 s backstop */
                    while (!virtio_blk_completed_on_ap() && g_ticks < dl) {
                        if (b0 && sbuf)
                            b0->read(b0, 0, (void *)(uintptr_t)sbuf, 1);
                        else
                            yield();
                    }
                    if (sbuf)
                        pmm_free_page(sbuf);
                    kputs(virtio_blk_completed_on_ap()
                              ? "[blk] msix on AP OK\r\n"
                              : "[blk] msix on AP FAIL\r\n");
                }

                /* DDR-967: the block below REFORMATS the volume, and the three
                 * ring-3 probes above are rooted on it (->root_mnt = smnt) and
                 * runnable from their sched_unblock. Until now nothing waited
                 * for them, so whether a probe finished before this umount was
                 * pure scheduling luck — that is the FSRM "created file did not
                 * persist" race: create and write succeed, then the reopen finds
                 * a freshly formatted disk.
                 *
                 * Waited BY PID, not by TCB pointer. Polling ->state for
                 * THREAD_ZOMBIE is a use-after-free: sched_start_reaper() can
                 * free a zombie's TCB mid-poll. sched_find_pid() is documented
                 * "live thread by pid, or NULL", so it goes NULL once the thread
                 * is gone. (The main.c:611 crosswake precedent polls a TCB
                 * safely only because that thread blocks and never exits.)
                 *
                 * Bounded, and falls THROUGH on expiry to exactly today's
                 * behaviour: an intermittently-failing gate must not become a
                 * gate that wedges. A pid of 0 is a probe that was never
                 * spawned (probe_enabled) and is skipped. */
                {
                    uint64_t dl = g_ticks + 2000;   /* DDR-1216 P1.4: 20 s */
                    /* DDR-1016: bound derived from the array, not restated.
                     * Widening smnt_pid and leaving a literal 3 here would drop
                     * the new probe out of the wait silently -- the exact drift
                     * class DDR-1013 found in a probe constant. */
                    for (int i = 0; i < (int)(sizeof smnt_pid / sizeof smnt_pid[0]); i++)
                        while (smnt_pid[i] && sched_find_pid(smnt_pid[i]) && g_ticks < dl)
                            yield();
                    if (g_ticks >= dl)
                        kputs("[sfs] DDR-967 wait expired; umounting with a probe still live\r\n");
                }

                /* Slice 4g: journal abort/commit/crash-replay (destructive —
                 * reformats the disk, so release the VFS mount first). */
                vfs_unmount(smnt);
                int jr = sfs_selftest_journal(sbd);
                kputs("[sfs] journal ");
                /* DDR-1213 P2a: bits 8..128 are arms I8..I10c, P2c.1's
                 * 256 and 512 are I12 and I12b, P2c.3's 1024 is I12c, and
                 * DDR-1216 P2's 2048 is W3k;
                 * each prints its own line
                 * inside the self-test, so this line keeps 1|2|4. */
                kputs(jr >= 0 && (jr & 7) == 7 ? "abort/commit/replay OK\r\n" : "FAIL\r\n");

                /* Slice 4h: snapshot version isolation (destructive). */
                int sr = sfs_selftest_snapshot(sbd);
                kputs("[sfs] snapshot ");
                kputs(sr == 3 ? "version-isolation OK\r\n" : "FAIL\r\n");

                /* Slice 4i: inline LZ4 + metadata tags (destructive). */
                int lr = sfs_selftest_lz4(sbd);
                { kline k; kline_init(&k);           /* DDR-1055 */
                  kline_s(&k, "[sfs] lz4+tags ");
                  kline_s(&k, lr == 7 ? "compress/readback/tag OK\r\n" : "FAIL\r\n");
                  kline_emit(&k); }

                /* DDR-1217 P1: overflow extents (destructive); the X3, X4
                 * and X5 lines print inside the self-test. */
                int xr = sfs_selftest_xext(sbd);
                kputs("[sfs] xext ");
                kputs(xr == 15 ? "overflow extents OK\r\n" : "FAIL\r\n");

                /* DDR-1219 §3.8: a failed discard's run is never reused. */
                sfs_selftest_trimfail(sbd);

                /* DDR-1246: damaged tree nodes are refused (destructive). */
                sfs_selftest_badnode(sbd);

                /* DDR-1263: a full disk, and writes that fail (destructive). */
                sfs_selftest_full(sbd);

                /* DDR-1270: damaged counters (destructive). */
                sfs_selftest_counts(sbd);

                /* DDR-1222 A8: access checks whose reads fail (destructive). */
                sfs_selftest_access(sbd);

                /* DDR-760: persistent SFS root (SFS-as-root half 2/2). The
                 * destructive tests above left blk2 dirty + unmounted; reformat it
                 * CLEAN, remount, provision /etc/aether/config, and root a probe
                 * there (DDR-739 hand-rolled: load blocked, set root_mnt, unblock)
                 * — proving a process can durably root at a clean SFS volume. */
                if (sfs_format(sbd) == 0) {
                    int root_smnt = vfs_mount(g_scratch_blk);
                    if (root_smnt >= 0) {
                        /* DDR-761: the FULL AETHER boot policy (mode/task/slot +
                         * the CAP_NET allowlist row) now lives on the SFS root at
                         * /etc/aether/config — the daemon reads it from here. */
                        /* DDR-770: only KERNEL-provision the config when no host
                         * mkfs.sfs image already carries one (prov_mnt < 0). When a
                         * provisioned root is present the daemon roots there
                         * (below) and this write is skipped entirely. */
                        /* DDR-1085: this text is DUPLICATED at Makefile:2258
                         * (AETHER_CFG_TEXT, the host mkfs.sfs image DDR-770 roots
                         * at). Two copies of one boot policy: keep them in step or
                         * the two config gates disagree about what the policy IS.
                         * `task` is `verify-boot-chain` rather than the old `test`
                         * because `test` was byte-identical to agent_base.c's
                         * compiled-in fallback, so the whole config -> kernel ->
                         * agent wire was unobservable -- and, as measured, unbuilt. */
                        static const char CFGTEXT[] =
                            "mode=sovereign\ntask=verify-boot-chain\nslot=0\nnet=10.0.2.2:11434\n";
                        if (prov_mnt < 0) {
                            struct vfs_file cf;
                            if (vfs_create(cap, root_smnt, "/etc/aether/config", &cf) == 0)
                                vfs_write(cap, &cf, 0, (void *)CFGTEXT,
                                          (uint32_t)(sizeof CFGTEXT - 1));
                        }
                        struct tcb *sp = 0;
                        uint64_t splen = (uint64_t)((uintptr_t)sfsroottest_elf_end - (uintptr_t)sfsroottest_elf);
                        if (elf_load((void *)(uintptr_t)sfsroottest_elf, splen,
                                     "SFSROOT", &sp) == ELF_OK && sp) {
                            sp->root_mnt = root_smnt;   /* clean SFS root before unblock */
                            sched_unblock(sp);
                            kputs("[sfs] persistent root provisioned; SFS-rooted probe spawned\r\n");
                        }
                        /* DDR-764's BIGWRITE probe is spawned after the
                         * free-space GC check below (DDR-1217 §2.8). */

                        /* DDR-761/770: release the AETHER daemon into its root.
                         * If a host mkfs.sfs image provisioned /etc/aether/config
                         * (prov_mnt >= 0), root the daemon there — the config came
                         * from the build image, not the kernel. Otherwise root at
                         * the kernel-provisioned blk2 (DDR-761). */
                        if (dm) {
                            dm->root_mnt = (prov_mnt >= 0) ? prov_mnt : root_smnt;
                            shell_set_volume(dm->root_mnt);
                            sched_unblock(dm);
                            kputs(prov_mnt >= 0
                                  ? "[sfs] AETHER daemon rooted at provisioned mkfs image\r\n"
                                  : "[sfs] AETHER daemon rooted at SFS /etc/aether/config\r\n");
                        }

                        /* DDR-763: B+tree churn REGRESSION witness. 40 cycles of
                         * create+write(64K)+unlink on the SAME path drive the
                         * inode-entry B+tree well past its first leaf split
                         * (SFS_LEAF_MAX=14) — coverage that no prior gate had, which
                         * is why a write-budget exhaustion (below) was once
                         * mis-attributed to a "B+tree split bug" (it is not — the
                         * tree is sound). The 1 MiB per-thread FS write budget
                         * (vfs.c) is refreshed here so this exercises the B+TREE, not
                         * the budget — this is kernel self-test context, not a
                         * userspace consumer. */
                        /* DDR-1143 §10.2: cost of the SFS write barriers,
                         * measured in place rather than argued. Ticks across
                         * the churn + GC loops, and the barriers issued in
                         * them, so a before/after pair has a per-barrier
                         * denominator (NON-NEGOTIABLE 17). g_ticks is the
                         * 100 Hz timer, i.e. EMULATED time under TCG
                         * (DDR-1029): valid for comparing two builds on one
                         * host, not a hardware claim. */
                        g_bc_t0 = g_ticks;
                        g_bc_b0 = sfs_barrier_count();
                        {
                            uint64_t cbuf = pmm_alloc_pages(4);   /* 64 KiB */
                            int churn_ok = (cbuf != 0);
                            current_thread->fs_write_budget = ~0ull;   /* test the tree, not the budget */
                            if (cbuf) memset((void *)(uintptr_t)cbuf, 0x5A, 65536);
                            /* BUG-1-SFS (DDR-790 addendum): name WHICH call failed
                             * and at which iteration. The old code collapsed all
                             * three into churn_ok=0, discarding the one fact that
                             * decides whether the SFS allocator is implicated when
                             * the BSP later stops progressing. Failure path only —
                             * no hot-path volume, so it cannot evict gate markers
                             * from the log ring the way DDR-790's traces did. */
                            for (int i = 0; churn_ok && i < 40; i++) {
#if BSP_LIVENESS
                                /* DDR-777/DDR-791: BUG-1 BSP-liveness witness.
                                 *
                                 * The failing runs stop progressing somewhere at
                                 * or after this block, with the timer alive and
                                 * the APs up — but nothing distinguishes "the BSP
                                 * is wedged INSIDE a churn iteration" from "the
                                 * churn finished and the BSP wedged later". One
                                 * marker per iteration settles it: the last
                                 * printed index is where progress stopped.
                                 *
                                 * Opt-in because DDR-790 already proved that
                                 * per-iteration output evicts smoke-dmesg's marker
                                 * from the last-4 KiB log ring. Built only by
                                 * `make smoke-rqstress-liveness`, which restores a
                                 * clean image afterwards. */
                                kputs("[bsp] churn iter=");
                                kputdec((uint64_t)i);
                                kputs(" t=");
                                kputdec(g_ticks);
                                kputs("\r\n");
#endif
                                struct vfs_file cf2;
                                const char *which = 0;
                                /* DDR-884: keep the RETURN CODE. OPEN-10's one
                                 * captured failure is op=create iter=0 — the
                                 * FIRST create, which never reaches a B+tree leaf
                                 * split (SFS_LEAF_MAX=14), so the defect is not
                                 * churn. Which error it is decides the diagnosis:
                                 * -EEXIST means a leftover file or a concurrent
                                 * writer, -ENOSPC means the volume, an ADR-032
                                 * budget refusal means neither. Discarding it left
                                 * all three indistinguishable. */
                                long rc = vfs_create(cap, root_smnt, "/CHURN.TMP", &cf2);
                                if (rc != 0) {
                                    which = "create";
                                } else {
                                    rc = vfs_write(cap, &cf2, 0,
                                                   (void *)(uintptr_t)cbuf, 65536);
                                    if (rc != 65536) {
                                        which = "write";
                                    } else {
                                        rc = vfs_unlink(cap, root_smnt, "/CHURN.TMP");
                                        if (rc != 0)
                                            which = "unlink";
                                    }
                                }
                                if (which) {
                                    kputs("[sfs] churn FAIL op="); kputs(which);
                                    kputs(" iter="); kputdec((uint64_t)i);
                                    kputs(" rc=");
                                    if (rc < 0) { kputs("-"); kputdec((uint64_t)(-rc)); }
                                    else        { kputdec((uint64_t)rc); }
                                    /* DDR-964 §10: rc=-1 is vfs_create's -EPERM
                                     * branch, i.e. THIS handle did not authorize.
                                     * The handle itself says why, and the three
                                     * readings are disjoint: a large index or a
                                     * stale generation means the thread entered
                                     * before ->arg was written (the §5 race);
                                     * h=0 means cap_create returned CAP_NULL
                                     * (§8); a well-formed handle that is still
                                     * refused means neither, and needs its own
                                     * DDR. Failure path only — no hot-path
                                     * volume, so it cannot evict gate markers
                                     * from the log ring the way DDR-790 did. */
                                    kputs(" h="); kputdec((uint64_t)cap);
                                    kputs(" idx="); kputdec((uint64_t)(cap & 0xFFFFFFFFu));
                                    kputs(" gen="); kputdec((uint64_t)(cap >> 32));
                                    kputs(" tid="); kputdec((uint64_t)current_thread->tid);
                                    kputs("\r\n");
                                    churn_ok = 0;
                                }
                            }
                            if (cbuf) pmm_free_pages(cbuf, 4);
                            kputs(churn_ok ? "[sfs] btree churn OK\r\n"
                                           : "[sfs] btree churn FAIL\r\n");
                        }

                        /* DDR-762-v2: free-space GC — observe block REUSE directly
                         * (cheap, ~10 cycles) rather than exhausting the volume (a
                         * 300-cycle loop of incompressible 64K writes was correct but
                         * so slow on TCG it timed OTHER gates' boots out). Each
                         * unlink frees the file's 16-block extent + inode block; with
                         * the free-extent-run allocator the next 64K write reuses the
                         * 16-run (exact fit), so the superblock high-water
                         * (next_free_block) barely advances. WITHOUT reclamation it
                         * would climb ~17 blocks/cycle. We assert the delta over 10
                         * cycles is far below that no-reuse floor (170). Budget
                         * refreshed (DDR-763) so this tests reuse, not the 1 MiB
                         * write budget. INCOMPRESSIBLE fill so LZ4 can't shrink the
                         * extent (a memset would compress to ~1 block). */
                        {
                            uint64_t gbuf = pmm_alloc_pages(4);   /* 64 KiB */
                            int gc_ok = (gbuf != 0);
                            current_thread->fs_write_budget = ~0ull;
                            if (gbuf) {
                                uint8_t *g = (uint8_t *)(uintptr_t)gbuf;
                                uint32_t x = 0x9e3779b9u;
                                for (int k = 0; k < 65536; k++) {
                                    x ^= x << 13; x ^= x >> 17; x ^= x << 5;  /* xorshift */
                                    g[k] = (uint8_t)(x >> 24);
                                }
                            }
                            /* Warm up one cycle so a freed 16-run exists, then sample. */
                            /* DDR-1190 A3.18: writes wait in the page cache now, and
                             * a write unlinked before write-back never reaches the
                             * disk -- this test would then pass without exercising
                             * reclaim at all. vfs_fsync puts each 64K extent on the
                             * device before the unlink, as the test intends. */
                            struct vfs_file gf;
                            if (gc_ok &&
                                (vfs_create(cap, root_smnt, "/GC.TMP", &gf) != 0 ||
                                 vfs_write(cap, &gf, 0, (void *)(uintptr_t)gbuf, 65536) != 65536 ||
                                 vfs_fsync(&gf) != 0 ||
                                 vfs_unlink(cap, root_smnt, "/GC.TMP") != 0))
                                gc_ok = 0;
                            uint64_t nf0 = sfs_read_next_free(sbd);
                            for (int i = 0; gc_ok && i < 10; i++) {
                                if (vfs_create(cap, root_smnt, "/GC.TMP", &gf) != 0 ||
                                    vfs_write(cap, &gf, 0, (void *)(uintptr_t)gbuf, 65536) != 65536 ||
                                    vfs_fsync(&gf) != 0 ||
                                    vfs_unlink(cap, root_smnt, "/GC.TMP") != 0)
                                    gc_ok = 0;
                            }
                            uint64_t nf1 = sfs_read_next_free(sbd);
                            if (gbuf) pmm_free_pages(gbuf, 4);
                            uint64_t grew = (nf1 >= nf0) ? (nf1 - nf0) : ~0ull;
                            kputs("[sfs] free-space GC grew="); kputdec(grew);
                            kputs("\r\n");
                            /* Measured: reclaim ~92, no-reclaim ~262 (10 cycles).
                             * The 16-block data extent + inode are reused each cycle
                             * (exact-fit run), so growth is only leaked btree-CoW
                             * garbage. Threshold 170 discriminates with wide margin
                             * both ways (reclaim << 170 << no-reclaim). */
                            kputs((gc_ok && grew < 170)
                                      ? "[sfs] free-space GC OK\r\n"
                                      : "[sfs] free-space GC FAIL\r\n");
                            kputs("[sfs] barrier-cost ticks=");
                            kputdec(g_ticks - g_bc_t0);
                            kputs(" barriers=");
                            kputdec(sfs_barrier_count() - g_bc_b0);
                            kputs("\r\n");

                            /* DDR-889 (item 31): read the PERSISTED free list
                             * back off the DEVICE and require it to be there,
                             * well-formed, and non-empty.
                             *
                             * The obvious test — unmount, remount, watch reuse —
                             * was written first and DOES NOT DISCRIMINATE:
                             * vfs_mount() returns the cached mount, so the
                             * in-memory runs survive and the measurement is the
                             * same whether the on-disk list is loaded or not
                             * (grew=9 loaded vs grew=10 not loaded, measured).
                             * It passed for the wrong reason, so it was removed
                             * rather than tuned into looking decisive.
                             *
                             * This claim is smaller and true: the list reached
                             * the disk, carries its magic, and holds runs. */
                            /* DDR-890 (item 40): PRADYOS Drive. Mounted as a
                             * real VFS volume, so the SAME create/write/read/
                             * unlink/readdir path every disk filesystem uses is
                             * what exercises it — a workspace threaded through
                             * the syscall layer as a special case would prove
                             * nothing about the VFS contract.
                             *
                             * The REFUSAL arms are the point: this is memory an
                             * agent sizes, so both caps must reject rather than
                             * silently truncate. */
                            {
                                int pm = vfs_mount_virtual("pdrive");
                                if (pm < 0) {
                                    kputs("[pdrive] mount FAIL\n");
                                } else {
                                    struct vfs_file pf;
                                    static const char MSG[] = "pradyos drive workspace";
                                    char rb[32];
                                    int ok = 1;
                                    if (vfs_create(cap, pm, "/WORK.TXT", &pf) != 0) ok = 0;
                                    if (ok && vfs_write(cap, &pf, 0, (void *)MSG,
                                                        (uint32_t)(sizeof MSG - 1))
                                              != (int)(sizeof MSG - 1)) ok = 0;
                                    if (ok && vfs_read(cap, &pf, 0, rb,
                                                       (uint32_t)(sizeof MSG - 1))
                                              != (int)(sizeof MSG - 1)) ok = 0;
                                    if (ok && memcmp(rb, MSG, sizeof MSG - 1) != 0) ok = 0;

                                    uint32_t sz = 0;
                                    int listed = (vfs_readdir(cap, pm, "/", 0, dn, &sz) == 0);

                                    /* Capacity refusal: one write larger than the
                                     * whole volume must be REFUSED, not clipped. */
                                    uint64_t big = pmm_alloc_pages(4);
                                    int refused = 0;
                                    if (big) {
                                        refused = (vfs_write(cap, &pf, 2u*1024*1024,
                                                             (void *)(uintptr_t)big, 4096) < 0);
                                        pmm_free_pages(big, 4);
                                    }
                                    if (ok && vfs_unlink(cap, pm, "/WORK.TXT") != 0) ok = 0;
                                    int gone = (vfs_open(cap, pm, "/WORK.TXT", &pf) != 0);

                                    kputs("[pdrive] mounted id=");
                                    kputdec((uint64_t)pm);
                                    kputs(ok ? " rw OK" : " rw FAIL");
                                    kputs(listed ? " readdir OK" : " readdir FAIL");
                                    kputs(refused ? " overflow REFUSED" : " overflow ACCEPTED");
                                    kputs(gone ? " unlink OK" : " unlink FAIL");
                                    kputs("\n");
                                    kputs((ok && listed && refused && gone)
                                              ? "[pdrive] workspace OK\n"
                                              : "[pdrive] workspace FAIL\n");
                                    pdrive_limit_proof(cap, pm);
                                }
                            }

                            {
                                long fl = sfs_read_freelist_count(sbd);
                                kputs("[sfs] freelist ondisk runs=");
                                if (fl < 0) kputs("none");
                                else        kputdec((uint64_t)fl);
                                kputs("\n");
                                kputs(fl > 0 ? "[sfs] freelist persist OK\n"
                                             : "[sfs] freelist persist FAIL\n");
                            }
                        }
                        /* DDR-764: ring-3 large-write probe on the SFS root.
                         * DDR-1217 §2.8: spawned only now, after the GC check,
                         * which measures the volume's high-water mark and
                         * assumes no other writer; X1's 60 overflow inserts
                         * inside that window pushed it past its threshold. */
                        {
                            struct tcb *bw = 0;
                            uint64_t bwlen = (uint64_t)((uintptr_t)bigwritetest_elf_end - (uintptr_t)bigwritetest_elf);
                            if (elf_load((void *)(uintptr_t)bigwritetest_elf, bwlen,
                                         "BIGWRITE", &bw) == ELF_OK && bw) {
                                bw->root_mnt = root_smnt;
                                sched_unblock(bw);
                            }
                        }
                    }
                }
            } else {
                kputs("[sfs] mount failed\r\n");
            }
        } else {
            kputs("[sfs] format failed\r\n");
        }
    }

    /* ext4 read-only (slice 4j): read a host-written file from the ext4 disk.
     * DDR-739: reuses the single early ext4 mount (no second vfs_mount). */
    if (ext4_mnt >= 0) {
        int emnt = ext4_mnt;
        fs_list(cap, emnt, "/");                 /* DDR-1237: every name, before the read */
        struct vfs_file ef;
        if (vfs_open(cap, emnt, "/EXT4.TXT", &ef) == 0) {
            uint64_t buf = pmm_alloc_page();
            uint32_t want = (ef.size < 4095) ? (uint32_t)ef.size : 4095;
            int n = vfs_read(cap, &ef, 0, (void *)(uintptr_t)buf, want);
            ((char *)(uintptr_t)buf)[(n > 0) ? n : 0] = 0;
            kputs("[ext4] mounted ");
            kputs(vfs_fs_name(emnt));
            kputs("; /EXT4.TXT: \"");
            kputs((char *)(uintptr_t)buf);
            kputs("\"\r\n");
        } else {
            kputs("[ext4] open /EXT4.TXT failed\r\n");
        }
        if (probe_enabled("ext4h"))
            ext4_selftest_hostile(blk_get(3));   /* DDR-1268 */
    }
}

static void sched_demo(void) {
    uint64_t tsc_hz = calibrate_tsc_hz();
    vdso_time_init(tsc_hz);                   /* DDR-1188 K7: CLOCK_MONOTONIC on the TSC */
    kputs("NEXUS: TSC ~");
    kputdec(tsc_hz / 1000000);
    kputs(" MHz\r\n");

    sched_init();
#if LOCKDEP
    lockdep_init();                           /* DDR-1209 D3: no-op if already on */
#endif
    /* DDR-949: sched_create returns NULL on TCB/stack kmalloc failure. Unchecked,
     * bench_ctx_switch below would measure a context switch against a partner
     * that does not exist and report a bogus number as a real measurement. */
    if (!sched_create(bench_partner, 0, "bench"))
        kputs("[bench] FAILED to spawn partner — timing below is not valid\r\n");
    bench_ctx_switch(tsc_hz);
    bench_done = 1;                           /* let the bench thread retire */

    /* Create the demo threads with interrupts masked so each thread's capability
     * (->arg) is fully set before the timer can schedule it. */
    __asm__ volatile("cli");
    ipc_demo();
    ring_demo();
    bus_demo();
    /* DDR-949: same class as the bench spawn above — an unchecked NULL here
     * means the blk self-test silently never runs and its absence reads as
     * "no output", not as "failed to start". */
    acpi_os_start();                     /* DDR-1244 */
    if (!sched_create(blk_test_thread, 0, "blk"))
        kputs("[blk] FAILED to spawn blk_test_thread\r\n");
    sched_start_reaper();                     /* 5b-9: reclaim orphaned zombie procs */
    xhci_start();                             /* DDR-1235 V1: no USB device holds up the boot */
    /* DDR-964 §5: this is the OPEN-10 spawn. Created BLOCKED so ->arg holds the
     * capability before any CPU can enter fs_test_thread — the cli above masks
     * only the BSP's timer, and the boot log shows 796 cross-CPU steals. A
     * stolen-early thread entered with ->arg still holding the 0 passed to the
     * create (sched.c:882), so every vfs_create it made returned -EPERM (== -1)
     * from its first one: `[sfs] churn FAIL op=create iter=0 rc=-1`. Reproduced
     * on demand by reverting this line to sched_create (DDR-964 §10). */
    struct tcb *fst = sched_create_blocked(fs_test_thread, 0, "fs");
    if (!fst) {
        kputs("[fs] FAILED to spawn fs_test_thread\r\n");
    } else {
        cap_t fc = cap_create(fst->caps, RES_FILE, FS_RES_ID,
                              CAP_FS_READ | CAP_FS_WRITE |
                              CAP_FS_SFS_READ | CAP_FS_SFS_ADMIN);
        if (fc == CAP_NULL) {
            /* DDR-970: do NOT run it. "every FS op would be -EPERM" understates
             * the damage -- fs_test_thread's self-test block calls
             * sfs_format(sbd) directly on the block device, which is not
             * capability-gated, so a thread without its capability would still
             * reformat the disk while doing nothing useful. Destroy the
             * still-blocked TCB, matching the three sibling DDR-964 sites
             * (main.c:211, 273, 344). */
            kputs("[fs] FAILED to mint fs capability\r\n");
            sched_destroy(fst);
        } else {
            fst->arg = (void *)(uintptr_t)fc;
            sched_unblock(fst);
        }
    }
#if SAN_RACE
    { extern void race_start_test(void); race_start_test(); }
#endif
    __asm__ volatile("sti");
    kputs("NEXUS: scheduler + IPC + ring-3 + virtio-blk + VFS live\r\n");

    sched_idle_first();                    /* this context is now the idle thread (DDR-1261) */
}

/* Phase 5b slice 2: exercise the validated user-pointer copy path (ADR-022).
 * Builds a throwaway user address space with one RW and one read-only user page,
 * switches to it, and drives copyin/copyout/copyinstr. The two negative cases (a
 * wild pointer and a write to a read-only page) MUST return -EFAULT with the
 * kernel surviving — i.e. no #PF at CPL 0, no panic. Runs with interrupts masked
 * around the CR3 switch so a timer tick can't schedule on the throwaway AS. */
static void uaccess_selftest(void) {
    kputs("NEXUS: uaccess (copyin/copyout/copyinstr) tests\r\n");

    uint64_t save_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(save_cr3));

    uint64_t as = vmm_new_address_space();
    if (!as) { kputs("[uaccess] no address space\r\n"); return; }

    const uint64_t UVA_RW = VMM_USER_MIN;            /* a writable user page     */
    const uint64_t UVA_RO = VMM_USER_MIN + 0x1000;   /* a read-only user page    */
    void *frw = ptnode_alloc();
    void *fro = ptnode_alloc();
    if (!frw || !fro) {
        kputs("[uaccess] no frame\r\n");
        vmm_destroy_address_space(as);
        return;
    }

    const char *probe = "uaccess-probe";
    uint64_t plen = 0;
    while (probe[plen]) plen++;                       /* 13 chars, excl. NUL      */
    memcpy((void *)(uintptr_t)frw, probe, (size_t)plen + 1);  /* seed via identity view */

    vmm_map_in(as, UVA_RW, (uint64_t)(uintptr_t)frw, VMM_USER | VMM_RW | VMM_NX);
    vmm_map_in(as, UVA_RO, (uint64_t)(uintptr_t)fro, VMM_USER | VMM_NX);  /* no RW */

    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    __asm__ volatile("mov %0, %%cr3" :: "r"(as) : "memory");

    char kbuf[32];
    /* Test 1: copyin from a good user page. */
    ssize_t r1 = copyin(kbuf, (const void __user *)(uintptr_t)UVA_RW, (size_t)plen + 1);
    int t1 = (r1 == (ssize_t)(plen + 1)) && (memcmp(kbuf, probe, (size_t)plen + 1) == 0);

    /* Test 2: copyin from an unmapped user address -> EFAULT, kernel survives. */
    ssize_t r2 = copyin(kbuf, (const void __user *)(uintptr_t)0xdeadbeef000ull, 8);
    int t2 = (r2 == -EFAULT);

    /* Test 3: copyout to a read-only user page -> EFAULT (W^X upheld). */
    ssize_t r3 = copyout((void __user *)(uintptr_t)UVA_RO, probe, (size_t)plen + 1);
    int t3 = (r3 == -EFAULT);

    /* Test 4: copyinstr on a valid user string -> string + correct length. */
    char sbuf[32];
    size_t slen = 0;
    ssize_t r4 = copyinstr(sbuf, (const void __user *)(uintptr_t)UVA_RW, sizeof sbuf, &slen);
    int t4 = (r4 == (ssize_t)plen) && (slen == plen) && (memcmp(sbuf, probe, (size_t)plen) == 0);

    __asm__ volatile("mov %0, %%cr3" :: "r"(save_cr3) : "memory");
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");

    kputs(t1 ? "[uaccess] copyin good page OK\r\n"      : "[uaccess] copyin good page FAIL\r\n");
    kputs(t2 ? "[uaccess] copyin bad ptr EFAULT OK\r\n" : "[uaccess] copyin bad ptr FAIL\r\n");
    kputs(t3 ? "[uaccess] copyout RO page EFAULT OK\r\n": "[uaccess] copyout RO page FAIL\r\n");
    kputs(t4 ? "[uaccess] copyinstr OK\r\n"             : "[uaccess] copyinstr FAIL\r\n");

    vmm_destroy_address_space(as);   /* frees the AS + both data frames (leaf pages) */
}


/* DDR-1040: SMEP. Two claims, and they are NOT the same claim:
 *   1. the bit is set      -> printed as PRADYOS_SMEP cpuid= cr4=
 *   2. the CPU ENFORCES it -> proved by fetching an instruction from a user
 *                             page at ring 0
 * A gate asserting only (1) would be decoration. Making (2) observable needs
 * the expected-fault latch (kernel/fault_expect.h), because a ring-0 #PF is
 * otherwise fatal here.
 *
 * WHY jmp AND NOT call. The SMEP violation is the INSTRUCTION FETCH at the
 * target, so the faulting RIP is UVA_X itself, not the transfer instruction —
 * a `call` would already have pushed its return address before faulting, and
 * resuming past it would leave RSP 8 bytes low. `jmp` pushes nothing, so both
 * outcomes leave the stack identical:
 *   SMEP on  -> fault at UVA_X, latch resumes at smep_call_hi (a `ret`)
 *   SMEP off -> the user page's own 0xC3 executes and returns
 * and both land back in this function through the same `ret`.
 *
 * The transfer lives in its own asm block rather than inline-with-labels so the
 * armed window is exact and no compiler scheduling decision can move the
 * instruction out from between two C labels.
 *
 * Runs beside uaccess_selftest, well before smp_start_aps(), so exactly one CPU
 * exists — the latch's precondition, which it refuses to arm without. */
__asm__(".pushsection .text\n"
        ".globl smep_probe_jmp\n"
        ".type  smep_probe_jmp,@function\n"
        "smep_probe_jmp:\n"
        "  jmp *%rdi\n"                 /* SysV: first arg in RDI            */
        ".globl smep_call_hi\n"
        "smep_call_hi:\n"
        "  ret\n"                       /* the latch's resume point          */
        ".size  smep_probe_jmp,.-smep_probe_jmp\n"
        ".popsection\n");
void smep_probe_jmp(uint64_t target);
extern char smep_call_hi[];

static void smep_selftest(void) {
    unsigned rep = cpu_enable_smep();
    kputs("PRADYOS_SMEP cpuid=");
    kputdec(rep & 1u);
    kputs(" cr4=");
    kputdec((rep >> 1) & 1u);
    kputs("\r\n");

    /* DDR-1041: SMAP, enabled HERE and not earlier. Everything before this
     * point in the boot runs without it, deliberately — the enumeration
     * experiment (DDR-1041 §3) needs the syscall path and the ring-3 probes to
     * run WITH it, and those all come later; turning it on any earlier only
     * widens the window without widening the coverage. */
    /* DDR-1044: CR4.MCE + the MCA banks. Without this a machine check does not
     * raise #MC at all — it triple-faults, and the log stops mid-line with no
     * banner and no registers (measured, DDR-1044 §2). */
    unsigned mcerep = cpu_enable_mce();
    kputs("PRADYOS_MCE cpuid=");
    kputdec(mcerep & 1u);
    kputs(" cr4=");
    kputdec((mcerep >> 1) & 1u);
    kputs(" banks=");
    kputdec((mcerep >> 8) & 0xFFu);
    kputs("\r\n");

    unsigned smaprep = cpu_enable_smap();
    kputs("PRADYOS_SMAP cpuid=");
    kputdec(smaprep & 1u);
    kputs(" cr4=");
    kputdec((smaprep >> 1) & 1u);
    kputs("\r\n");

    uint64_t save_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(save_cr3));

    uint64_t as = vmm_new_address_space();
    if (!as) { kputs("PRADYOS_SMEP_SKIP no-as\r\n"); return; }
    void *fx = ptnode_alloc();
    if (!fx) { kputs("PRADYOS_SMEP_SKIP no-frame\r\n"); vmm_destroy_address_space(as); return; }

    /* 0xC3 = ret, seeded through the IDENTITY view, whose translation has U=0 —
     * which is why seeding it is not itself an SMAP question (DDR-1040 §8). */
    *(volatile unsigned char *)fx = 0xC3;

    const uint64_t UVA_X = VMM_USER_MIN + 0x2000;
    /* The one line that differs from every other mapping in this tree:
     * VMM_USER and NOT VMM_NX, i.e. present + user + executable. M2 drops the
     * VMM_USER, and arm B must then fail — that is what proves the arm measures
     * user-ness rather than "some fault happened". */
    vmm_map_in(as, UVA_X, (uint64_t)(uintptr_t)fx, VMM_USER);

    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    __asm__ volatile("mov %0, %%cr3" :: "r"(as) : "memory");

    uint32_t vec = 0, err = 0;
    int fired = 0;
    /* Window = the single byte we are about to fetch. Tighter than a code range
     * and exactly the event under test: a ring-0 fault anywhere else still
     * panics, which is the whole point of having a window. */
    int armed = fault_expect_arm(UVA_X, UVA_X + 1,
                                 (uint64_t)(uintptr_t)smep_call_hi);
    if (armed) {
        smep_probe_jmp(UVA_X);
        fired = fault_expect_taken(&vec, &err);
    }

    __asm__ volatile("mov %0, %%cr3" :: "r"(save_cr3) : "memory");
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");

    if (!armed) {
        kputs("PRADYOS_SMEP_SKIP not-armed\r\n");
    } else if (fired) {
        kputs("PRADYOS_SMEP_ENFORCED vec=");
        kputdec(vec);
        kputs(" err=");
        kputhex(err);           /* kputhex emits its own 0x (INV.9) */
        kputs("\r\n");
    } else {
        /* The user page's `ret` RAN. Either SMEP is absent (the default CPU
         * model), or the bit was never set (M1), or the page was not user (M2).
         * All three are real outcomes and arm A separates the first from the
         * other two. */
        kputs("PRADYOS_SMEP_EXECUTED\r\n");
    }
    /* Printed AFTER the fault. "Enforced" and "died at exactly that instruction"
     * produce the same lines above; only a witness printed afterwards separates
     * them, and this is it. */
    kputs("PRADYOS_SMEP_ALIVE\r\n");

    vmm_destroy_address_space(as);
}

/* DDR-1041: SMAP enforcement + the shielded path, in one probe.
 *
 * Unlike SMEP the violation here is a DATA access, so the faulting RIP IS the
 * load instruction — which is why this helper exports labels around the load
 * itself, where smep_probe_jmp had to window the TARGET instead. On resume EAX
 * is undefined and that is fine: the probe cares whether it faulted, not what
 * it read. Arm 2 is the one that reads a value, and it takes the shielded path.
 */
__asm__(".pushsection .text\n"
        ".globl smap_probe_read\n"
        ".type  smap_probe_read,@function\n"
        "smap_probe_read:\n"
        "  movzbl (%rdi), %eax\n"
        ".globl smap_read_hi\n"
        "smap_read_hi:\n"
        "  ret\n"
        ".size  smap_probe_read,.-smap_probe_read\n"
        ".popsection\n");
unsigned smap_probe_read(uint64_t uaddr);
extern char smap_probe_read_sym[] __asm__("smap_probe_read");
extern char smap_read_hi[];

static void smap_selftest(void) {
    uint64_t save_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(save_cr3));

    uint64_t as = vmm_new_address_space();
    if (!as) { kputs("PRADYOS_SMAP_SKIP no-as\r\n"); return; }
    void *fd = ptnode_alloc();
    if (!fd) { kputs("PRADYOS_SMAP_SKIP no-frame\r\n"); vmm_destroy_address_space(as); return; }

    *(volatile unsigned char *)fd = 0x5A;          /* seeded via the identity view (U=0) */

    const uint64_t UVA_D = VMM_USER_MIN + 0x3000;
    vmm_map_in(as, UVA_D, (uint64_t)(uintptr_t)fd, VMM_USER | VMM_RW | VMM_NX);

    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    __asm__ volatile("mov %0, %%cr3" :: "r"(as) : "memory");

    /* ARM 1 — UNSHIELDED. No stac, so with SMAP on the CPU must refuse. */
    uint32_t vec = 0, err = 0;
    int fired = 0;
    int armed = fault_expect_arm((uint64_t)(uintptr_t)smap_probe_read_sym,
                                 (uint64_t)(uintptr_t)smap_read_hi,
                                 (uint64_t)(uintptr_t)smap_read_hi);
    if (armed) {
        (void)smap_probe_read(UVA_D);
        fired = fault_expect_taken(&vec, &err);
    }

    /* ARM 2 — SHIELDED, the path copyin/copyout actually take. If stac were a
     * no-op this read would fault with no latch armed, i.e. panic — so this arm
     * cannot silently pass. It is what proves the shield WORKS, as distinct
     * from proving the hardware refuses. */
    uaccess_begin();
    unsigned got = *(const volatile unsigned char *)(uintptr_t)UVA_D;
    uaccess_end();

    __asm__ volatile("mov %0, %%cr3" :: "r"(save_cr3) : "memory");
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");

    if (!armed) {
        kputs("PRADYOS_SMAP_SKIP not-armed\r\n");
    } else if (fired) {
        kputs("PRADYOS_SMAP_ENFORCED vec=");
        kputdec(vec);
        kputs(" err=");
        kputhex(err);              /* kputhex emits its own 0x (INV.9) */
        kputs("\r\n");
    } else {
        kputs("PRADYOS_SMAP_READ_ALLOWED\r\n");
    }
    kputs(got == 0x5A ? "PRADYOS_SMAP_SHIELDED_OK\r\n"
                      : "PRADYOS_SMAP_SHIELDED_BAD\r\n");
    kputs("PRADYOS_SMAP_ALIVE\r\n");

    vmm_destroy_address_space(as);
}

/* DDR-1126: CR0.WP ENFORCEMENT proof — the discriminating arm.
 *
 * DDR-1125 §6 checked the two obvious arms for vacuity BEFORE writing this one,
 * and both fail:
 *
 *   "assert the kernel boots with WP set" is VACUOUS — it boots either way, and
 *   DDR-1125 §5 measured exactly that on the mutant.
 *
 *   "assert CR0 bit 16 reads 1" is WEAK — it proves the bit is SET, not that it
 *   is ENFORCED, and under TCG enforcement is a property of the emulator. That
 *   is DDR-1046 §2.1's own correction restated: "nothing crashed" cannot
 *   distinguish "the alias is read-only" from "the write-protect never applied".
 *
 * So the arm is that the write must now FAULT. A ring-0 store to a page
 * vmm_protect_kernel() stamped `e &= ~VMM_RW` has to raise #PF and be consumed
 * by DDR-1040's latch, with the kernel surviving to print it.
 *
 * THE PRE-FIX TREE IS THE CONTROL and no synthetic defect is needed: without
 * CR0.WP the same store SUCCEEDS, the latch never fires, and this prints
 * PRADYOS_WP_WRITE_ALLOWED — which is what DDR-1125 §1 measured on the shipped
 * kernel before the fix (`ro_write=survived`). That string is a FORBIDDEN
 * sentinel on smoke-wxkernel, so the gate fails on the unfixed tree.
 *
 * THE ADDRESS IS __text_end AND THAT IS CHECKED, NOT ASSUMED. vmm_protect_kernel
 * clears RW for va < text_end (.text) and again for va < rodata_end (.rodata),
 * and KEEPS RW past rodata_end. So this byte is only in an RW-clear page while
 * .rodata is non-empty — measured at __text_end=0xffffffff80055000 against
 * __rodata_end=0xffffffff80142000, ~970 KiB apart (DDR-1125 §2). Were .rodata
 * ever empty the store would land in the RW-KEEPING branch and succeed for a
 * trivial reason, so the arm would go quiet rather than loud; the byte is
 * printed for that reason.
 *
 * MEMORY IS BIT-IDENTICAL EITHER WAY: the byte written is the byte just read.
 * With WP set nothing is written at all; without it, the same value goes back.
 *
 * The labels bracket the STORE, exactly as smap_probe_read brackets its load —
 * the faulting RIP is the store itself, so a window around the call would never
 * match.
 */
__asm__(".pushsection .text\n"
        ".globl wp_probe_write\n"
        ".type  wp_probe_write,@function\n"
        "wp_probe_write:\n"
        "  movb %sil, (%rdi)\n"
        ".globl wp_write_hi\n"
        "wp_write_hi:\n"
        "  ret\n"
        ".size  wp_probe_write,.-wp_probe_write\n"
        ".popsection\n");
void wp_probe_write(uint64_t kaddr, unsigned byte);
extern char wp_probe_write_sym[] __asm__("wp_probe_write");
extern char wp_write_hi[];

static void wp_selftest(void) {
    extern char __text_end[];
    volatile unsigned char *p = (volatile unsigned char *)(uintptr_t)__text_end;
    unsigned before = *p;                     /* read first: we write back the same value */

    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));

    /* fault_expect_arm() REFUSES with IF set or an AP online (DDR-1040), so mask
     * here and restore after — the same shape smap_selftest uses. This runs
     * beside the other boot self-tests, well before smp_start_aps() at :4103. */
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");

    uint32_t vec = 0, err = 0;
    int fired = 0;
    int armed = fault_expect_arm((uint64_t)(uintptr_t)wp_probe_write_sym,
                                 (uint64_t)(uintptr_t)wp_write_hi,
                                 (uint64_t)(uintptr_t)wp_write_hi);
    if (armed) {
        wp_probe_write((uint64_t)(uintptr_t)__text_end, before);
        fired = fault_expect_taken(&vec, &err);   /* also DISARMS — never leave it armed */
    }

    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");

    unsigned after = *p;

    /* One kline emit, not a run of kputs: this is a composite line and another
     * CPU's print could splice it (DDR-1055). */
    kline k; kline_init(&k);
    kline_s(&k, "PRADYOS_WP cr0=");
    kline_x(&k, cr0);
    kline_s(&k, " wp=");
    kline_d(&k, (cr0 >> 16) & 1u);
    kline_s(&k, " byte=");
    kline_x(&k, before);
    kline_s(&k, after == before ? " intact=1\r\n" : " intact=0\r\n");
    kline_emit(&k);

    if (!armed) {
        kputs("PRADYOS_WP_SKIP not-armed\r\n");
    } else if (fired) {
        kline k2; kline_init(&k2);
        kline_s(&k2, "PRADYOS_WP_ENFORCED vec=");
        kline_d(&k2, vec);
        kline_s(&k2, " err=");
        kline_x(&k2, err);            /* kline_x emits its own 0x (INV.9) */
        kline_s(&k2, "\r\n");
        kline_emit(&k2);
    } else {
        /* The pre-fix behaviour: the store completed, so WP is not enforcing.
         * NOT a forbidden sentinel, and DDR-1126 sec.3 records why one was added
         * and then removed -- these three branches are mutually exclusive by
         * construction, and boot_test.sh checks REQUIRED patterns before
         * forbidden ones, so a forbidden entry here could never fire
         * independently of the missing PRADYOS_WP_ENFORCED. It would have read
         * as a second net while catching nothing. */
        kputs("PRADYOS_WP_WRITE_ALLOWED\r\n");
    }
}

static void vmm_test(void) {
    const uint64_t va = 0xFFFF800000000000ull;   /* unused PML4 slot (256) */
    uint64_t pg = pmm_alloc_page();
    if (!pg) {
        kputs("NEXUS: vmm test — no frame\r\n");
        return;
    }
    uint64_t before = kheap_outstanding();
    if (vmm_map(va, pg, VMM_RW) != 0) {
        kputs("NEXUS: vmm_map FAILED\r\n");
        pmm_free_page(pg);
        return;
    }
    volatile uint64_t *p = (volatile uint64_t *)va;
    p[0] = 0xCAFEBABEDEADBEEFull;
    uint64_t rb = p[0];

    kputs("NEXUS: vmm_map va=");
    kputhex(va);
    kputs(" pa=");
    kputhex(pg);
    kputs(" readback=");
    kputhex(rb);
    kputs(rb == 0xCAFEBABEDEADBEEFull ? "  (OK)\r\n" : "  (FAIL)\r\n");

    vmm_unmap(va);
    tlb_shoot(0, va, 1);                 /* DDR-1177: kernel half -> all CPUs */
    pmm_free_page(pg);
    uint64_t after = kheap_outstanding();
    kputs("NEXUS: vmm unmap reclaim — outstanding ");
    kputhex(before);
    kputs(" -> ");
    kputhex(after);
    kputs(after == before ? "  (clean)\r\n" : "  (LEAK!)\r\n");
}

static void kheap_stress(void) {
    kheap_init();
    uint64_t base = kheap_outstanding();

    /* Mixed-size churn: some land in slab caches, some are whole-page large. */
    void *p[64];
    for (int i = 0; i < 64; i++) {
        size_t sz = (size_t)(((unsigned)i * 37u + 8u) & 0xFFFu) + 1u;  /* 1..4096 */
        p[i] = kmalloc(sz);
        if (p[i]) {
            ((volatile unsigned char *)p[i])[0] = (unsigned char)i;
            ((volatile unsigned char *)p[i])[sz - 1] = (unsigned char)~i;
        }
    }
    for (int i = 0; i < 64; i++)
        kfree(p[i]);

    /* Dedicated object pools. */
    void *a = pcb_alloc(), *b = cap_alloc(), *c = ipc_alloc(), *d = ptnode_alloc();
    pcb_free(a); cap_free(b); ipc_free(c); ptnode_free(d);

    uint64_t after = kheap_outstanding();
    kputs("NEXUS: kheap stress — outstanding base=");
    kputhex(base);
    kputs(" after=");
    kputhex(after);
    kputs(after == base ? "  (no leak)\r\n" : "  (LEAK!)\r\n");
}

static void pmm_selftest(const struct boot_info *bi) {
    pmm_init(bi);
    kputs("NEXUS: PMM (buddy) free frames=");
    kputhex(pmm_free_page_count());
    kputs("\r\n");

    uint64_t start = pmm_free_page_count();
    uint64_t a = pmm_alloc_page();        /* order 0 */
    uint64_t b = pmm_alloc_pages(3);      /* order 3 = 8 frames */
    kputs("  alloc 1 frame -> ");
    kputhex(a);
    kputs("\r\n  alloc 8 frames -> ");
    kputhex(b);
    kputs("\r\n  free frames after alloc=");
    kputhex(pmm_free_page_count());
    kputs("\r\n");

    pmm_free_pages(b, 3);
    pmm_free_page(a);
    uint64_t end = pmm_free_page_count();
    kputs("  free frames after release=");
    kputhex(end);
    kputs(end == start ? "  (balanced)\r\n" : "  (LEAK!)\r\n");
}

static void print_boot_info(const struct boot_info *bi) {
    if (bi->magic != BOOT_INFO_MAGIC) {
        kputs("NEXUS: WARNING bad boot_info magic=");
        kputhex(bi->magic);
        kputs("\r\n");
        return;
    }
    kputs("NEXUS: boot_info OK  vendor=");
    kputs(bi->cpu_vendor);
    kputs("  long_mode=");
    kputhex(bi->long_mode);
    kputs("\r\n");
    { kline k; kline_init(&k);                       /* DDR-1055 */
      kline_s(&k, "NEXUS: E820 map, entries=");
      kline_x(&k, bi->e820_count);
      kline_s(&k, "\r\n"); kline_emit(&k); }
    for (uint32_t i = 0; i < bi->e820_count; i++) {
        kputs("  base=");
        kputhex(bi->e820[i].base);
        kputs(" len=");
        kputhex(bi->e820[i].len);
        kputs(" type=");
        kputhex(bi->e820[i].type);
        kputs("\r\n");
    }
}

/* IMP-D self-test: build a one-page user AS, COW-fork it, fault the child's
 * copy, and prove the parent's page is untouched (true copy-on-write isolation).
 * Exercises vmm_fork_address_space_cow + vmm_cow_fault + the PMM refcount path
 * directly (the real ring-3 #PF path is covered by smoke-sysfork/syswait). */
static void cow_selftest(void) {
    uint64_t parent = vmm_new_address_space();
    if (!parent) { kputs("[vmm] COW fork FAIL (no AS)\r\n"); return; }
    void *pf = ptnode_alloc();
    if (!pf) { vmm_destroy_address_space(parent); kputs("[vmm] COW fork FAIL (no frame)\r\n"); return; }

    uint64_t va = 0x8000000000ull;                  /* user range (PML4 slot 1) */
    *(volatile uint64_t *)pf = 0xAAAAAAAAAAAAAAAAull;
    vmm_map_in(parent, va, (uint64_t)(uintptr_t)pf, VMM_USER | VMM_RW | VMM_NX);

    uint64_t child = vmm_fork_address_space_cow(parent);
    int ok = 0;
    if (child) {
        int rc = vmm_cow_fault(child, va);          /* simulate the child writing */
        uint64_t cphys = vmm_resolve(child, va);
        uint64_t pphys = vmm_resolve(parent, va);
        if (rc == 0 && cphys && cphys != pphys) {
            *(volatile uint64_t *)(uintptr_t)cphys = 0xBBBBBBBBBBBBBBBBull;
            ok = (*(volatile uint64_t *)(uintptr_t)pphys == 0xAAAAAAAAAAAAAAAAull) &&
                 (*(volatile uint64_t *)(uintptr_t)cphys == 0xBBBBBBBBBBBBBBBBull);
        }
        vmm_destroy_address_space(child);
    }
    vmm_destroy_address_space(parent);
    kputs(ok ? "[vmm] COW fork copy-on-write OK\r\n" : "[vmm] COW fork FAIL\r\n");
}

/* DDR-1065: ptnode_in_use underflows on every COW fork — the DDR-1003 §5.1 gate.
 *
 * ptnode_alloc increments ONCE per frame; on a COW fork pmm_incref raises the
 * refcount without a second increment (correct — no new frame); but at teardown
 * free_subtree ptnode_free's the leaf page from BOTH address spaces, and
 * ptnode_free decrements UNCONDITIONALLY while pmm_free_pages only releases the
 * frame on the last reference. One ++, two --, one release.
 *
 * THE CHILD MUST NOT WRITE, and that is the whole design (DDR-1003 §5.1): the
 * ordinary leak shape (fork, child writes, both exit) is BALANCED and would
 * PASS, so a gate built the obvious way tests nothing here. This differs from
 * cow_selftest() above by exactly one thing — no vmm_cow_fault — which is the
 * difference between the balanced case and the defective one.
 *
 * Uses the REAL fork path (vmm_fork_address_space_cow), not a reconstruction:
 * DDR-1014's rule is that a proof which paraphrases the kernel tests the
 * paraphrase. Deterministic and kernel-side — no ring-3, no reap poll, no
 * timing — so this is not an intermittent gate and its stated N is 1. */
/* DDR-1076: memset correctness across BOTH dispatch paths.
 *
 * Runs beside the other boot self-tests, BEFORE smp_start_aps(), so it is
 * single-CPU and the flag it borrows below cannot be observed by another CPU.
 *
 * WHY A NON-ZERO FILL IS THE ARM THAT MATTERS. `rep stosq` moves eight bytes
 * per iteration out of RAX, so memset's byte must be broadcast into all eight
 * lanes. A broken broadcast is CORRECT FOR EVERY ZERO FILL and wrong only for
 * a non-zero one -- and this tree has 72 memset call sites (73 grep hits, one
 * being string.c's own definition) with exactly THREE non-zero fills (kheap.c:174's POISON_FREE, main.c:1349's 0xB6,
 * main.c:2911's 0x5A), none of whose bytes any gate verifies: POISON_FREE is
 * written and NEVER READ, and the other two are FS write buffers checked only
 * by return code. Such a defect would be invisible to all 177 gates and to
 * the kheap debug machinery whose poison it corrupts. 0xA7 below stands in
 * that gap, chosen distinct from all three shipped fills so a stray match in
 * a log cannot be confused with one of them.
 *
 * WHY BOTH PASSES FORCE THE FLAG. `rep stosb` consumes AL only and is
 * therefore IMMUNE to a broadcast bug, so a test that ran only the path this
 * CPU happens to pick would, on the ERMS-advertising CI model, exercise the
 * one path that cannot fail. Both values are therefore set explicitly --
 * pass 0 = ERMS (`rep stosb`), pass 1 = fallback (`rep stosq` + tail) -- so
 * coverage does not depend on the CPU model AND does not depend on this
 * running after fast_memcpy_init() (it does not: the selftests are at the
 * :375x block and that init is at :381x, so the flag is still 0 here).
 *
 * FORCING ERMS ON IS SAFE, and DDR-1076 sec.1 is why: `rep stosb` is a base
 * x86_64 string instruction. ERMS advertises that the microcode is FAST, not
 * that the instruction exists -- so the forced-on pass is correct on a
 * pre-ERMS CPU, merely slower. That is the same fact which makes the shipped
 * dispatch default a speed property rather than a correctness one, and it is
 * what DDR-1075 sec.4.4 got wrong.
 *
 * Deliberately not a debug knob: an opt-in instrument is guaranteed OFF where
 * it matters (DDR-1010/DDR-1043).
 *
 * THE PREPARATION MUST NOT USE THE FUNCTION UNDER TEST: the background is
 * laid down with an explicit byte loop, because a broken memset would
 * otherwise corrupt the very baseline the check is measured against. */
extern uint64_t fast_memcpy_have_erms;          /* DDR-871's probe, shared */
static uint8_t g_ms_buf[4098];                  /* guard | 4096 region | guard */

static void memset_selftest(void) {
    static const uint32_t ns[]    = { 0, 1, 7, 8, 9, 4095, 4096 };
    static const uint8_t  fills[] = { 0x00, 0xA7 };
    const uint8_t BG = 0x3C;                    /* background; distinct from both fills */

    unsigned cases = 0;
    int bad = 0;
    uint32_t bad_n = 0, bad_off = 0;
    unsigned bad_got = 0, bad_want = 0, bad_pass = 0;

    for (unsigned pass = 0; pass < 2 && !bad; pass++) {
        uint64_t saved = fast_memcpy_have_erms;
        /* pass 0 -> REP STOSB, pass 1 -> REP STOSQ + tail. Both forced, so
         * neither the CPU model nor the init order decides the coverage. */
        fast_memcpy_have_erms = (pass == 0) ? 1u : 0u;

        for (unsigned i = 0; i < sizeof ns / sizeof ns[0] && !bad; i++) {
            for (unsigned f = 0; f < sizeof fills / sizeof fills[0] && !bad; f++) {
                uint32_t n = ns[i];
                uint8_t  c = fills[f];

                for (uint32_t k = 0; k < sizeof g_ms_buf; k++)  /* NOT memset -- see header */
                    g_ms_buf[k] = BG;

                memset(&g_ms_buf[1], (int)c, (size_t)n);
                cases++;

                for (uint32_t k = 0; k < sizeof g_ms_buf && !bad; k++) {
                    /* Inside the region: the fill. Everywhere else -- both
                     * guards AND the bytes past n -- the background, so an
                     * over-run, an under-run and an n=0 clobber are all
                     * caught, not just a wrong value. */
                    uint8_t want = (k >= 1 && k < 1 + n) ? c : BG;
                    if (g_ms_buf[k] != want) {
                        bad = 1;
                        bad_pass = pass; bad_n = n; bad_off = k;
                        bad_got = g_ms_buf[k]; bad_want = want;
                    }
                }
            }
        }
        fast_memcpy_have_erms = saved;          /* restored on the failing path too */
    }

    /* One kline, not a run of kputs: a composite sentinel assembled from
     * several unlocked calls can be spliced by another printer mid-line
     * (DDR-1055), and this is the line a failure would be read from. */
    kline k; kline_init(&k);
    if (bad) {
        kline_s(&k, "PRADYOS_MEMSET_FAIL pass="); kline_d(&k, bad_pass);
        kline_s(&k, " n=");    kline_d(&k, bad_n);
        kline_s(&k, " off=");  kline_d(&k, bad_off);
        kline_s(&k, " got=");  kline_d(&k, bad_got);
        kline_s(&k, " want="); kline_d(&k, bad_want);
    } else {
        /* cases is REPORTED by the probe, never a literal in the gate, so an
         * edit that silently drops arms cannot leave the gate green (DDR-1054). */
        kline_s(&k, "PRADYOS_MEMSET_OK cases="); kline_d(&k, cases);
    }
    kline_s(&k, "\r\n"); kline_emit(&k);
}

static void sharedpte_selftest(void) {
    uint64_t before = kheap_outstanding();

    uint64_t parent = vmm_new_address_space();
    if (!parent) { kputs("[vmm] SHAREDPTE FAIL (no AS)\r\n"); return; }
    void *pf = ptnode_alloc();                      /* ptnode_in_use++  -- ONE */
    if (!pf) { vmm_destroy_address_space(parent); kputs("[vmm] SHAREDPTE FAIL (no frame)\r\n"); return; }

    uint64_t va = 0x8000000000ull;                  /* user range (PML4 slot 1) */
    *(volatile uint64_t *)pf = 0xA5A5A5A5A5A5A5A5ull;
    vmm_map_in(parent, va, (uint64_t)(uintptr_t)pf, VMM_USER | VMM_RW | VMM_NX);

    uint64_t child = vmm_fork_address_space_cow(parent);   /* pmm_incref: 1 -> 2 */
    if (!child) {
        vmm_destroy_address_space(parent);
        kputs("[vmm] SHAREDPTE FAIL (no fork)\r\n");
        return;
    }
    /* DELIBERATELY NO vmm_cow_fault HERE. See the header. */
    vmm_destroy_address_space(child);               /* -- ; refcount 2->1, NO release */
    vmm_destroy_address_space(parent);              /* -- ; releases the frame      */

    uint64_t after = kheap_outstanding();
    /* Print both, unconditionally, so the gate JUDGES and the probe only REPORTS
     * (DDR-1020's rule: a fail() before the print silently removes an arm). */
    kputs("[vmm] SHAREDPTE before=");
    kputdec(before);
    kputs(" after=");
    kputdec(after);
    kputs(after == before ? "  PRADYOS_SHAREDPTE_OK\r\n"
                          : "  SHAREDPTE FAIL (ptnode_in_use drifted)\r\n");
}

/* DDR-1232: no canary here, because kmain is running while the value changes. */
__attribute__((no_stack_protector)) void kmain(struct boot_info *bi) {
    ssp_init();                          /* before any function that has a canary */
    kputs("NEXUS: entered kmain (64-bit long mode, ring 0)\r\n");
    kreloc_selfcheck();                  /* DDR-1179 A2: the boot applier's table */

    print_boot_info(bi);
    display_capture_boot();              /* DDR-1142: record the GOP handoff first */
    kimg_capture();                      /* DDR-1143 §10.4: before 0x4000 is reused */

    gdt_init();
    kputs("NEXUS: kernel GDT loaded\r\n");

    /* DDR-SMP-3b: current_thread + the SYSCALL kstack are %gs-relative — claim
     * the BSP percpu slot NOW, after gdt_init (whose gs selector reload zeroes
     * the base) and before anything schedules. */
    percpu_init_early();

    idt_init();
    kputs("NEXUS: IDT loaded (48 vectors: 32 exceptions + 16 IRQ)\r\n");

    cpu_features_init();                 /* DDR-1260 P1 */
    cpu_enable_umip();
    cpu_mitigations_init();              /* IMP-A: IBRS/STIBP/SSBD/IBPB where available */
    /* DDR-871 (item 42): probe CPUID for ERMS before anything copies in
     * bulk. Runs on the BSP before APs start, so the flag it writes is
     * read-only by the time any other CPU exists — no locking needed. */
    extern void fast_memcpy_init(void);
    fast_memcpy_init();
    cpu_enable_sse();                    /* PROC-D: x87+SSE for ring-3 C (musl) — ADR-023 §D8 */

    tss_init_cpu(0, 0);                  /* BSP is cpu_idx 0 here; rsp0 set per user thread */
    syscall_init();                      /* EFER.SCE + STAR/LSTAR/SFMASK + dispatch */
    vmm_init();                          /* record kernel master CR3 + enable EFER.NXE (W^X) */
    vmm_protect_kernel();                /* DDR-757: kernel-self W^X (text RX, data NX) —
                                          * before SMP bring-up so APs arm NXE pre-paging */
#if PTSPAN_PROBE
    vmm_ptspan_probe();                  /* DDR-1183 A2: the window's second PT page */
#endif
    kputs("NEXUS: TSS loaded, SYSCALL/SYSRET armed, NX enabled\r\n");

    kvga_line("NEXUS KERNEL OK", 1);
    kputs("NEXUS KERNEL OK\r\n");

    /* Self-test: a breakpoint must be caught by the IDT and resume execution. */
    kputs("NEXUS: IDT self-test — executing int3...\r\n");
    __asm__ volatile("int3");
    kputs("NEXUS: resumed after int3 — exception handling verified\r\n");
    kaslr_report();                      /* DDR-1179 A3: smoke-kaslr arms A, B, D */

    /* Hardware interrupts: PIC + PIT, then enable and watch the clock tick. */
    pic_remap();
    pit_init(100);                       /* 100 Hz */
    console_rx_init();                   /* 5e: arm COM1 RX IRQ + ring buffer */
    kputs("NEXUS: PIC remapped, PIT @100Hz; enabling interrupts (sti)\r\n");
    __asm__ volatile("sti");

    while (g_ticks < 5)                   /* prove IRQ0 actually fires */
        __asm__ volatile("hlt");
    kputs("NEXUS: timer IRQ alive, ticks=");
    kputhex(g_ticks);
    kputs("\r\n");

    pmm_selftest(bi);
    pmm_kasan_uaf_selftest();            /* DDR-1158: use-after-free poison regression */
    kheap_stress();
    vmm_test();
    cap_test();
    uaccess_selftest();                  /* Phase 5b: validated user-pointer copy path */
    smep_selftest();                     /* DDR-1040: SMEP enable + ENFORCEMENT proof */
    smap_selftest();                     /* DDR-1041: SMAP enforcement + shielded path */
    wp_selftest();                       /* DDR-1126: CR0.WP actually REFUSES a ring-0 write */
    harden_selftest();                   /* DDR-1232: canaries and call checks stop what they should */

    vdso_init();                         /* IMP-C: shared clock page (PIT advances it) */
    metric_page_init();                  /* F#68/DDR-795: sealed objective-function root */
    cow_selftest();                      /* IMP-D: copy-on-write fork isolation */
    sharedpte_selftest();                /* DDR-1065: ptnode_in_use across a COW fork */
    memset_selftest();                   /* DDR-1076: fast_memset, both dispatch paths */
#if SAN_ADDR
    extern void san_selftest(void);
    san_selftest();                      /* DDR-1262: each mistake once, on purpose */
#endif
#if SAN_UB
    extern void ub_selftest(void);
    ub_selftest();
#endif
#if SAN_RACE
    extern void race_on(void);
    race_on();
#endif

    /* DDR-804: read the boot-time probe list before anything can consult it.
     * Two port reads, no wait, no allocation; fails closed when absent. */
    fwcfg_init();
    if (probe_enabled("mapguard"))       /* DDR-1203: smoke-mapguard; after vmm_test filled slot 256 */
        vmm_mapguard_probe();
    if (probe_enabled("kimg"))           /* DDR-1143 §10.4: before any FS work */
        kimg_probe();

    /* Phase 3: hardware discovery + first device driver. */
    acpi_init((uint64_t)bi->acpi_rsdp);   /* DDR-978: 0 on the BIOS path */
    numa_init();      /* DDR-882 (item 17a): SRAT topology, needs ACPI first */
    pmm_numa_rebucket();  /* 17b: re-file the free lists onto their nodes */
    /* DDR-882 (item 17b) probe. Parsing SRAT proves nothing about ALLOCATION:
     * a node-aware allocator that ignores its node argument passes every
     * topology assertion. This asks node 1 for a frame and checks the address
     * actually landed inside node 1's range.
     *
     * Opt-in (DDR-804): it allocates and never frees, so running it on every
     * boot would shift free-page counts that other gates assert on. */
    if (probe_enabled("numaalloc")) {
        if (numa_node_count() < 2) {
            kputs("[numa] alloc probe SKIP (single node)\r\n");
        } else {
            uint64_t a = pmm_alloc_pages_node(1, 0);
            uint32_t got = a ? numa_node_of(a) : 0xFFFFFFFFu;
            { kline k; kline_init(&k);               /* DDR-1055 */
              kline_s(&k, "[numa] alloc node1 -> node");
              kline_d(&k, got);
              kline_s(&k, a && got == 1 ? " OK\r\n" : " MISMATCH\r\n");
              kline_emit(&k); }
            if (a)
                pmm_free_page(a);
        }
    }
    /* DDR-874 (item 28): I/O APIC + q35 GSI routing. Needs the MADT, so it
     * runs straight after acpi_init. Returns 0 on a board without one, and
     * the 8259 PIC stays in charge — this does not disturb the existing
     * routing, it adds the table per-CPU affinity will be expressed in. */
    ioapic_init();
    acpi_os_init(bi);           /* DDR-1244 */
    acpi_power_init();          /* DDR-746: parse FADT + \_S5_ for SYS_POWEROFF */

    /* DDR-892 (item 27). MUST follow acpi_power_init(): that is what scans the
     * DSDT. Reported before it, acpi_s3_available() answered 0 for a machine
     * whose _S3_ the scanner had in fact parsed. The raw-occurrence counter is
     * what separated "the scanner is broken" from "the report ran too early" —
     * two conclusions with opposite fixes. */
    pstate_init();
    kputs(acpi_s3_available() ? "[acpi] S3 available\r\n"
                              : "[acpi] S3 not advertised\r\n");
    kputs(acpi_s3_ready() ? "[acpi] S3 ready: FACS and PM1 events found\r\n"
                          : "[acpi] S3 not usable\r\n");      /* DDR-1243 */
    /* DDR-714 stage A: LAPIC up + APIC timer takes the 100 Hz tick (PIT is then
     * masked). Device IRQs stay on the 8259. Needs ACPI (MADT) + a live PIT for
     * calibration, both true here; falls back to the PIT if no MADT. */
    if (lapic_init() == 0) {
        lapic_timer_100hz();
        percpu_init_bsp();               /* ADR-030 stage 2: BSP identity first */
        struct percpu *pc = this_cpu();
        kputs("[percpu] bsp idx=");
        kputdec(pc ? pc->cpu_idx : 999);
        kputs(" id=");
        kputdec(pc ? pc->apic_id : 999);
        kputs("\r\n");
        tlb_cpu_ready();                 /* DDR-1177: BSP can take the 0xF0 IPI */
#if LOCKDEP
        lockdep_init();                  /* DDR-1209 D3: before any AP takes a lock */
#endif
        smp_start_aps();                 /* ADR-029: INIT-SIPI; APs idle for jobs */
        /* DDR-SMP-3c-alpha: prove cross-CPU dispatch — one job per AP. */
        unsigned jobs = 0;
        for (unsigned i = 0; i < lapic_cpu_count(); i++) {
            if (i == this_cpu()->cpu_idx)
                continue;
            if (smp_run_on(i, smp_test_job) != 0)
                continue;
            uint64_t deadline = g_ticks + 100;          /* <= 1 s each */
            while (!smp_job_done(i) && g_ticks < deadline)
                __asm__ volatile("pause");
            if (smp_job_done(i))
                jobs++;
        }
        { kline k; kline_init(&k);                   /* DDR-1055 */
          kline_s(&k, "[smp] jobs done=");
          kline_d(&k, jobs);
          kline_s(&k, "\r\n"); kline_emit(&k); }
        if (probe_enabled("tlbshoot")) {     /* DDR-1177: smoke-tlbshoot */
            void tlbshoot_probe(void);
            tlbshoot_probe();
        }
        g_smp_have_aps = (jobs > 0);     /* cross-wake proof runs later, once
                                            the scheduler is up (DDR D5) */
    }
    pcie_init();
    for (unsigned i = 0; i < pcie_device_count(); i++) {
        const struct pcie_device *d = pcie_device_get(i);
        if (d->vendor_id == 0x1AF4 && d->class_code == 0x01)    /* virtio storage */
            virtio_blk_init(d->bus, d->dev, d->func);
        /* DDR-875 (item 23): AHCI is class 0x01 subclass 0x06. Matched on
         * BOTH, because class 0x01 alone is "mass storage" and would also
         * catch IDE and NVMe controllers, which this driver cannot drive. */
        if (d->class_code == 0x01 && d->subclass == 0x06)
            ahci_init(d->bus, d->dev, d->func);
        if (d->vendor_id == 0x1AF4 && d->class_code == 0x02)    /* virtio network (NET-A) */
            virtio_net_init(d->bus, d->dev, d->func);
        /* DDR-876 (item 25): Intel e1000e. Matched on vendor+device rather
         * than class 0x02 alone, which is every Ethernet controller — this
         * driver programs 82574L registers and would misdrive anything
         * else that merely claims to be a NIC. */
        if (d->vendor_id == 0x8086 && d->device_id == 0x10D3)
            e1000e_init(d->bus, d->dev, d->func);
        if (d->vendor_id == 0x1AF4 && d->class_code == 0x03)    /* virtio GPU (L7 slice 0) */
            virtio_gpu_init(d->bus, d->dev, d->func);
        /* DDR-816: virtio-rng. Matched on device_id (0x1040 + type 4), not
         * class_code — the 0x1040+type rule is structural to modern virtio,
         * whereas the class byte is not something to assert from memory. */
        if (d->vendor_id == 0x1AF4 &&
            (d->device_id == 0x1044 || d->device_id == 0x1005))
            virtio_rng_init(d->bus, d->dev, d->func);
        if (d->vendor_id == 0x1AF4 && d->class_code == 0x09)    /* virtio input/pointer (DDR-705) */
            virtio_input_init(d->bus, d->dev, d->func);
        if (d->class_code == 0x01 && d->subclass == 0x08)       /* NVMe controller (DDR-765) */
            nvme_init(d->bus, d->dev, d->func);
        if (d->class_code == 0x0C && d->subclass == 0x03 && d->prog_if == 0x30)
            xhci_init(d->bus, d->dev, d->func);                 /* DDR-1161 */
        if (d->class_code == 0x04 && d->subclass == 0x03)       /* HD Audio (DDR-1241) */
            hda_init(d->bus, d->dev, d->func);
    }
    /* DDR-1142: after the loop, so virtio-gpu has had its chance. With no
     * virtio-gpu, a UEFI boot draws on the framebuffer the firmware set up. */
    display_init();
    power_say();                              /* DDR-1243: every driver has registered */
    /* DDR-972: no real disk means the ISO. Every one of the 147 gates boots
     * through boot_test.sh, which attaches at least one virtio-blk-pci device,
     * so blk_count() is never 0 for any of them and this branch is UNREACHABLE
     * under the gate suite — that is the safety argument for the change, not a
     * hope. The ISO is the only configuration that gets here.
     *
     * DDR-971 measured what happens without it: NEXUS KERNEL OK, then
     * "[blk] no block device" / "[fs] no mountable filesystem found", then
     * rqdepth=1 curpid=0 forever. Give the kernel a memory-backed root and the
     * existing bring-up runs unchanged — fs_test_thread's vfs_mount loop finds
     * it with no edit at all. */
    if (blk_count() == 0) {
        /* Mirror the DISK TOPOLOGY the boot path already expects, rather than
         * relaxing the shared `blk_count() > 2` gate below — that gate is on
         * the path all 147 gates traverse, and editing it to suit the ISO would
         * put every one of them at risk to save three allocations.
         *
         *   blk0  small, left BLANK  — stands in for the boot disk, which is an
         *                              MBR image and is not mountable either;
         *                              fs_test_thread's loop skips it exactly as
         *                              it skips the real one.
         *   blk1  4 MiB, SFS         — the root PRISM and init get.
         *   blk2  4 MiB, left BLANK  — the SFS scratch volume; the existing
         *                              `blk_count() > 2` block formats it itself
         *                              and later reformats it destructively.
         *
         * Order 6 = 256 KiB, order 10 = 4 MiB; ~8.25 MiB total against ~110 MiB
         * free. */
        g_ram_only = 1;                              /* DDR-1224 */
        ramdisk_init(6);                             /* blk0: boot-disk stand-in */
        int rd_root = ramdisk_init(10);              /* blk1: the root           */
        ramdisk_init(10);                            /* blk2: SFS scratch        */
        if (rd_root >= 0) {
            struct blk_device *rbd = blk_get((unsigned)rd_root);
            /* Same call the SFS self-tests already make on blk_get(2). A blank
             * device is what sfs-image ships too ("kernel formats in place"),
             * so this is the established path, not a new one. */
            if (rbd && sfs_format(rbd) == 0)
                kputs("[ramdisk] formatted SFS — ISO root ready\r\n");
            else
                kputs("[ramdisk] SFS format FAILED — root unusable\r\n");
        }
    }

    rng_init();                          /* DDR-816: entropy, fail-closed */
    rng_selftest();                      /* DDR-816: two draws must differ */
    net_init();                          /* NET-B: bring up lwIP over virtio-net */
    aether_init();                       /* Layer 6: PMM-pool queue + audit rings */
    aether_selftest();                   /* Layer 6: smoke-aether-queue (PRADYOS_AETHER_QUEUE_OK) */
    aether_sectest();                    /* Layer 6: smoke-aether-sec (bounds + clean-kill paths) */
    {   /* DDR-1141 sec.2.3: the kernel took its network configuration from a
         * DHCP server -- record WHICH one. Here, not in net_init, because the
         * audit ring does not exist until aether_init(); and from thread
         * context, not lwIP's callback, which runs under g_net_lock. A lease
         * bound after net_init's 5 s wait is printed but not recorded (stated). */
        uint32_t lip = 0, lsrv = 0;
        if (net_dhcp_lease(&lip, &lsrv) == 0)
            aether_audit(0, ACTION_NET_DHCP, AETHER_DEST_ID(lsrv, 67), AR_NET_CONNECT);
    }
    fat32_register();                    /* Phase 4: register the FS driver with the VFS */
    sfs_register();                      /* Phase 4: SOVEREIGN FS (ADR-018) */
    pdrive_register();                   /* DDR-890 (item 40): PRADYOS Drive */
    ext4_register();                     /* Phase 4j: ext4 read-only compat */

    kputs("NEXUS: starting scheduler\r\n");
    sched_demo();                          /* never returns (becomes the idle thread) */
}
