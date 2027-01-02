/* kernel/drivers/gpu/display.c -- see display.h, DDR-1142, and DDR-1281 for a PC without UEFI. */
#include "display.h"
#include "power.h"
#include "virtio_gpu.h"
#include "vga.h"
#include "boot_info.h"
#include "console.h"
#include "vmm.h"
#include "fwcfg.h"
#include "errno.h"

/* Kernel VA window for the GOP framebuffer: a PML4 slot of its own beside the
 * ECAM (0xFFFFC0..), virtio BAR (0xFFFFD0..) and NVMe (0xFFFFD2..) windows. */
#define GOP_VBASE 0xFFFFD40000000000ull

/* Refuse geometry no real mode has; a block that passes magic+check but claims
 * a 1,000,000-pixel-wide panel is still not something to map. */
#define GOP_MAX_DIM 8192u

static struct boot_fb g_boot;          /* copied verbatim from 0x4FE0 */
static int      g_boot_state;          /* 0 none, 1 valid, 2 check failed */
static int      g_gop_used;
static uint8_t *g_gop_kva;             /* first pixel, kernel VA */
static uint64_t g_gop_phys;            /* first pixel, physical */

void display_capture_boot(void) {
    const struct boot_fb *src = (const struct boot_fb *)(uintptr_t)BOOT_FB_PHYS;
    g_boot = *src;
    if (g_boot.magic != BOOT_FB_MAGIC) {
        g_boot_state = 0;
        return;
    }
    uint32_t chk = g_boot.magic ^ g_boot.format ^ (uint32_t)g_boot.base ^
                   (uint32_t)(g_boot.base >> 32) ^ g_boot.width ^
                   g_boot.height ^ g_boot.stride_px;
    g_boot_state = (chk == g_boot.check) ? 1 : 2;
}

static int gop_geometry_sane(void) {
    return g_boot.width && g_boot.height &&
           g_boot.width <= GOP_MAX_DIM && g_boot.height <= GOP_MAX_DIM &&
           g_boot.stride_px >= g_boot.width && g_boot.stride_px <= GOP_MAX_DIM &&
           g_boot.base != 0;
}

/* Four quadrants, four colours, in the BGRX byte order the scanout reads. The
 * gate compares each quadrant centre against a QMP screendump -- what the
 * device is showing, not what this CPU wrote -- so a wrong base, a wrong stride
 * or a mapping that never reached the device all leave the firmware's own
 * screen in the dump. */
static void pattern(const char *what) {
    static const uint32_t q[4] = { 0x00FF0000u, 0x0000FF00u,    /* red, green   */
                                   0x000000FFu, 0x00FFFF00u };  /* blue, yellow */
    uint32_t w = g_boot.width, h = g_boot.height, sp = g_boot.stride_px;
    for (uint32_t y = 0; y < h; y++) {
        volatile uint32_t *row = (volatile uint32_t *)(g_gop_kva + (uint64_t)y * sp * 4u);
        uint32_t qy = (y >= h / 2) ? 2u : 0u;
        for (uint32_t x = 0; x < w; x++)
            row[x] = q[qy + ((x >= w / 2) ? 1u : 0u)];
    }
    kline k;
    kline_init(&k);
    kline_s(&k, "[fb] "); kline_s(&k, what); kline_s(&k, " pattern drawn\r\n");
    kline_emit(&k);
}

/* Map the picture memory that g_boot describes. */
static int fb_map(void) {
    uint64_t off   = g_boot.base & 0xFFFull;
    uint64_t bytes = (uint64_t)g_boot.stride_px * 4u * g_boot.height;
    uint64_t npg   = (off + bytes + 0xFFFull) >> 12;
    uint64_t pbase = g_boot.base & ~0xFFFull;
    for (uint64_t i = 0; i < npg; i++)
        if (vmm_map(GOP_VBASE + (i << 12), pbase + (i << 12), VMM_RW | VMM_NX) != 0)
            return 0;                           /* a partial map is not a display */
    g_gop_kva  = (uint8_t *)(uintptr_t)(GOP_VBASE + off);
    g_gop_phys = g_boot.base;
    return 1;
}

static void fb_say(const char *what) {
    kline k;
    kline_init(&k);                             /* one write: DDR-1055 */
    kline_s(&k, "[fb] ");    kline_s(&k, what);
    kline_s(&k, " ");        kline_d(&k, g_boot.width);
    kline_s(&k, "x");        kline_d(&k, g_boot.height);
    kline_s(&k, " stride="); kline_d(&k, g_boot.stride_px);
    kline_s(&k, " fmt=");    kline_d(&k, g_boot.format);
    kline_s(&k, " base=");   kline_x(&k, g_boot.base);
    kline_s(&k, " used=");   kline_d(&k, (uint64_t)g_gop_used);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}

static int  vga_idle(void) { return 1; }        /* it works on nothing */
static void vga_stop(void) { }
static int  vga_restart(void) { return vga_again(&g_boot); }

/* No UEFI and no GPU: a VGA card that can set a mode by itself (DDR-1281 P1). The
 * gates keep the text screen, because a desktop would draw while they measure. */
static void vga_init(void) {
    if (virtio_gpu_size(0, 0, 0) || (testdisks() && !probe_enabled("vga")))
        return;
    int r = vga_start(&g_boot);
    if (r < 0)
        kputs("[fb] vga refused\r\n");
    if (r <= 0)
        return;
    g_gop_used = fb_map();
    fb_say("vga");
    if (!g_gop_used)
        return;
    power_register(&(const struct power_driver){ "vga", vga_idle, vga_stop, vga_restart });
    if (probe_enabled("vga"))
        pattern("vga");
}

void display_init(void) {
    if (g_boot_state == 0) {
        kputs("[fb] gop none\r\n");
        vga_init();
        return;
    }
    if (g_boot_state == 2) {
        kputs("[fb] gop rejected: check mismatch\r\n");
        return;
    }
    g_gop_used = gop_geometry_sane() &&
                 g_boot.format == BOOT_FB_FMT_BGRX &&
                 !virtio_gpu_size(0, 0, 0) &&     /* virtio-gpu, when present, wins */
                 fb_map();
    if (g_gop_used)
        power_register(&(const struct power_driver){ .name = "gop" });   /* DDR-1243 P2 */
    fb_say("gop");
    if (g_gop_used && probe_enabled("gop"))
        pattern("gop");
}

int display_size(uint32_t *w, uint32_t *h, uint32_t *stride_bytes) {
    if (virtio_gpu_size(w, h, stride_bytes))
        return 1;
    if (!g_gop_used)
        return 0;
    if (w) *w = g_boot.width;
    if (h) *h = g_boot.height;
    if (stride_bytes) *stride_bytes = g_boot.stride_px * 4u;
    return 1;
}

uint64_t display_gop(void) {
    return g_gop_used ? g_gop_phys : 0;
}

int display_rects_ok(const struct disp_rect *r, unsigned n, uint32_t w, uint32_t h) {
    for (unsigned k = 0; k < n; k++)
        if (!r[k].w || !r[k].h || r[k].x >= w || r[k].w > w - r[k].x ||
            r[k].y >= h || r[k].h > h - r[k].y)
            return 0;
    return 1;
}

int display_present(const struct disp_rect *r, unsigned n) {
    if (virtio_gpu_size(0, 0, 0))
        return virtio_gpu_present(r, n);
    if (!g_gop_used)
        return -ENODEV;
    return display_rects_ok(r, n, g_boot.width, g_boot.height) ? 0 : -EINVAL;
}
