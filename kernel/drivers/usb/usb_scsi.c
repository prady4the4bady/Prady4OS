/* kernel/drivers/usb/usb_scsi.c — the bytes that a USB disk gets and sends (DDR-1235
 * P5). "USB Mass Storage Class, Bulk-Only Transport" 1.0 for the two blocks around a
 * command (little-endian), SPC and SBC for what is inside (big-endian). */
#include "usb_scsi.h"

#define SIGN_COMMAND 0x43425355u              /* "USBC" */
#define SIGN_STATUS  0x53425355u              /* "USBS" */

static uint32_t le32(const uint8_t *b) {
    return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}
static uint32_t be32(const uint8_t *b) {
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}
static void put_le32(uint8_t *b, uint32_t v) {
    for (int i = 0; i < 4; i++) b[i] = (uint8_t)(v >> 8 * i);
}

void usb_cbw(uint8_t b[USB_CBW_LEN], uint32_t tag, const struct usb_cmd *c) {
    uint8_t *k = b + 15;                      /* the command itself */
    for (uint32_t i = 0; i < USB_CBW_LEN; i++) b[i] = 0;
    put_le32(b, SIGN_COMMAND);
    put_le32(b + 4, tag);
    put_le32(b + 8, c->len);
    b[12] = c->len && !c->out ? 0x80 : 0;     /* the data comes from the disk */
    k[0] = c->op;
    if (c->op < 0x20) {                       /* the group of a code gives the length */
        b[14] = 6;
        k[4] = (uint8_t)c->len;               /* room for the answer */
        return;
    }
    b[14] = 10;
    for (int i = 0; i < 4; i++) k[2 + i] = (uint8_t)(c->lba >> (24 - 8 * i));
    k[7] = (uint8_t)(c->sectors >> 8);
    k[8] = (uint8_t)c->sectors;
}

int usb_csw(const uint8_t *b, uint32_t got, uint32_t tag, uint32_t len, uint32_t *rest) {
    if (got != USB_CSW_LEN || le32(b) != SIGN_STATUS || le32(b + 4) != tag ||
        le32(b + 8) > len || b[12] > 1)
        return -1;
    *rest = le32(b + 8);
    return b[12];
}

/* Byte 0: the top three bits say whether the unit is there, the others what it is. */
int usb_disk_kind(const uint8_t *b, uint32_t got) {
    return got >= 5 && b[0] == 0 ? 0 : -USB_BAD_DISK;
}

/* The number of the last sector, then the size of one. */
int usb_capacity(const uint8_t *b, uint32_t got, uint32_t *sectors) {
    if (got != 8 || be32(b + 4) != 512 || be32(b) == 0xFFFFFFFFu)
        return -USB_BAD_CAPACITY;
    *sectors = be32(b) + 1;
    return 0;
}

int usb_sense(const uint8_t *b, uint32_t got) {
    uint32_t form = got ? b[0] & 0x7Fu : 0;
    uint32_t key = form >= 0x72 ? 1 : 2, code = form >= 0x72 ? 2 : 12;
    if (form < 0x70 || form > 0x73 || got <= key)
        return 0;
    return (b[key] & 15) << 8 | (got > code ? b[code] : 0);
}
