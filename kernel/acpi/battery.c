/* kernel/acpi/battery.c -- DDR-1244 section 5: batteries and mains, ACPI 6 chapter
 * 10. On the interpreter's thread. */
#include "acpi_os.h"
#include "errno.h"
#include "string.h"

#define MAX     4
#define UNKNOWN 0xFFFFFFFFu

static struct aml_node *g_bat[MAX], *g_ac[MAX];
unsigned g_batteries, g_mains;

void battery_find(struct aml_node *dev) {
    if (g_batteries < MAX && aml_is(dev, "PNP0C0A"))
        g_bat[g_batteries++] = dev;
    if (g_mains < MAX && aml_is(dev, "ACPI0003"))
        g_ac[g_mains++] = dev;
}

/* Integers from..from+n-1 of the package that the method gives. */
static int numbers(struct aml_node *dev, const char *method, uint32_t from, uint32_t *v, uint32_t n) {
    struct aml_obj *o = 0;
    int r = aml_call(aml_child(dev, method), 0, 0, &o);
    if (!r && (!o || o->type != AML_PKG || o->pkg.n < from + n))
        r = -EIO;
    for (uint32_t i = 0; !r && i < n; i++) {
        struct aml_obj *e = aml_at(o, from + i);
        uint64_t x = 0;
        r = e && e->type == AML_INT ? aml_int(e, &x) : -EIO;
        v[i] = (uint32_t)x;
        aml_drop(e);
    }
    aml_drop(o);
    return r;
}

static uint32_t mains(void) {
    uint32_t got = 2;
    for (unsigned i = 0; i < g_mains; i++) {
        struct aml_obj *o = 0;
        uint64_t v;
        if (!aml_call(aml_child(g_ac[i], "_PSR"), 0, 0, &o) && !aml_int(o, &v) && got != 1)
            got = v != 0;
        aml_drop(o);
    }
    return got;
}

int battery_read(unsigned long n, struct battery_info *b) {
    uint32_t sta, fixed[5], now[4];         /* unit, design, full, technology, voltage */
    memset(b, 0, sizeof *b);
    b->percent = 255;
    b->minutes = b->rate = b->left = b->full = b->design = b->millivolt = UNKNOWN;
    if (n >= g_batteries)
        return -ENODEV;
    b->mains = mains();
    if (acpi_sta(g_bat[n], &sta))
        return -EIO;
    if (!(sta & 0x10) && aml_child(g_bat[n], "_STA"))    /* without: one that cannot be taken out */
        return 0;
    b->present = 1;
    int r = aml_child(g_bat[n], "_BIX") ? numbers(g_bat[n], "_BIX", 1, fixed, 5)
                                        : numbers(g_bat[n], "_BIF", 0, fixed, 5);
    if (r || numbers(g_bat[n], "_BST", 0, now, 4))  /* state, rate, left, voltage */
        return -EIO;
    b->unit = fixed[0];
    b->design = fixed[1];
    b->full = fixed[2];
    b->state = now[0] & 7;
    b->rate = now[1];
    b->left = now[2];
    b->millivolt = now[3];
    uint64_t all = b->full != UNKNOWN && b->full ? b->full : b->design != UNKNOWN ? b->design : 0;
    if (b->left == UNKNOWN || !all)
        return 0;
    b->percent = b->left >= all ? 100 : (unsigned)(b->left * 100ull / all);
    if (b->rate == UNKNOWN || !b->rate || !(b->state & 3))
        return 0;
    uint64_t rest = b->state & 1 ? b->left : b->left < all ? all - b->left : 0;
    uint64_t min = rest * 60 / b->rate;
    b->minutes = min < UNKNOWN ? (unsigned)min : UNKNOWN;
    return 0;
}
