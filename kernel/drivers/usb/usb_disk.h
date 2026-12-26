/* DDR-1235 P5, section 14: what the controller driver (xhci.c) and the disk driver
 * (usb_disk.c) want from each other. */
#ifndef USB_DISK_H
#define USB_DISK_H
#include <stdint.h>

struct usbdev;

/* Why a device is not used, after usb_desc.h's 1 to 10. 27 is in usb_hub.h, 28 to 30
 * are in usb_scsi.h. BAD_OTHER: after a suspend, not the device that was there. */
enum { BAD_SILENT = 20, BAD_STALL, BAD_XFER, BAD_PORT, BAD_COMMAND, BAD_ROOM, BAD_LATE, BAD_OTHER = 31 };

#define MS             1000000ull    /* in ns */
#define NO_END         (~0ull)
#define USB_DATA_ORDER 3u            /* S6: the data block, 32 KiB */
#define USB_DATA       (4096u << USB_DATA_ORDER)

/* ---- xhci.c ---- */

/* One step of a command (S5): `len` bytes between the device and `b`, which is low
 * memory in one piece and crosses no 64 KiB boundary. Any thread, one at a time for a
 * device. 0, BAD_SILENT, BAD_STALL or BAD_XFER; *got: how much of it moved. */
int  usb_bulk(struct usbdev *d, int in, void *b, uint32_t len, uint64_t end, uint32_t *got);
/* S8, S9: the thread `usb` does it, and the caller waits. 0 or a reason. After
 * USB_DROP nothing of the device may be used any more. */
enum { USB_CLEAR_OUT = 1, USB_CLEAR_IN, USB_RESET, USB_DROP };
int  usb_fix(struct usbdev *d, int what);
/* The thread `usb`, between two attempts: 100 ms, and what else it has to do. */
void usb_rest(void);

/* ---- usb_disk.c ---- */

/* The thread `usb` (S4): finds out what the disk is and gives it a number. `page` and
 * `data` are the driver's as long as the device lives. 0 or a reason. */
int  usb_disk_start(struct usbdev *d, uint8_t *page, uint8_t *data, uint32_t *index, uint32_t *sectors);

/* ---- usb_disk_test.c ---- */
void usb_disk_selftest(void);        /* probe `usbdisk` */

#endif
