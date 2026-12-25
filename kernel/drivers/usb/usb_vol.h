/* DDR-1235 P6: where a FAT32 volume can be on a stick. The kernel and the host test
 * (tools/ci/usb_vol_test.c) compile the same file. The rules are U3 in section 15. */
#ifndef USB_VOL_H
#define USB_VOL_H
#include "blk.h"

struct usb_vol {
    uint64_t    lba, sectors;
    const char *from;                /* "mbr", "gpt" or "disk" */
};

#define USB_GPT_MAX 128u             /* entries of a GPT, 128 bytes each */
#define USB_VOLS    (4 + USB_GPT_MAX + 1)
#define USB_VOL_BUF 4096u

/* The places to look at, the first one first. Every one lies on the disk. Returns how
 * many there are: 0 if sector 0 cannot be read. */
uint32_t usb_vols(struct blk_device *bd, uint8_t buf[USB_VOL_BUF], struct usb_vol v[USB_VOLS]);

#endif
