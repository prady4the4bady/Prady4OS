/* DDR-1235 P5: the part of the USB disk driver that is only bytes: what goes to a
 * disk, and what its answers mean. The kernel and the host test
 * (tools/ci/usb_scsi_test.c) compile the same file. The rules are S4, S7, S8 and
 * S11 in section 14. */
#ifndef USB_SCSI_H
#define USB_SCSI_H
#include <stdint.h>

#define USB_CBW_LEN 31u              /* a command block */
#define USB_CSW_LEN 13u              /* a status block */

/* Reasons, after usb_hub.h's 27. */
#define USB_BAD_DISK     28          /* not a disk */
#define USB_BAD_MEDIUM   29          /* nothing in it */
#define USB_BAD_CAPACITY 30

enum {
    SCSI_READY = 0x00, SCSI_SENSE = 0x03, SCSI_INQUIRY = 0x12,      /* 6 bytes */
    SCSI_CAPACITY = 0x25, SCSI_READ = 0x28, SCSI_WRITE = 0x2A, SCSI_FLUSH = 0x35,  /* 10 */
};

struct usb_cmd {
    uint8_t  op;                     /* SCSI_... */
    uint8_t  out;                    /* the data goes to the disk */
    uint16_t sectors;
    uint32_t lba;
    uint32_t len;                    /* bytes in the data step */
};

/* What a disk says when it refuses: key << 8 | code. */
#define SENSE_KEY(s)    ((s) >> 8)
#define SENSE_ATTENTION 6            /* a key */
#define SENSE_NO_MEDIUM 0x23A
#define SENSE_UNKNOWN   0x520        /* it does not know the command */
#define SENSE_CHANGED   0x628        /* the medium may be another one */

void usb_cbw(uint8_t b[USB_CBW_LEN], uint32_t tag, const struct usb_cmd *c);
/* The end of command `tag`, from the `got` bytes that came: 0 done, 1 refused, or -1:
 * the disk and the driver do not agree where they are. *rest: bytes of the data that
 * do not count. */
int usb_csw(const uint8_t *b, uint32_t got, uint32_t tag, uint32_t len, uint32_t *rest);
/* 0, or -USB_BAD_... */
int usb_disk_kind(const uint8_t *b, uint32_t got);
int usb_capacity(const uint8_t *b, uint32_t got, uint32_t *sectors);
/* key << 8 | code, or 0 if it says nothing. */
int usb_sense(const uint8_t *b, uint32_t got);

#endif
