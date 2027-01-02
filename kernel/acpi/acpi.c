/* kernel/acpi/acpi.c — RSDP/RSDT/XSDT discovery + FADT S5 poweroff (DDR-746). */
#include "acpi.h"
#include "powerctl.h"
#include "console.h"
#include "string.h"
#include "errno.h"
#include "io.h"
#include "vmm.h"

#define LOW_END  (1ull << 30)               /* mapped at its physical address */
#define HIGH_END (1ull << 39)
#define HIGH_VA  0xFFFFD90000000000ull      /* clear of ECAM and every driver's window */
#define FACS_VA  (HIGH_VA + HIGH_END)       /* the one table that the kernel writes */
#define LEN_MAX  (16ull << 20)

struct rsdp {
    char     signature[8];      /* "RSD PTR " */
    uint8_t  checksum;          /* covers the first 20 bytes (ACPI 1.0) */
    char     oemid[6];
    uint8_t  revision;          /* 0 = ACPI 1.0, >=2 = 2.0+ (XSDT present) */
    uint32_t rsdt_address;
    uint32_t length;            /* ACPI 2.0+ */
    uint64_t xsdt_address;      /* ACPI 2.0+ */
    uint8_t  ext_checksum;
    uint8_t  reserved[3];
} __attribute__((packed));

static const struct acpi_sdt_header *g_root;   /* RSDT or XSDT */
static int      g_use_xsdt;
static uint32_t g_count;                        /* number of table pointers */

static uint32_t g_high_pages;                   /* mapped for tables above LOW_END */

/* DDR-1278: firmware memory to read, or 0. Above 1 GiB its pages are mapped here,
 * once and for good. */
static void *high_at(uint64_t pa, uint64_t len, uint64_t va, uint64_t flags) {
    if (!pa || !len || len > LEN_MAX || pa >= HIGH_END || pa + len > HIGH_END)
        return 0;
    if (pa + len <= LOW_END)
        return (void *)(uintptr_t)pa;
    for (uint64_t at = pa & ~0xFFFull; at < pa + len; at += 0x1000) {
        if (vmm_resolve(vmm_kernel_cr3(), va + at))
            continue;
        if (vmm_map(va + at, at, flags) != 0)
            return 0;
        g_high_pages++;
    }
    return (void *)(uintptr_t)(va + pa);
}

static const void *acpi_at(uint64_t pa, uint64_t len) { return high_at(pa, len, HIGH_VA, VMM_NX); }

/* A whole table, or 0. */
static const struct acpi_sdt_header *table_at(uint64_t pa) {
    const struct acpi_sdt_header *h = acpi_at(pa, sizeof *h);
    return h && h->length >= sizeof *h ? acpi_at(pa, h->length) : 0;
}

static uint8_t sum8(const void *p, uint32_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint8_t s = 0;
    for (uint32_t i = 0; i < n; i++)
        s += b[i];
    return s;
}

/* Scan the BIOS area for the RSDP (QEMU/SeaBIOS place it in 0xE0000..0xFFFFF). */
/* Signature + BOTH checksums. The ACPI 1.0 checksum covers only the first 20
 * bytes, which stop at rsdt_address — it says nothing about `xsdt_address`,
 * the very field acpi_init() dereferences for revision >= 2. ACPI 6.x §5.2.5.3
 * puts that field under the EXTENDED checksum, taken over the whole structure,
 * so a revision-2 RSDP is only trustworthy once that sums to zero too. The spec
 * fixes the revision-2 structure at 36 bytes (== sizeof(struct rsdp)), so a
 * length that disagrees is malformed rather than a future extension to tolerate.
 *
 * Shared by both discovery paths deliberately: validating only the loader hint
 * would let the legacy scan re-admit the same malformed table on fallback. */
static int rsdp_ok(const char *p) {
    if (memcmp(p, "RSD PTR ", 8) != 0 || sum8(p, 20) != 0)
        return 0;
    const struct rsdp *r = (const struct rsdp *)p;
    if (r->revision >= 2 &&
        (r->length != (uint32_t)sizeof(struct rsdp) ||
         sum8(p, sizeof(struct rsdp)) != 0))
        return 0;
    return 1;
}

static const struct rsdp *find_rsdp(void) {
    for (uint64_t a = 0xE0000; a < 0x100000; a += 16) {
        const char *p = (const char *)(uintptr_t)a;
        if (rsdp_ok(p))
            return (const struct rsdp *)p;
    }
    return 0;
}

/* DDR-978: validate a loader-supplied RSDP before trusting it, so a garbage,
 * truncated or stale value is rejected and we fall back rather than following a
 * wild pointer into whatever is mapped there. */
static const struct rsdp *validate_rsdp(uint64_t pa) {
    const char *p = acpi_at(pa, sizeof(struct rsdp));
    return p && rsdp_ok(p) ? (const struct rsdp *)p : 0;
}

void acpi_init(uint64_t rsdp_hint) {
    /* DDR-978: prefer the address the boot loader handed us. UEFI firmware
     * publishes the RSDP through the EFI Configuration Table and is NOT obliged
     * to mirror it into 0xE0000..0xFFFFF -- OVMF does not -- so on the UEFI path
     * the legacy scan below finds nothing and the kernel ends up with no MCFG
     * (PCIe enumerates zero devices), no MADT and no FADT. The BIOS path passes
     * 0 here and is unaffected. */
    const struct rsdp *r = validate_rsdp(rsdp_hint);
    if (r) {
        kputs("ACPI: RSDP from loader\r\n");
    } else {
        if (rsdp_hint)
            kputs("ACPI: loader RSDP rejected (bad signature/checksum)\r\n");
        r = find_rsdp();
    }
    if (!r) {
        kputs("ACPI: RSDP not found\r\n");
        return;
    }
    if (r->revision >= 2 && r->xsdt_address) {
        g_root = table_at(r->xsdt_address);
        g_use_xsdt = 1;
    } else {
        g_root = table_at(r->rsdt_address);
        g_use_xsdt = 0;
    }
    if (!g_root) {
        kputs("ACPI: root table not readable\r\n");
        return;
    }
    g_count = (g_root->length - (uint32_t)sizeof(struct acpi_sdt_header)) /
              (g_use_xsdt ? 8u : 4u);

    kputs("ACPI: ");
    kputs(g_use_xsdt ? "XSDT" : "RSDT");
    kputs(", ");
    kputdec(g_count);
    kputs(" tables (rev ");
    kputdec(r->revision);
    kputs(")\r\n");
}

uint32_t acpi_tables(void) { return g_count; }

const struct acpi_sdt_header *acpi_table(uint32_t i) {
    if (!g_root || i >= g_count)
        return 0;
    const uint8_t *ents = (const uint8_t *)g_root + sizeof(struct acpi_sdt_header);
    /* DDR-1262: the firmware puts this table at any address, and in an XSDT the entries start at 36. */
    typedef uint64_t any64 __attribute__((aligned(1)));
    typedef uint32_t any32 __attribute__((aligned(1)));
    uint64_t addr = g_use_xsdt
        ? ((const any64 *)ents)[i]
        : (uint64_t)((const any32 *)ents)[i];
    return table_at(addr);
}

const struct acpi_sdt_header *acpi_find_table(const char sig[4]) {
    for (uint32_t i = 0; i < g_count; i++) {
        const struct acpi_sdt_header *h = acpi_table(i);
        if (h && memcmp(h->signature, sig, 4) == 0)
            return h;
    }
    return 0;
}

/* ---- DDR-746: FADT (FACP) parse + ACPI S5 (soft-off) poweroff ------------- */

/* PM1x_CNT SLP_EN bit (ACPI 6.x §4.8.3.2.1). SLP_TYP occupies bits 10..12. */
#define ACPI_SLP_EN (1u << 13)

static uint16_t g_pm1a_cnt, g_pm1b_cnt;   /* PM1{a,b} control I/O ports        */
static uint8_t  g_slp_typa, g_slp_typb;   /* \_S5_ sleep-type values (3 bits)  */
static uint8_t  g_s3_typa,  g_s3_typb;    /* DDR-892: \_S3_ sleep-type values  */
static int      g_s3_ok;                  /* DDR-892: \_S3_ was found          */
static int      g_s5_ok;                  /* set once the S5 path is resolved  */
static uint16_t g_reset_port;             /* FADT RESET_REG I/O port (0 = none) */
static uint8_t  g_reset_value;            /* FADT RESET_VALUE                   */

/* Little-endian u32 at a byte offset into a table (FADT fields are unaligned). */
static uint32_t acpi_rd32(const void *base, uint32_t off) {
    const uint8_t *b = (const uint8_t *)base + off;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

/* DDR-1243: what S3 needs besides \_S3_: the FACS, whose waking vector the
 * firmware jumps to, and the PM1 event block, for the alarm and the reason. */
static uint8_t *g_facs;
static uint16_t g_pm1_evt[2];               /* status; enable is half a block on */
static uint8_t  g_pm1_half;
static uint16_t g_smi_cmd;
static uint8_t  g_acpi_on;

static void s3_find(const struct acpi_sdt_header *fadt) {
    const uint8_t *b = (const uint8_t *)fadt;
    uint64_t facs = acpi_rd32(fadt, 36);
    if (fadt->length >= 140 && (acpi_rd32(fadt, 132) || acpi_rd32(fadt, 136)))
        facs = acpi_rd32(fadt, 132) | (uint64_t)acpi_rd32(fadt, 136) << 32;
    g_pm1_evt[0] = (uint16_t)acpi_rd32(fadt, 56);
    g_pm1_evt[1] = (uint16_t)acpi_rd32(fadt, 60);
    g_pm1_half = b[88] / 2;
    g_smi_cmd = (uint16_t)acpi_rd32(fadt, 48);
    g_acpi_on = b[52];
    if (!g_pm1_evt[0] || g_pm1_half < 2)
        return;
    uint8_t *f = high_at(facs, 64, FACS_VA, VMM_RW | VMM_NX);       /* DDR-1278 */
    if (f && f[0] == 'F' && f[1] == 'A' && f[2] == 'C' && f[3] == 'S' && acpi_rd32(f, 4) >= 64)
        g_facs = f;
}

void acpi_power_init(void) {
    const struct acpi_sdt_header *fadt = acpi_find_table("FACP");
    if (!fadt) { kputs("ACPI: no FADT (no S5)\r\n"); return; }

    /* FADT field offsets (ACPI 6.x §5.2.9): DSDT=40, X_DSDT=140, PM1a_CNT_BLK=64,
     * PM1b_CNT_BLK=68. The 32-bit fields are always populated by QEMU/SeaBIOS. */
    uint64_t dsdt = acpi_rd32(fadt, 40);
    if (!dsdt && fadt->length >= 148)
        dsdt = acpi_rd32(fadt, 140) | (uint64_t)acpi_rd32(fadt, 144) << 32;
    g_pm1a_cnt = (uint16_t)acpi_rd32(fadt, 64);
    g_pm1b_cnt = (uint16_t)acpi_rd32(fadt, 68);     /* DDR-1243: was 66, always 0 */
    if (!g_pm1a_cnt || !dsdt) { kputs("ACPI: FADT lacks PM1a/DSDT (no S5)\r\n"); return; }

    /* Minimal \_S5_ scan (ACPI §7.4.2): find the "_S5_" NameOp and read the
     * first two integer elements of the following Package — SLP_TYPa/b. This is
     * NOT a full AML interpreter; if _S5_ is hidden behind AML control flow the
     * scan fails and poweroff becomes a no-op. */
    const struct acpi_sdt_header *d = table_at(dsdt);
    if (!d) { kputs("ACPI: DSDT not readable (no S5)\r\n"); return; }
    const uint8_t *aml = (const uint8_t *)d + sizeof *d;
    uint32_t n = d->length - (uint32_t)sizeof *d;
    /* DDR-892 (item 27): the SAME scan finds \_S3_ as well as \_S5_. The two
     * objects have identical shape, so the digit is a parameter rather than a
     * second copy of the walker — a duplicated scanner is a second place for the
     * PkgLength arithmetic to be wrong. */
    for (uint32_t i = 0; i + 6 < n; i++) {
        char digit = 0;
        if (aml[i] == '_' && aml[i+1] == 'S' && aml[i+3] == '_' &&
            (aml[i+2] == '5' || aml[i+2] == '3'))
            digit = (char)aml[i+2];
        if (!digit)
            continue;
        /* Valid form: NameOp(0x08) ["\\"] "_S5_" PackageOp(0x12). */
        int name_ok = (i >= 1 && aml[i-1] == 0x08) ||
                      (i >= 2 && aml[i-2] == 0x08 && aml[i-1] == '\\');
        if (!name_ok || aml[i+4] != 0x12)
            continue;
        uint8_t w[16] = { 0 };                  /* DDR-1278: no read behind the table */
        for (uint32_t k = 0; k < sizeof w && i + k < n; k++)
            w[k] = aml[i + k];
        const uint8_t *p = w + 5;               /* past "_Sx_" + PackageOp        */
        p += ((*p & 0xC0u) >> 6) + 2;           /* skip PkgLength(+extra) + NumElem */
        if (*p == 0x0A) p++;                    /* optional BytePrefix            */
        uint8_t ta = *p++;
        if (*p == 0x0A) p++;
        uint8_t tb = *p;
        if (digit == '5') {
            g_slp_typa = ta; g_slp_typb = tb; g_s5_ok = 1;
        } else {
            g_s3_typa  = ta; g_s3_typb  = tb; g_s3_ok = 1;
        }
        if (g_s5_ok && g_s3_ok)
            break;                              /* both found; nothing else to scan */
    }

    /* DDR-892: count RAW "_S3_" byte occurrences, independent of the NameOp
     * validation above. This separates "our scanner rejected it" from "the
     * firmware never published it" — two conclusions with opposite fixes, and
     * without this the S3 path reports the same line either way. */
    {
        uint32_t raw3 = 0, pts = 0;
        for (uint32_t i = 0; i + 4 <= n; i++) {
            if (aml[i] == '_' && aml[i+1] == 'S' && aml[i+2] == '3' && aml[i+3] == '_')
                raw3++;
            pts |= aml[i] == '_' && aml[i+1] == 'P' && aml[i+2] == 'T' && aml[i+3] == 'S';
        }
        if (pts)                    /* DDR-1243 limits: there is no AML interpreter */
            kputs("[acpi] _PTS is there and will not run before a sleep\r\n");
        { kline k; kline_init(&k);                   /* DDR-1055 */
          kline_s(&k, "[acpi] DSDT _S3_ occurrences=");
          kline_d(&k, raw3);
          kline_s(&k, " parsed=");
          kline_d(&k, (uint64_t)g_s3_ok);
          kline_s(&k, "\n"); kline_emit(&k); }
    }

    /* DDR-747: FADT reset register (ACPI §5.2.9). Flags@112 bit10 =
     * RESET_REG_SUPPORTED; RESET_REG is a GAS@116 (byte0 = address_space_id,
     * bytes4..11 = address); RESET_VALUE@128. Only a System-I/O (id==1) register
     * is used — memory/PCI-config reset spaces need a different access path and
     * the 0xCF9/8042 fallbacks in acpi_reboot() cover QEMU regardless. */
    uint32_t flags = acpi_rd32(fadt, 112);
    if ((flags & (1u << 10)) && ((const uint8_t *)fadt)[116] == 1) {
        uint64_t addr = 0;
        for (int k = 0; k < 8; k++)
            addr |= (uint64_t)((const uint8_t *)fadt)[116 + 4 + k] << (8 * k);
        if (addr && addr <= 0xFFFFu) {
            g_reset_port  = (uint16_t)addr;
            g_reset_value = ((const uint8_t *)fadt)[128];
        }
    }

    s3_find(fadt);
    { kline k; kline_init(&k);                       /* DDR-1278: smoke-highmem */
      kline_s(&k, "[acpi] high=");
      kline_d(&k, g_high_pages != 0);
      kline_s(&k, " pages=");
      kline_d(&k, g_high_pages);
      kline_s(&k, "\n"); kline_emit(&k); }

    kputs("ACPI: FADT ok, S5 ");
    kputs(g_s5_ok ? "found" : "NOT found");
    kputs(g_reset_port ? ", reset-reg\r\n" : "\r\n");
}

int acpi_power_available(void) { return g_s5_ok; }

int acpi_s3_available(void) { return g_s3_ok; }

unsigned acpi_s3_type(void) { return g_s3_typa; }

const struct acpi_sdt_header *acpi_dsdt(void) {
    const struct acpi_sdt_header *fadt = acpi_find_table("FACP");
    if (!fadt)
        return 0;
    uint64_t at = acpi_rd32(fadt, 40);
    if (!at && fadt->length >= 148)
        at = acpi_rd32(fadt, 140) | (uint64_t)acpi_rd32(fadt, 144) << 32;
    return table_at(at);
}

/* The lock that the firmware shares with us, ACPI 6 section 5.2.10.1: bit 0
 * somebody waits, bit 1 somebody has it. */
int acpi_global_lock(int take) {
    if (!g_facs)
        return 0;
    volatile uint32_t *at = (volatile uint32_t *)(volatile void *)(g_facs + 16);
    uint32_t old = *at, new;
    do
        new = take ? (old & ~1u) | 2 | (old >> 1 & 1) : old & ~3u;
    while (!__atomic_compare_exchange_n(at, &old, new, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (take)
        return new & 1 ? -EBUSY : 0;
    if (old & 1)                                    /* the firmware waits: tell it */
        outw(g_pm1a_cnt, (uint16_t)(inw(g_pm1a_cnt) | 4));
    return 0;
}

/* ---- DDR-1243: suspend to RAM (S3) ---------------------------------------- */
#define PM1_BUTTON (1u << 8)
#define PM1_ALARM  (1u << 10)
#define PM1_WAKE   (1u << 15)
#define PM1_SCI_EN 1u

/* All ones: nobody answers at that port. */
int acpi_s3_ready(void) { return g_s3_ok && g_pm1a_cnt && g_facs && inw(g_pm1a_cnt) != 0xFFFF; }

static uint16_t pm1_status(void) {
    return (uint16_t)(inw(g_pm1_evt[0]) | (g_pm1_evt[1] ? inw(g_pm1_evt[1]) : 0));
}

static void pm1_events(uint16_t clear, uint16_t enable) {
    for (int i = 0; i < 2; i++)
        if (g_pm1_evt[i]) {
            outw(g_pm1_evt[i], clear);              /* 1 clears */
            outw((uint16_t)(g_pm1_evt[i] + g_pm1_half), enable);
        }
}

void acpi_s3_arm(uint32_t vector) {
    if (!(inw(g_pm1a_cnt) & PM1_SCI_EN) && g_smi_cmd && g_acpi_on) {
        outb(g_smi_cmd, g_acpi_on);                 /* the machine's ACPI mode */
        for (int i = 0; i < 1000000 && !(inw(g_pm1a_cnt) & PM1_SCI_EN); i++)
            io_wait();
    }
    volatile uint8_t *v = g_facs + 12;
    *(volatile uint32_t *)(volatile void *)v = vector;      /* below 1 MiB: real mode */
    if (acpi_rd32(g_facs, 4) >= 32)
        *(volatile uint64_t *)(volatile void *)(g_facs + 24) = 0;
    pm1_events(0xFFFF, PM1_ALARM | PM1_BUTTON);
}

/* Does not return if the machine goes down. */
void acpi_s3_enter(void) {
    uint16_t a = (uint16_t)((inw(g_pm1a_cnt) & ~0x3C00u) | (g_s3_typa & 7u) << 10);
    uint16_t b = g_pm1b_cnt ? (uint16_t)((inw(g_pm1b_cnt) & ~0x3C00u) | (g_s3_typb & 7u) << 10) : 0;
    outw(g_pm1a_cnt, a);
    if (g_pm1b_cnt)
        outw(g_pm1b_cnt, b);
    outw(g_pm1a_cnt, (uint16_t)(a | ACPI_SLP_EN));
    if (g_pm1b_cnt)
        outw(g_pm1b_cnt, (uint16_t)(b | ACPI_SLP_EN));
}

int acpi_s3_woken(void) { return (pm1_status() & PM1_WAKE) != 0; }

unsigned acpi_s3_disarm(void) {
    uint16_t st = pm1_status();
    pm1_events(0xFFFF, 0);
    return st & PM1_ALARM ? WOKE_ALARM : st & PM1_BUTTON ? WOKE_BUTTON : WOKE_OTHER;
}

__attribute__((noreturn)) void acpi_poweroff(void) {
    /* Sentinel BEFORE the port write — the machine may power off immediately. */
    kputs("PRADYOS_POWEROFF\r\n");
    if (g_s5_ok && g_pm1a_cnt) {
        outw(g_pm1a_cnt, (uint16_t)(((uint16_t)(g_slp_typa & 7u) << 10) | ACPI_SLP_EN));
        if (g_pm1b_cnt)
            outw(g_pm1b_cnt, (uint16_t)(((uint16_t)(g_slp_typb & 7u) << 10) | ACPI_SLP_EN));
    }
    /* Still running -> S5 unavailable or refused. Halt this CPU forever. */
    for (;;)
        __asm__ volatile("cli; hlt");
}

__attribute__((noreturn)) void acpi_reboot(void) {
    kputs("PRADYOS_REBOOT\r\n");
    /* 1. FADT reset register (if a System-I/O one was parsed). */
    if (g_reset_port)
        outb(g_reset_port, g_reset_value);
    /* 2. PCI reset-control port 0xCF9: SYS_RST|RST_CPU|FULL_RST. */
    outb(0xCF9, 0x0E);
    /* 3. 8042 keyboard controller: pulse the CPU reset line. */
    outb(0x64, 0xFE);
    /* All reset paths failed (or are disabled) — halt this CPU forever. */
    for (;;)
        __asm__ volatile("cli; hlt");
}
