/* DDR-1235 section 15.3, arms T1 and T2: where the kernel looks for a volume on a stick,
 * on the build host and with the sanitizers. The disk here is written from the UEFI
 * specification, chapter 5, with a CRC of its own (by table, the kernel's goes bit by bit). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "usb_vol.h"

#define CAP  2048u                      /* sectors of the disk */
#define LIST 2u                         /* where the list of entries begins */

static uint8_t disk[CAP * 512];
static uint64_t cap, unreadable;        /* a sector that cannot be read; 0: none of the GPT's */
static int no_sector0;
static long outside, reads, bad;
static uint8_t *buf;                    /* both as large as the kernel's, so that ASan */
static struct usb_vol *vol;             /* notices a byte too many */

/* What blk_part.c wants from the rest of the kernel. */
struct blk_device *blk_get(unsigned i) { (void)i; return 0; }
unsigned blk_count(void) { return 0; }
void blk_register(struct blk_device *bd) { (void)bd; }

static int rd(struct blk_device *bd, uint64_t lba, void *to, uint32_t n) {
    (void)bd;
    reads++;
    if (!n || lba >= cap || n > cap - lba) {
        outside++;
        return -1;
    }
    if ((no_sector0 && !lba) || (unreadable && lba <= unreadable && unreadable < lba + n))
        return -5;
    memcpy(to, disk + lba * 512, (size_t)n * 512);
    return 0;
}

static void put(uint32_t at, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; i++)
        disk[at + (uint32_t)i] = (uint8_t)(v >> (8 * i));
}
static uint32_t get32(uint32_t at) {
    return (uint32_t)disk[at] | (uint32_t)disk[at + 1] << 8 | (uint32_t)disk[at + 2] << 16 | (uint32_t)disk[at + 3] << 24;
}

static uint32_t crc(const uint8_t *b, uint32_t n) {
    static uint32_t t[256];
    if (!t[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1;
            t[i] = c;
        }
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++)
        c = t[(c ^ b[i]) & 255] ^ c >> 8;
    return ~c;
}

/* The fields of the GPT header, which is sector 1. */
enum { G = 512, HLEN = G + 12, HSUM = G + 16, SELF = G + 24, AT = G + 72, COUNT = G + 80, SIZE = G + 84, LSUM = G + 88 };
#define E(n) (LIST * 512 + 128 * (n))
#define M(n) (446 + 16 * (n))

static const uint8_t BASIC[16] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
static const uint8_t LINUX[16] = { 0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 };
static const uint8_t BOOT[16]  = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };

static void header_sum(void) {
    uint32_t n = get32(HLEN);
    put(HSUM, 0, 4);
    if (n <= 512)
        put(HSUM, crc(disk + G, n), 4);
}
static void sums(void) {
    uint64_t at = get32(AT), n = (uint64_t)get32(COUNT) * get32(SIZE);
    if (!get32(AT + 4) && at * 512 + n <= sizeof disk)
        put(LSUM, crc(disk + at * 512, (uint32_t)n), 4);
    header_sum();
}

static void mbr(int i, int type, uint32_t lba, uint32_t count) {
    memset(disk + M(i), 0, 16);
    disk[M(i) + 4] = (uint8_t)type;
    put(M(i) + 8, lba, 4);
    put(M(i) + 12, count, 4);
}
static void entry(int i, const uint8_t *type, uint64_t first, uint64_t last) {
    memset(disk + E(i), 0, 128);
    memcpy(disk + E(i), type, 16);
    disk[E(i) + 16] = (uint8_t)(i + 1);
    put(E(i) + 32, first, 8);
    put(E(i) + 40, last, 8);
}

/* A GPT with a Linux partition, a volume, a boot partition and another volume. */
static void fresh(void) {
    memset(disk, 0, sizeof disk);
    disk[510] = 0x55, disk[511] = 0xAA;
    mbr(0, 0xEE, 1, 0xFFFFFFFFu);       /* as some tools write it */
    memcpy(disk + G, "EFI PART", 8);
    put(G + 8, 0x00010000, 4);
    put(HLEN, 92, 4);
    put(SELF, 1, 8);
    put(G + 32, CAP - 1, 8);
    put(G + 40, 34, 8);
    put(G + 48, CAP - 34, 8);
    put(AT, LIST, 8);
    put(COUNT, 128, 4);
    put(SIZE, 128, 4);
    entry(0, LINUX, 40, 63);
    entry(1, BASIC, 64, 127);
    entry(2, BOOT, 128, 191);
    entry(3, BASIC, 200, 299);
    sums();
    cap = CAP, unreadable = 0, no_sector0 = 0;
}

static uint32_t look(void) {
    struct blk_device bd = { .name = "test", .capacity_sectors = cap, .read = rd };
    return usb_vols(&bd, buf, vol);
}

/* want: "from:lba+sectors" for each place, separated by spaces. */
static void is(const char *name, const char *want) {
    char got[400] = "", one[64];
    uint32_t n = look();
    for (uint32_t i = 0; i < n && i < 8; i++) {
        snprintf(one, sizeof one, "%s%s:%llu+%llu", i ? " " : "", vol[i].from, (unsigned long long)vol[i].lba,
                 (unsigned long long)vol[i].sectors);
        strcat(got, one);
    }
    if (n > 8 || strcmp(got, want)) {
        printf("[usbfat] T1 FAIL %s: n=%u %s, not %s\n", name, n, got, want);
        bad++;
    }
}
#define ALL  "gpt:64+64 gpt:200+100 disk:0+2048"
#define NONE "disk:0+2048"

/* One field gets another value. sum: the checksums are made right again. */
static void field(const char *name, uint32_t at, uint64_t v, int bytes, int sum, const char *want) {
    fresh();
    put(at, v, bytes);
    if (sum)
        sums();
    is(name, want);
}

static void t1(void) {
    fresh();
    is("the right one", ALL);
    field("signature", G, 'e', 1, 1, NONE);
    field("header checksum", HSUM, 0x12345678, 4, 0, NONE);
    field("list checksum", LSUM, 0x12345678, 4, 0, NONE);
    fresh();
    put(LSUM, 0x12345678, 4);
    header_sum();
    is("list checksum, header right", NONE);
    field("a byte of the last entry", E(127) + 127, 1, 1, 0, NONE);
    fresh();
    disk[G + 95] = 7;                   /* behind the header's own length */
    is("a byte behind the header", ALL);
    field("header of 91 bytes", HLEN, 91, 4, 1, NONE);
    field("header of 512 bytes", HLEN, 512, 4, 1, ALL);
    field("header of 513 bytes", HLEN, 513, 4, 1, NONE);
    field("header of 4 GB", HLEN, 0xFFFFFFFFu, 4, 1, NONE);
    field("the second copy", SELF, 2, 8, 1, NONE);
    field("list in sector 0", AT, 0, 8, 1, NONE);
    field("list in sector 1", AT, 1, 8, 1, NONE);
    field("list ends past the disk", AT, CAP - 31, 8, 1, NONE);
    field("list begins past the disk", AT, CAP, 8, 1, NONE);
    field("list far away", AT, 1ull << 63, 8, 1, NONE);
    field("list at the end of 64 bits", AT, ~0ull, 8, 1, NONE);
    field("no entries", COUNT, 0, 4, 1, NONE);
    field("one entry", COUNT, 1, 4, 1, NONE);
    field("two entries", COUNT, 2, 4, 1, "gpt:64+64 disk:0+2048");
    field("four entries", COUNT, 4, 4, 1, ALL);
    field("five entries", COUNT, 5, 4, 1, ALL);
    field("129 entries", COUNT, 129, 4, 1, NONE);
    field("too many entries", COUNT, 0x02000001, 4, 1, NONE);
    field("entries of 64 bytes", SIZE, 64, 4, 1, NONE);
    field("entries of 256 bytes", SIZE, 256, 4, 1, NONE);
    field("entries of 0 bytes", SIZE, 0, 4, 1, NONE);
    field("ends one past the disk", E(3) + 40, CAP, 8, 1, "gpt:64+64 disk:0+2048");
    field("ends far past the disk", E(3) + 40, ~0ull, 8, 1, "gpt:64+64 disk:0+2048");
    field("ends with the disk", E(3) + 40, CAP - 1, 8, 1, "gpt:64+64 gpt:200+1848 disk:0+2048");
    field("ends before it starts", E(3) + 40, 199, 8, 1, "gpt:64+64 disk:0+2048");
    field("one sector", E(3) + 40, 200, 8, 1, "gpt:64+64 gpt:200+1 disk:0+2048");
    field("starts past the disk", E(3) + 32, CAP, 8, 1, "gpt:64+64 disk:0+2048");
    field("another type", E(3) + 15, 0xC8, 1, 1, "gpt:64+64 disk:0+2048");
    fresh();
    memset(disk + E(1), 0, 128);
    sums();
    is("an empty entry", "gpt:200+100 disk:0+2048");
    fresh();
    for (int i = 0; i < 128; i++)
        entry(i, BASIC, 40, 40 + (uint64_t)i);
    sums();
    uint32_t n = look();
    if (n != 129 || vol[127].sectors != 128) {
        printf("[usbfat] T1 FAIL 128 volumes: n=%u\n", n);
        bad++;
    }
    fresh();
    unreadable = 1;
    is("header cannot be read", NONE);
    unreadable = 33;                    /* in the last of the four pieces */
    is("list cannot be read", NONE);

    /* The MBR. */
    fresh();
    mbr(0, 0x83, 40, 20);
    is("no entry for a GPT", NONE);
    fresh();
    mbr(0, 0x83, 40, 20);
    mbr(3, 0xEE, 1, 1);
    is("the entry for the GPT is the last one", ALL);
    fresh();
    mbr(0, 0x0C, 500, 10);
    mbr(1, 0xEE, 1, 0xFFFFFFFFu);
    mbr(2, 0x0B, 600, CAP - 600);
    is("both", "mbr:500+10 mbr:600+1448 gpt:64+64 gpt:200+100 disk:0+2048");
    fresh();
    disk[510] = 0;
    is("no signature in sector 0", NONE);
    fresh();
    mbr(0, 0x0C, 600, CAP - 599);
    mbr(1, 0x06, 500, 10);
    mbr(2, 0x0B, 500, 0);
    mbr(3, 0x0E, 500, 10);
    is("an MBR without a volume", NONE);
    no_sector0 = 1;
    is("sector 0 cannot be read", "");
    for (uint64_t c = 0; c < 40; c++) {         /* small disks: the list needs 34 sectors */
        char want[40];
        fresh();
        cap = c;
        snprintf(want, sizeof want, c ? "disk:0+%llu" : "", (unsigned long long)c);
        is("a small disk", want);
    }
    if (outside) {
        printf("[usbfat] T1 FAIL: %ld reads outside the disk\n", outside);
        bad++;
    }
}

/* T2. */
static uint64_t seed = 0x5553422D50363031ull;
static uint32_t rnd(uint32_t n) {
    seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
    return (uint32_t)((seed >> 20) % n);
}
static void t2(long rounds) {
    static const uint32_t at[] = { G, HLEN, SELF, AT, AT + 4, COUNT, SIZE, E(0), E(1) + 32, E(1) + 40, E(2) + 32,
                                   E(2) + 40, E(3) + 32, E(3) + 36, E(3) + 40, E(3) + 44, M(0) + 4, M(1) + 4,
                                   M(1) + 8, M(1) + 12, M(2) + 4, M(2) + 8, M(2) + 12, 510 };
    static const uint64_t odd[] = { 0, 1, 2, 3, 33, 34, 91, 92, 127, 128, 129, 512, 513, CAP - 1, CAP, CAP + 1,
                                    0x7FFFFFFF, 0x80000000u, 0xFFFFFFFFu, 0x0B, 0x0C, 0xEE };
    long gpt = 0, mbrs = 0;
    for (long i = 0; i < rounds && !bad; i++) {
        fresh();
        put(COUNT, rnd(100) ? 1 + rnd(16) : 128, 4);    /* the kernel's CRC is slow */
        if (rnd(2))
            mbr(1, rnd(2) ? 0x0B : 0x0C, rnd(CAP), 1 + rnd(CAP));
        sums();
        for (uint32_t k = rnd(4); k; k--) {
            uint32_t f = rnd(3) ? at[rnd(sizeof at / sizeof at[0])] : rnd(G + 34 * 512);
            int bytes = 1 << rnd(4);
            put(f, rnd(3) ? odd[rnd(sizeof odd / sizeof odd[0])] : ((uint64_t)rnd(~0u) << 32 | rnd(~0u)), bytes);
        }
        if (i & 1)
            sums();
        if (!rnd(20))
            cap = 1 + rnd(CAP);
        uint32_t n = look();
        int ok = n >= 1 && n <= USB_VOLS && !outside && !strcmp(vol[n - 1].from, "disk");
        for (uint32_t k = 0; ok && k < n; k++) {
            ok = vol[k].sectors && vol[k].lba < cap && vol[k].sectors <= cap - vol[k].lba;
            gpt += vol[k].from[0] == 'g';
            mbrs += vol[k].from[0] == 'm';
        }
        if (!ok) {
            printf("[usbfat] T2 FAIL round %ld: n=%u outside=%ld\n", i, n, outside);
            bad++;
        }
    }
    printf("[usbfat] T2 rounds=%ld volumes: gpt=%ld mbr=%ld\n", rounds, gpt, mbrs);
    if (!bad && (gpt < rounds / 4 || mbrs < rounds / 8)) {      /* or it tests only refusals */
        printf("[usbfat] T2 FAIL: too few volumes\n");
        bad++;
    }
}

int main(int argc, char **argv) {
    buf = malloc(USB_VOL_BUF);
    vol = malloc(USB_VOLS * sizeof *vol);
    if (!buf || !vol)
        return 2;
    if (crc((const uint8_t *)"123456789", 9) != 0xCBF43926u) {      /* CRC-32's check value */
        printf("[usbfat] the test's own CRC is wrong\n");
        return 2;
    }
    t1();
    t2(argc > 1 ? atol(argv[1]) : 1000000);
    printf("[usbfat] T1 T2 %s\n", bad ? "FAIL" : "ok");
    return bad != 0;
}
