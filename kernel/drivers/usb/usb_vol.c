/* kernel/drivers/usb/usb_vol.c — the partition tables of a stick (DDR-1235 P6, U3).
 *
 * Everything here comes from a disk that nobody has checked: nothing is used before it
 * has been compared with the size of the disk. */
#include "usb_vol.h"
#include "string.h"

#define SECTOR 512u
#define ENTRY  128u                  /* bytes of an entry in the GPT */

static uint32_t rd32(const uint8_t *b) {
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}
static uint64_t rd64(const uint8_t *b) {
    return (uint64_t)rd32(b + 4) << 32 | rd32(b);
}

/* CRC-32. The first piece starts with 0, each other one with the result before it. */
static uint32_t crc32(uint32_t c, const uint8_t *b, uint32_t n) {
    c = ~c;
    while (n--) {
        c ^= *b++;
        for (int k = 0; k < 8; k++)
            c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}

/* The "basic data" entries of the GPT, into v. How many: none if a checksum, a position
 * or a size is wrong. */
static uint32_t gpt(struct blk_device *bd, uint8_t *buf, struct usb_vol *v) {
    static const uint8_t basic[16] = {          /* EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 */
        0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7,
    };
    uint64_t cap = bd->capacity_sectors;
    if (cap < 3 || bd->read(bd, 1, buf, 1) || memcmp(buf, "EFI PART", 8))
        return 0;
    uint32_t len = rd32(buf + 12), sum = rd32(buf + 16);
    if (len < 92 || len > SECTOR)
        return 0;
    memset(buf + 16, 0, 4);                      /* the sum counts itself as 0 */
    if (crc32(0, buf, len) != sum || rd64(buf + 24) != 1)                   /* UF2: 0 && */
        return 0;
    uint64_t at = rd64(buf + 72);
    uint32_t left = rd32(buf + 80), n = 0, c = 0;
    if (!left || left > USB_GPT_MAX || rd32(buf + 84) != ENTRY)
        return 0;
    sum = rd32(buf + 88);
    left *= ENTRY;
    if (at < 2 || at >= cap || (left + SECTOR - 1) / SECTOR > cap - at)
        return 0;
    while (left) {
        uint32_t k = left < USB_VOL_BUF ? left : USB_VOL_BUF;
        if (bd->read(bd, at, buf, (k + SECTOR - 1) / SECTOR))
            return 0;
        c = crc32(c, buf, k);
        for (const uint8_t *e = buf; e < buf + k; e += ENTRY) {
            uint64_t first = rd64(e + 32), last = rd64(e + 40);             /* both count */
            if (!memcmp(e, basic, 16) && first <= last && last < cap)       /* UF3, UF11 */
                v[n++] = (struct usb_vol){ first, last - first + 1, "gpt" };
        }
        at += USB_VOL_BUF / SECTOR;
        left -= k;
    }
    return c == sum ? n : 0;                                                /* UF2: n */
}

uint32_t usb_vols(struct blk_device *bd, uint8_t buf[USB_VOL_BUF], struct usb_vol v[USB_VOLS]) {
    struct mbr_part p[4];
    uint64_t cap = bd->capacity_sectors;
    uint32_t n = 0;
    int has_gpt = 0;
    if (!cap || bd->read(bd, 0, buf, 1))
        return 0;
    int parts = blk_mbr_parse(buf, cap, p);      /* below 0: no table */
    for (int i = 0; i < parts; i++)
        if (p[i].type == 0x0B || p[i].type == 0x0C)
            v[n++] = (struct usb_vol){ p[i].lba, p[i].count, "mbr" };
    /* The entry that stands for a GPT may have a size that does not fit the disk. */
    for (int i = 0; i < 4; i++)
        has_gpt |= parts >= 0 && buf[446 + 16 * i + 4] == 0xEE;
    if (has_gpt)
        n += gpt(bd, buf, v + n);
    v[n++] = (struct usb_vol){ 0, cap, "disk" };                            /* UF1: first */
    return n;
}
