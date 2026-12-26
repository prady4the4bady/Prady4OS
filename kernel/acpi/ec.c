/* kernel/acpi/ec.c -- DDR-1244 section 4: the embedded controller, ACPI 6 chapter
 * 12, by polling. On the interpreter's thread. */
#include "acpi_os.h"
#include "errno.h"
#include "io.h"
#include "vdso_page.h"

#define OBF     1u                      /* a byte for us */
#define IBF     2u                      /* our last byte has not been read */
#define RD_EC   0x80
#define WR_EC   0x81
#define WAIT_NS 500000000ull
#define SPIN_NS 1000000ull

static uint16_t g_data, g_cmd;
static int g_lock;

int ec_present(void) { return g_cmd != 0; }

static int ec_wait(uint8_t mask, uint8_t want) {
    for (uint64_t t0 = ktime_mono_ns(), t; ; ) {
        uint8_t st = inb(g_cmd);
        if (st == 0xFF)
            return -ENODEV;
        if ((st & mask) == want)
            return 0;
        t = ktime_mono_ns() - t0;
        if (t > WAIT_NS)
            return -ETIMEDOUT;
        if (t > SPIN_NS)
            acpi_wait_ms(1);
        else
            io_wait();
    }
}

static int transfer(uint8_t at, uint64_t *v, int wr) {
    if (ec_wait(IBF, 0))
        return -EIO;
    for (int i = 0; i < 256 && (inb(g_cmd) & OBF); i++)
        (void)inb(g_data);                          /* the answer to a question given up */
    outb(g_cmd, wr ? WR_EC : RD_EC);
    if (ec_wait(IBF, 0))
        return -EIO;
    outb(g_data, at);
    if (wr) {
        if (ec_wait(IBF, 0))
            return -EIO;
        outb(g_data, (uint8_t)*v);
        return ec_wait(IBF, 0) ? -EIO : 0;
    }
    if (ec_wait(OBF, OBF))
        return -EIO;
    *v = inb(g_data);
    return 0;
}

int ec_rw(uint64_t at, uint64_t *v, int wr) {
    if (!g_cmd || at > 0xFF)
        return -ENODEV;
    int r = g_lock ? aml_os_lock(1) : 0;
    if (r)
        return r;
    r = transfer((uint8_t)at, v, wr);
    if (g_lock)
        (void)aml_os_lock(0);
    return r;
}

/* The first controller. _CRS: its data port, then its command port. */
void ec_find(struct aml_node *dev) {
    struct aml_obj *o = 0;
    struct aml_node *n;
    uint32_t sta, found = 0;
    uint16_t port[2];
    uint64_t v = 0;
    if (g_cmd || !aml_is(dev, "PNP0C09") || acpi_sta(dev, &sta) || !(sta & 1))
        return;
    if ((n = aml_child(dev, "_CRS")) && !aml_call(n, 0, 0, &o) && o && o->type == AML_BUF)
        for (uint32_t i = 0; i < o->s.len && found < 2; ) {
            const uint8_t *r = o->s.p + i;
            uint32_t left = o->s.len - i, len = r[0] & 0x80 ? 3 : 1u + (r[0] & 7);
            if (r[0] & 0x80 && left >= 3)
                len += r[1] | (uint32_t)r[2] << 8;
            if (len > left)
                break;
            if (r[0] == 0x47 || r[0] == 0x4B)       /* I/O ports; at fixed ones */
                port[found++] = (uint16_t)(r[r[0] == 0x47 ? 2 : 1] | r[r[0] == 0x47 ? 3 : 2] << 8);
            i += len;
        }
    aml_drop(o);
    if (found < 2 || !port[0] || !port[1])
        return;
    o = 0;
    if ((n = aml_child(dev, "_GLK")) && !aml_call(n, 0, 0, &o) && !aml_int(o, &v))
        g_lock = v != 0;
    aml_drop(o);
    g_data = port[0];
    g_cmd = port[1];
    if ((n = aml_child(dev, "_REG")) && aml_call(n, (const uint64_t[]){ 3, 1 }, 2, 0))
        aml_errors++;
}
