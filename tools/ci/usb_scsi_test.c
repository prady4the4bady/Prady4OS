/* DDR-1235 section 14.3, arms C1 to C3: the bytes that a USB disk gets and sends, on
 * the build host. The expected ones are written down from the standards: Bulk-Only
 * Transport 1.0, SPC-4 and SBC-3. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "usb_scsi.h"

static int bad;
#define CHECK(name, ok) do { if (!(ok)) { printf("[usbstorage] %s FAIL\n", name); bad = 1; } } while (0)

/* Each input ends at the end of a page: a read behind it ends the test. */
static uint8_t *page_end;
static const uint8_t *at_end(const uint8_t *b, uint32_t n) {
    if (n) memcpy(page_end - n, b, n);
    return page_end - n;
}

static void c1(void) {
    static const struct { const char *name; struct usb_cmd c; uint8_t b[USB_CBW_LEN]; } t[] = {
        { "C1 ready", { .op = SCSI_READY },
          { 'U', 'S', 'B', 'C', 0x44, 0x33, 0x22, 0x11, 0, 0, 0, 0, 0x00, 0, 6, 0x00 } },
        { "C1 sense", { .op = SCSI_SENSE, .len = 18 },
          { 'U', 'S', 'B', 'C', 0x44, 0x33, 0x22, 0x11, 18, 0, 0, 0, 0x80, 0, 6, 0x03, 0, 0, 0, 18 } },
        { "C1 inquiry", { .op = SCSI_INQUIRY, .len = 36 },
          { 'U', 'S', 'B', 'C', 0x44, 0x33, 0x22, 0x11, 36, 0, 0, 0, 0x80, 0, 6, 0x12, 0, 0, 0, 36 } },
        { "C1 capacity", { .op = SCSI_CAPACITY, .len = 8 },
          { 'U', 'S', 'B', 'C', 0x44, 0x33, 0x22, 0x11, 8, 0, 0, 0, 0x80, 0, 10, 0x25 } },
        { "C1 read", { .op = SCSI_READ, .lba = 0x01020304, .sectors = 64, .len = 32768 },
          { 'U', 'S', 'B', 'C', 0x44, 0x33, 0x22, 0x11, 0, 0x80, 0, 0, 0x80, 0, 10,
            0x28, 0, 1, 2, 3, 4, 0, 0, 64, 0 } },
        { "C1 write", { .op = SCSI_WRITE, .out = 1, .lba = 0xFFFFFFFE, .sectors = 0x0102, .len = 0x20400 },
          { 'U', 'S', 'B', 'C', 0x44, 0x33, 0x22, 0x11, 0, 0x04, 2, 0, 0x00, 0, 10,
            0x2A, 0, 0xFF, 0xFF, 0xFF, 0xFE, 0, 1, 2, 0 } },
        { "C1 flush", { .op = SCSI_FLUSH },
          { 'U', 'S', 'B', 'C', 0x44, 0x33, 0x22, 0x11, 0, 0, 0, 0, 0x00, 0, 10, 0x35 } },
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        uint8_t b[USB_CBW_LEN];
        memset(b, 0xEE, sizeof b);
        usb_cbw(b, 0x11223344, &t[i].c);
        CHECK(t[i].name, !memcmp(b, t[i].b, sizeof b));
    }
}

static int csw(const uint8_t *b, uint32_t n, uint32_t len, uint32_t *rest) {
    *rest = 77;
    return usb_csw(at_end(b, n), n, 0x11223344, len, rest);
}
static void c2(void) {
    static const uint8_t good[] = { 'U', 'S', 'B', 'S', 0x44, 0x33, 0x22, 0x11, 0, 2, 0, 0, 0 };
    uint8_t b[sizeof good];
    uint32_t rest;
    CHECK("C2 done", csw(good, 13, 512, &rest) == 0 && rest == 512);
    CHECK("C2 rest", csw(good, 13, 511, &rest) == -1);
    for (uint32_t n = 0; n < 13; n++)
        CHECK("C2 short", csw(good, n, 512, &rest) == -1);
    memcpy(b, good, sizeof b);
    b[12] = 1;
    CHECK("C2 refused", csw(b, 13, 512, &rest) == 1 && rest == 512);
    for (int v = 2; v < 256; v++) {
        b[12] = (uint8_t)v;
        CHECK("C2 status", csw(b, 13, 512, &rest) == -1);
    }
    for (int i = 0; i < 8; i++) {                /* signature and tag, every byte of them */
        memcpy(b, good, sizeof b);
        b[i] ^= 0x10;
        CHECK(i < 4 ? "C2 signature" : "C2 tag", csw(b, 13, 512, &rest) == -1);
    }
}

static void c3(void) {
    static const uint8_t disk[5] = { 0, 0x80, 6, 2, 31 }, cd[5] = { 5, 0x80, 5, 2, 31 };
    static const uint8_t none[5] = { 0x7F, 0, 0, 0, 31 }, gone[5] = { 0x20, 0, 6, 2, 31 };
    CHECK("C3 disk", usb_disk_kind(at_end(disk, 5), 5) == 0);
    CHECK("C3 cd", usb_disk_kind(at_end(cd, 5), 5) == -USB_BAD_DISK);
    CHECK("C3 no unit", usb_disk_kind(at_end(none, 5), 5) == -USB_BAD_DISK);
    CHECK("C3 unit away", usb_disk_kind(at_end(gone, 5), 5) == -USB_BAD_DISK);
    for (uint32_t n = 0; n < 5; n++)
        CHECK("C3 short inquiry", usb_disk_kind(at_end(disk, n), n) == -USB_BAD_DISK);

    static const uint8_t cap[8] = { 0x00, 0x1D, 0x4B, 0xFF, 0, 0, 2, 0 };
    static const uint8_t cap4k[8] = { 0x00, 0x1D, 0x4B, 0xFF, 0, 0, 0x10, 0 };
    static const uint8_t big[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 2, 0 };
    static const uint8_t most[8] = { 0xFF, 0xFF, 0xFF, 0xFE, 0, 0, 2, 0 };
    uint32_t n = 0;
    CHECK("C3 capacity", usb_capacity(at_end(cap, 8), 8, &n) == 0 && n == 1920000);
    CHECK("C3 most", usb_capacity(at_end(most, 8), 8, &n) == 0 && n == 0xFFFFFFFF);
    CHECK("C3 4096", usb_capacity(at_end(cap4k, 8), 8, &n) == -USB_BAD_CAPACITY);
    CHECK("C3 2^32", usb_capacity(at_end(big, 8), 8, &n) == -USB_BAD_CAPACITY);
    for (uint32_t k = 0; k < 8; k++)
        CHECK("C3 short capacity", usb_capacity(at_end(cap, k), k, &n) == -USB_BAD_CAPACITY);

    /* 0x70 is the fixed format, 0x72 the one with descriptors; the lowest bit of
     * either says that the error is an older one. */
    static const uint8_t fixed[18] = { 0xF0, 0, 0xE3, 0, 0, 0, 16, 10, 0, 0, 0, 0, 0x11, 4 };
    static const uint8_t descr[8] = { 0x72, 0x06, 0x29, 0, 0, 0, 0, 0 };
    static const uint8_t vendor[18] = { 0x7F, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6 };
    uint8_t old[18];
    CHECK("C3 fixed", usb_sense(at_end(fixed, 18), 18) == 0x311);
    memcpy(old, fixed, sizeof old);
    old[0] = 0x71;
    CHECK("C3 older", usb_sense(at_end(old, 18), 18) == 0x311);
    CHECK("C3 fixed 13", usb_sense(at_end(fixed, 13), 13) == 0x311);
    for (uint32_t k = 0; k < 13; k++)
        CHECK("C3 fixed cut", usb_sense(at_end(fixed, k), k) == (k > 2 ? 0x300 : 0));
    CHECK("C3 descriptors", usb_sense(at_end(descr, 8), 8) == 0x629);
    for (uint32_t k = 0; k < 3; k++)
        CHECK("C3 descriptors cut", usb_sense(at_end(descr, k), k) == (k > 1 ? 0x600 : 0));
    CHECK("C3 vendor", usb_sense(at_end(vendor, 18), 18) == 0);
}

int main(void) {
    long size = sysconf(_SC_PAGESIZE);
    uint8_t *p = mmap(0, 2 * (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + size, (size_t)size, PROT_NONE)) {
        puts("[usbstorage] pages FAIL");
        return 1;
    }
    page_end = p + size;
    c1();
    c2();
    c3();
    if (!bad) puts("[usbstorage] C1 to C3 ok");
    return bad;
}
