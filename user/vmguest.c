/* user/vmguest.c - the guest of smoke-vmm (DDR-1249 section 8.3).
 *
 * Not a program of PRADYOS: it runs in ring 0 of a virtual machine, on the
 * devices of user/vmm.c. At every timer interrupt it checks 4 MiB of memory, one
 * page of which changes each time, and all its XMM registers, and prints a
 * numbered line. A line that is typed comes back in capitals. "exit" ends it. */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;

enum { PAGES = 1024, WORDS = 512, PERIOD = 250, CODE = 42 };
#define MEMORY ((volatile u64 *)0x400000)

struct frame { u64 rip, cs, rflags, rsp, ss; };
struct gate { u16 low, sel, attr, mid; u32 high, zero; };

static struct gate g_idt[34];
static volatile u32 g_ticks, g_head;
static volatile u8 g_typed[256];
static u8 g_in[256] __attribute__((aligned(16))), g_out[256] __attribute__((aligned(16)));

static void outb(u16 p, u8 v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }
static void outl(u16 p, u32 v) { __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"(p)); }
static u8 inb(u16 p) {
    u8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}

static void put(const char *s) {
    for (; *s; s++) {
        while (!(inb(0x3FD) & 0x20)) { }
        outb(0x3F8, (u8)*s);
    }
}
static void number(const char *name, u64 v) {
    char b[24], *p = b + sizeof b - 1;
    *p = 0;
    do
        *--p = (char)('0' + v % 10);
    while (v /= 10);
    put(name);
    put(p);
}

__attribute__((interrupt)) static void on_tick(struct frame *f) {
    (void)f;
    g_ticks++;
}
__attribute__((interrupt)) static void on_input(struct frame *f) {
    (void)f;
    while (inb(0x3FD) & 1)
        g_typed[g_head++ % 256] = inb(0x3F8);
}
static void gate(int n, void (*fn)(struct frame *)) {
    u64 a = (u64)fn;
    g_idt[n] = (struct gate){ (u16)a, 8, 0x8E00, (u16)(a >> 16), (u32)(a >> 32), 0 };
}

/* What the words of a page are after tick `now`: the first is the number of the
 * last tick that was this page's. */
static u64 word(u32 page, u32 k, u32 now) {
    if (k)
        return (u64)(page + 1) * 0x9E3779B97F4A7C15ul ^ k;
    return now < page ? 0 : now - (now - page) % PAGES;
}
static u64 wrong_words(u32 now) {
    u64 bad = 0;
    for (u32 p = 0; p < PAGES; p++)
        for (u32 k = 0; k < WORDS; k++)
            bad += MEMORY[p * WORDS + k] != word(p, k, now);
    return bad;
}

#define EACH(m) m(0) m(1) m(2) m(3) m(4) m(5) m(6) m(7) m(8) m(9) m(10) m(11) m(12) m(13) m(14) m(15)
#define LOAD(n)  "movdqa " #n "*16(%0), %%xmm" #n "\n"
#define STORE(n) "movdqa %%xmm" #n ", " #n "*16(%0)\n"
static u64 wrong_registers(void) {
    u64 bad = 0;
    __asm__ volatile(EACH(STORE) :: "r"(g_out) : "memory");
    for (u32 k = 0; k < sizeof g_in; k++)
        bad += g_in[k] != g_out[k];
    return bad;
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(u64 memory) {
    const struct { u16 limit; u64 base; } __attribute__((packed)) idtr = { sizeof g_idt - 1, (u64)g_idt };
    u32 done = 0, tail = 0, n = 0, lines = 0;
    char line[80];

    for (u32 p = 0; p < PAGES; p++)
        for (u32 k = 0; k < WORDS; k++)
            MEMORY[p * WORDS + k] = word(p, k, 0);
    for (u32 k = 0; k < sizeof g_in; k++)
        g_in[k] = (u8)(k * 37 + 11);
    __asm__ volatile(EACH(LOAD) :: "r"(g_in));
    gate(32, on_tick);
    gate(33, on_input);
    __asm__ volatile("lidt %0" :: "m"(idtr));
    number("[guest] up mib=", memory >> 20);
    put(" .\n");
    outb(0x3F9, 1);
    outl(0x510, PERIOD);
    for (;;) {
        __asm__ volatile("cli");
        if (done == g_ticks && tail == g_head)
            __asm__ volatile("sti; hlt");
        __asm__ volatile("sti");
        while (done != g_ticks) {
            done++;
            MEMORY[done % PAGES * WORDS] = done;
            number("[guest] tick=", done);
            number(" memory=", wrong_words(done));
            number(" registers=", wrong_registers());
            put(" .\n");
        }
        while (tail != g_head) {
            u8 c = g_typed[tail++ % 256];
            if (c != '\n' && c != '\r') {
                if (n < sizeof line - 1)
                    line[n++] = (char)(c >= 'a' && c <= 'z' ? c - 32 : c);
                continue;
            }
            line[n] = 0;
            if (n == 4 && line[0] == 'E' && line[1] == 'X' && line[2] == 'I' && line[3] == 'T')
                outl(0x514, CODE);
            number("[guest] line=", ++lines);
            put(" ");
            put(line);
            put(" .\n");
            n = 0;
        }
    }
}
