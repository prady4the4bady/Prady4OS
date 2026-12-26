/* user/vmm.c - runs a guest on the console, saves it to a file and goes on with
 * one from there (DDR-1249 section 8).
 *
 *   /VMM.ELF <guest.elf> [MiB]     /VMM.ELF -r <file.SAV>
 *
 * Ctrl-] then s: save and stop; q: stop; Ctrl-] again: a Ctrl-] for the guest. */
#include <stdio.h>
#include <string.h>

#include "pradyos.h"
#include "../kernel/virt/vm.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;

#define nsi pradyos_syscall

enum { PAGE = 4096, BUF = 65536, RING = 256, PATH = 128, OWN_ERROR = 125 };
enum { TICK = 32, INPUT = 33 };                  /* the guest's vectors */
enum { UART = 0x3F8, P_TIMER = 0x510, P_DONE = 0x514 };
enum { IER = 1, LCR = 3, DLAB = 0x80 };          /* of the serial port */
#define LOW     0x10000ul                        /* below: tables and the first stack */
#define ESCAPE  0x1D
#define E_AGAIN (-11L)
#define E_INTR  (-4L)
#define E_NODEV (-19L)
#define O_WRONLY 1
#define O_CREAT  0100
#define O_TRUNC  01000

/* What the devices remember. `rx` is what was typed and not read yet. */
struct dev {
    u32 timer_ms, due;                           /* due: an interrupt to give */
    u32 halted, rx_irq;
    u32 head, tail;                              /* head: the reader's, tail: ours */
    u8  uart[8], divisor[2], pad[6];
    u8  rx[RING];
};
enum { WORDS = 8 };
struct cpu { u32 word[WORDS]; };                 /* vendor, then features */

/* The file: this, then `pages` times an address and a page, then a CRC-32. */
struct head {
    char magic[8];
    u32  version, size;                          /* of this struct */
    u64  bytes, pages;
    struct cpu cpu;
    struct vm_state state;
    struct dev dev;
};
static const char MAGIC[8] = { 'P', 'R', 'A', 'D', 'Y', 'V', 'M', '1' };

static long g_vm = -1;
static u64 g_bytes;
static struct dev g_dev;
static volatile u8 g_key;                        /* 's' or 'q' after Ctrl-] */
static struct head g_head;
static char g_save[PATH], g_tmp[PATH];
static u8 g_page[PAGE] __attribute__((aligned(16)));
static u8 g_stack[16384] __attribute__((aligned(16)));

static long nsi6(long n, long a1, long a2, long a3, long a4, long a5) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = 0;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static long vm(long op, const void *p, long len) { return nsi6(SYS_VM, op, g_vm, (long)p, len, 0); }

static u64 now_ms(void) {
    long t[2] = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)t, 0);
    return (u64)t[0] * 1000 + (u64)t[1] / 1000000;
}
static void nap(u32 ms) {
    long t[2] = { ms / 1000, (long)(ms % 1000) * 1000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

__attribute__((noreturn)) static void leave(int code) {
    fflush(stdout);
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}
__attribute__((noreturn)) static void fail(const char *what, const char *name) {
    printf("vmm: %s%s%s\n", what, *name ? ": " : "", name);
    leave(OWN_ERROR);
}

static int differ4(const void *a, const void *b) {
    u32 x, y;
    memcpy(&x, a, 4);
    memcpy(&y, b, 4);
    return x != y;
}

/* ---- the guest's memory ---- */
static long copy(long op, u64 at, const void *p, u64 len) {
    const struct vm_copy c = { at, (u64)p, len };
    return vm(op, &c, 0);
}

/* ---- a file, in order, with its CRC ---- */
static struct { long fd; u32 at, n, crc; int bad; u8 b[BUF]; } g_io;
static u32 g_crc[256];

static void io_start(long fd) {
    for (u32 k = 0; k < 256; k++) {
        u32 c = k;
        for (int b = 0; b < 8; b++)
            c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
        g_crc[k] = c;
    }
    g_io.fd = fd;
    g_io.at = g_io.n = 0;
    g_io.bad = 0;
    g_io.crc = ~0u;
}
static void io_crc(const u8 *p, u64 n) {
    while (n--)
        g_io.crc = g_crc[(g_io.crc ^ *p++) & 255] ^ g_io.crc >> 8;
}
static void io_flush(void) {
    u32 done = 0;
    while (done < g_io.n && !g_io.bad) {
        long r = nsi(SYS_WRITE, g_io.fd, (long)(g_io.b + done), (long)(g_io.n - done));
        if (r > 0)
            done += (u32)r;
        else if (r == E_AGAIN || r == E_INTR)
            nap(10);                             /* the rate limit for writes */
        else
            g_io.bad = 1;
    }
    g_io.n = 0;
}
static void io_put(const void *p, u64 n) {
    const u8 *s = p;
    io_crc(s, n);
    while (n) {
        u64 k = BUF - g_io.n < n ? BUF - g_io.n : n;
        memcpy(g_io.b + g_io.n, s, k);
        g_io.n += (u32)k;
        s += k;
        n -= k;
        if (g_io.n == BUF)
            io_flush();
    }
}
/* 0, or -1 at the end of the file. */
static int io_get(void *p, u64 n) {
    u8 *d = p;
    u64 left = n;
    while (left) {
        if (g_io.at == g_io.n) {
            long r = nsi(SYS_READ, g_io.fd, (long)g_io.b, BUF);
            if (r <= 0)
                return -1;
            g_io.at = 0;
            g_io.n = (u32)r;
        }
        u64 k = g_io.n - g_io.at < left ? g_io.n - g_io.at : left;
        memcpy(d, g_io.b + g_io.at, k);
        g_io.at += (u32)k;
        d += k;
        left -= k;
    }
    io_crc(p, n);
    return 0;
}

/* ---- the processor, as CPUID shows it to a guest ---- */
static void cpu_words(struct cpu *c) {
    static const u32 leaf[4] = { 0, 1, 7, 0x80000001u };
    u32 r[4][4];
    for (int k = 0; k < 4; k++)
        __asm__ volatile("cpuid" : "=a"(r[k][0]), "=b"(r[k][1]), "=c"(r[k][2]), "=d"(r[k][3])
                         : "a"(leaf[k]), "c"(0));
    const u32 w[WORDS] = { r[0][1], r[0][3], r[0][2],
                           r[1][2] & VM_CPU_1C_ONLY, r[1][3] & ~VM_CPU_1D_HIDE,
                           r[0][0] < 7 ? 0 : r[2][1] & VM_CPU_7B_ONLY,
                           r[3][2] & VM_CPU_X1C_ONLY, r[3][3] & ~VM_CPU_X1D_HIDE };
    memcpy(c->word, w, sizeof w);
}
static int cpu_enough(const struct cpu *had) {
    struct cpu now;
    cpu_words(&now);
    for (int k = 0; k < WORDS; k++)
        if (k < 3 ? had->word[k] != now.word[k] : (had->word[k] & ~now.word[k]) != 0)
            return 0;
    return 1;
}

/* ---- a new guest ---- */
static void create(u64 bytes) {
    g_bytes = bytes;
    g_vm = nsi6(SYS_VM, VM_CREATE, 0, 0, (long)(bytes >> 20), 0);
    if (g_vm == E_NODEV)
        fail("this processor has no AMD-V with nested paging", "");
    if (g_vm < 0)
        fail(g_vm == -1 ? "only root may run guests" : "no room for a guest", "");
}

struct ehdr { u8 ident[16]; u16 type, machine; u32 version; u64 entry, phoff, shoff; u32 flags;
              u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx; };
struct phdr { u32 type, flags; u64 offset, vaddr, paddr, filesz, memsz, align; };

static int read_at(long fd, u64 at, void *p, u64 n) {
    if (nsi(SYS_LSEEK, fd, (long)at, 0) != (long)at)
        return -1;
    for (u64 done = 0; done < n;) {
        long r = nsi(SYS_READ, fd, (long)((u8 *)p + done), (long)(n - done));
        if (r <= 0)
            return -1;
        done += (u64)r;
    }
    return 0;
}

static u64 load(const char *name) {
    static struct phdr ph[16];
    struct ehdr e;
    long fd = nsi(SYS_OPEN, (long)name, 0, 0);
    if (fd < 0)
        fail("cannot open", name);
    if (read_at(fd, 0, &e, sizeof e) || differ4(e.ident, "\177ELF") || e.ident[4] != 2 ||
        e.type != 2 || e.machine != 62 || e.phentsize != sizeof ph[0] || !e.phnum || e.phnum > 16 ||
        read_at(fd, e.phoff, ph, e.phnum * sizeof ph[0]))
        fail("not a static 64-bit ELF program", name);
    u64 most = nsi(SYS_LSEEK, fd, 0, 2);
    int runs = 0;
    for (int k = 0; k < e.phnum; k++) {
        const struct phdr *p = ph + k;
        if (p->type == 2 || p->type == 3)        /* dynamic, interpreter */
            fail("not a static 64-bit ELF program", name);
        if (p->type != 1 || !p->memsz)
            continue;
        if (p->paddr < LOW || p->paddr > g_bytes || p->memsz > g_bytes - p->paddr ||
            p->filesz > p->memsz || p->offset > most || p->filesz > most - p->offset)
            fail("a segment is outside the memory or the file", name);      /* VM7 */
        for (int j = 0; j < k; j++)
            if (ph[j].type == 1 && ph[j].paddr < p->paddr + p->memsz && p->paddr < ph[j].paddr + ph[j].memsz)
                fail("two segments overlap", name);
        runs |= e.entry >= p->paddr && e.entry - p->paddr < p->filesz;
        for (u64 done = 0; done < p->filesz;) {
            u64 n = p->filesz - done < BUF ? p->filesz - done : BUF;
            if (read_at(fd, p->offset + done, g_io.b, n) || copy(VM_WRITE, p->paddr + done, g_io.b, n))
                fail("cannot load", name);
            done += n;
        }
    }
    if (!runs)
        fail("the entry point is in no segment", name);
    nsi(SYS_CLOSE, fd, 0, 0);
    return e.entry;
}

/* 64-bit mode, the memory mapped one to one, a flat code and data segment. */
static void start_state(u64 entry) {
    u64 t[4][512];
    memset(t, 0, sizeof t);
    t[0][0] = 0x2007;
    t[1][0] = 0x3007;
    for (u64 k = 0; k << 21 < g_bytes; k++)
        t[2][k] = k << 21 | 0x87;
    t[3][1] = 0x00AF9B000000FFFFul;
    t[3][2] = 0x00CF93000000FFFFul;
    struct vm_state s;
    if (copy(VM_WRITE, 0x1000, t, sizeof t) || vm(VM_GET, &s, 0))
        fail("no memory for the guest", "");
    const struct vm_seg data = { 0x10, 0xC93, 0xFFFFFFFF, 0 };
    s.cs = (struct vm_seg){ 0x08, 0xA9B, 0xFFFFFFFF, 0 };
    s.ds = s.es = s.fs = s.gs = s.ss = data;
    s.gdt.base = 0x4000;
    s.gdt.limit = 23;
    s.idt.base = s.idt.limit = 0;
    s.cr0 = 0x80000013;                          /* PG, ET, MP, PE */
    s.cr3 = 0x1000;
    s.cr4 = 0x620;                               /* PAE, SSE */
    s.efer = 0x500;                              /* LME, LMA */
    s.rip = entry;
    s.rflags = 2;
    s.gpr[4] = LOW - 8;                          /* as after a call */
    s.gpr[7] = g_bytes;
    if (vm(VM_SET, &s, 0))
        fail("no memory for the guest", "");
}

/* ---- the file ---- */
/* The names with the endings .SAV and .TMP. */
static void names(const char *from) {
    u64 n = strlen(from), dot = n;
    for (u64 k = n; k && from[k - 1] != '/'; k--)
        if (from[k - 1] == '.') {
            dot = k - 1;
            break;
        }
    if (dot + 5 > PATH)
        fail("the name is too long", from);
    memcpy(g_save, from, dot);
    memcpy(g_save + dot, ".SAV", 5);
    memcpy(g_tmp, from, dot);
    memcpy(g_tmp + dot, ".TMP", 5);
}

/* The page at `at` is in g_page. 1 if it has to be in the file. */
static int page_needed(u64 at) {
    if (copy(VM_READ, at, g_page, PAGE) != 1)
        return 0;
    for (u32 k = 0; k < PAGE; k += 8) {
        u64 w;
        memcpy(&w, g_page + k, 8);
        if (w)
            return 1;
    }
    return 0;
}

static int save(void) {
    struct head *h = &g_head;
    memset(h, 0, sizeof *h);
    memcpy(h->magic, MAGIC, 8);
    h->version = 1;
    h->size = sizeof *h;
    h->bytes = g_bytes;
    cpu_words(&h->cpu);
    if (vm(VM_GET, &h->state, 0))
        return -1;
    h->dev = g_dev;                                                          /* VM1 */
    for (u64 at = 0; at < g_bytes; at += PAGE)
        h->pages += (u64)page_needed(at);
    long fd = nsi(SYS_OPEN, (long)g_tmp, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0)
        return -1;
    io_start(fd);
    io_put(h, sizeof *h);
    for (u64 at = 0; at < g_bytes && !g_io.bad; at += PAGE)
        if (page_needed(at)) {
            io_put(&at, 8);
            io_put(g_page, PAGE);
        }
    u32 crc = ~g_io.crc;
    io_put(&crc, 4);
    io_flush();
    int bad = g_io.bad || nsi(SYS_FSYNC, fd, 0, 0) != 0;
    bad |= nsi(SYS_CLOSE, fd, 0, 0) != 0;
    if (bad || nsi(SYS_RENAME, (long)g_tmp, (long)g_save, 0) != 0) {
        nsi(SYS_UNLINK, (long)g_tmp, 0, 0);
        return -1;
    }
    nsi(SYS_SYNC, 0, 0, 0);
    printf("vmm: saved %s, %lu pages of %lu\n", g_save, h->pages, g_bytes / PAGE);
    return 0;
}

static void restore(const char *name) {
    struct head *h = &g_head;
    long fd = nsi(SYS_OPEN, (long)name, 0, 0);
    if (fd < 0)
        fail("cannot open", name);
    io_start(fd);
    if (io_get(h, sizeof *h) || differ4(h->magic, MAGIC) || differ4(h->magic + 4, MAGIC + 4) ||
        h->version != 1 || h->size != sizeof *h || !h->bytes || h->bytes & 0xFFFFF ||
        h->bytes >> 20 > VM_MAX_MIB || h->pages > h->bytes / PAGE ||
        h->dev.head - h->dev.tail > RING - 1 || h->dev.timer_ms > 60000)
        fail("not a saved guest", name);
    if (!cpu_enough(&h->cpu))                                                /* VM6 */
        fail("saved on another kind of processor", name);
    create(h->bytes);
    u64 at, next = 0;
    for (u64 k = 0; k < h->pages; k++) {
        if (io_get(&at, 8) || io_get(g_page, PAGE))
            fail("the file is damaged", name);
        if (at % PAGE || at < next || at >= h->bytes)                        /* VM5 */
            fail("the file is damaged", name);
        next = at + PAGE;
        if (copy(VM_WRITE, at, g_page, PAGE))
            fail("no memory for the guest", "");
    }
    u32 want = ~g_io.crc, crc;
    u8 more;
    if (io_get(&crc, 4) || crc != want || !io_get(&more, 1))                 /* VM4 */
        fail("the file is damaged", name);
    nsi(SYS_CLOSE, fd, 0, 0);
    if (vm(VM_SET, &h->state, 0))
        fail("no memory for the guest", "");
    g_dev = h->dev;
    printf("vmm: goes on with %s\n", name);
}

/* ---- the devices ---- */
static u8 g_out[256];
static u32 g_outs;
static void out_flush(void) {
    if (g_outs)
        nsi(SYS_WRITE, 1, (long)g_out, g_outs);
    g_outs = 0;
}
static void out_byte(u8 c) {
    g_out[g_outs++] = c;
    if (c == '\n' || g_outs == sizeof g_out)
        out_flush();
}

static u32 typed(void) { return __atomic_load_n(&g_dev.head, __ATOMIC_ACQUIRE) - g_dev.tail; }

static u32 uart_in(u32 reg, int *popped) {
    struct dev *d = &g_dev;
    switch (reg) {
    case 0:
        if (d->uart[LCR] & DLAB)
            return d->divisor[0];
        if (!typed())
            return 0;
        *popped = 1;
        u8 c = d->rx[d->tail % RING];
        __atomic_store_n(&d->tail, d->tail + 1, __ATOMIC_RELEASE);
        d->rx_irq = typed() != 0;
        return c;
    case IER: return d->uart[LCR] & DLAB ? d->divisor[1] : d->uart[IER];
    case 2:   return d->uart[IER] & 1 && typed() ? 0x04 : 0x01;
    case 5:   return 0x60 | (typed() != 0);      /* always ready to send */
    case 6:   return 0xB0;                       /* the other side is there */
    default:  return d->uart[reg];
    }
}
static void uart_out(u32 reg, u8 v) {
    struct dev *d = &g_dev;
    if (reg < 2 && d->uart[LCR] & DLAB) {
        d->divisor[reg] = v;
    } else if (reg == 0) {
        out_byte(v);
    } else if (reg == IER) {
        d->uart[IER] = v & 15;
        d->rx_irq = typed() != 0;
    } else if (reg != 5 && reg != 6) {
        d->uart[reg] = v;
    }
}

/* What is typed, byte by byte. It ends with Ctrl-] s or q, or the process. */
__attribute__((force_align_arg_pointer)) static void reader(long arg) {
    u8 b[64];
    int esc = 0;
    long r;
    (void)arg;
    while ((r = nsi(SYS_READ, 0, (long)b, sizeof b)) > 0 || r == E_INTR)
        for (long k = 0; k < r; k++) {
            if (!esc && b[k] == ESCAPE) {
                esc = 1;
                continue;
            }
            if (esc && (b[k] == 's' || b[k] == 'q')) {
                g_key = b[k];
                nsi(SYS_THREAD_EXIT, 0, 0, 0);
            }
            if (!esc || b[k] == ESCAPE) {
                u32 head = g_dev.head;
                /* One place stays free: see `popped` in run(). */
                while (head - __atomic_load_n(&g_dev.tail, __ATOMIC_ACQUIRE) >= RING - 1)
                    nap(10);
                g_dev.rx[head % RING] = b[k];
                __atomic_store_n(&g_dev.head, head + 1, __ATOMIC_RELEASE);
            }
            esc = 0;
        }
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
}

/* ---- the loop ---- */
__attribute__((noreturn)) static void stop(void) {
    int code = 0;
    out_flush();
    if (g_key == 's' && save()) {
        printf("vmm: cannot save to %s\n", g_save);
        code = OWN_ERROR;
    }
    printf("vmm: stopped\n");
    leave(code);
}

__attribute__((noreturn)) static void run(void) {
    struct dev *d = &g_dev;
    struct vm_run r = { .irq = -1 };
    struct vm_state s;
    u32 seen = d->head;
    int popped = 0;                              /* the answer took a typed byte along */
    vm(VM_GET, &s, 0);
    int waiting = (int)s.irq;                    /* the vector that is not delivered yet */
    u64 tick = now_ms() + d->timer_ms;
    for (;;) {
        if (g_key) {
            if (popped)                          /* the guest will ask for it again */
                d->tail--;
            stop();
        }
        u64 now = now_ms();
        if (d->timer_ms && now >= tick) {
            d->due = waiting != TICK;
            tick += d->timer_ms;
            if (tick <= now)
                tick = now + d->timer_ms;
        }
        u32 head = __atomic_load_n(&d->head, __ATOMIC_ACQUIRE);
        if (head != seen)
            d->rx_irq = 1;
        seen = head;
        r.irq = -1;
        if (!waiting && d->rx_irq && d->uart[IER] & 1) {
            r.irq = INPUT;
            d->rx_irq = 0;
        } else if (!waiting && d->due) {
            r.irq = TICK;
            d->due = 0;
        }
        u64 left = d->timer_ms && tick - now < 10 ? tick - now : 10;
        if (d->halted && !waiting && r.irq < 0) {
            nap((u32)left);
            continue;
        }
        if (r.irq >= 0)
            waiting = r.irq;
        d->halted = 0;
        r.ms = left ? (u32)left : 1;
        long rc = vm(VM_RUN, &r, 0);
        popped = 0;
        r.answer = 0;
        if (rc == E_INTR)
            continue;
        if (rc)
            fail("no memory for the guest", "");
        if (!r.waiting)
            waiting = 0;
        switch (r.why) {
        case VM_X_TIME:
            out_flush();
            break;
        case VM_X_HLT:
            out_flush();
            vm(VM_GET, &s, 0);
            if (!(s.rflags & 0x200))
                fail("the guest halted with interrupts off", "");
            d->halted = 1;
            break;
        case VM_X_IO:
            if (r.in) {
                r.answer = ~0u;
                if (r.port - UART < 8u)
                    r.answer = ~0xFFu | uart_in(r.port - UART, &popped);
            } else if (r.port - UART < 8u) {
                uart_out(r.port - UART, (u8)r.data);
            } else if (r.port == P_TIMER && r.size == 4) {
                d->timer_ms = r.data > 60000 ? 60000 : r.data;
                d->due = 0;
                tick = now_ms() + d->timer_ms;
            } else if (r.port == P_DONE && r.size == 4) {
                out_flush();
                leave((int)(r.data & 255));
            }
            break;
        default:
            out_flush();
            vm(VM_GET, &s, 0);
            printf("vmm: the guest ended: %s, address %lx, code %lx, at %lx\n",
                   r.why == VM_X_MEM ? "memory that it does not have" :
                   r.why == VM_X_SHUTDOWN ? "a triple fault" :
                   r.code == VM_F_CR0 ? "this processor cannot run it without paging" :
                   "something that is not supported", r.addr, r.code, s.rip);
            leave(OWN_ERROR);
        }
    }
}

int main(int argc, char **argv) {
    static int alive;
    if (argc == 3 && !strcmp(argv[1], "-r")) {
        names(argv[2]);
        restore(argv[2]);
    } else if (argc == 2 || argc == 3) {
        u64 mib = argc == 3 ? 0 : 32;
        for (const char *p = argc == 3 ? argv[2] : ""; *p; p++)
            mib = *p < '0' || *p > '9' || mib > VM_MAX_MIB ? VM_MAX_MIB + 1 : mib * 10 + (u64)(*p - '0');
        if (!mib || mib > VM_MAX_MIB)
            fail("the memory is 1 to 128 MiB", "");
        names(argv[1]);
        create(mib << 20);
        start_state(load(argv[1]));
    } else {
        printf("usage: run /VMM.ELF <guest.elf> [MiB]\n       run /VMM.ELF -r <file.SAV>\n");
        leave(OWN_ERROR);
    }
    printf("vmm: Ctrl-] s saves and stops, Ctrl-] q stops\n");
    fflush(stdout);
    if (nsi6(SYS_THREAD_CREATE, (long)reader, (long)(g_stack + sizeof g_stack), 0, 0, (long)&alive) <= 0)
        fail("no memory for the guest", "");
    run();
}
