/* kernel/drivers/usb/usb_kbd.h — reports of a USB boot keyboard (DDR-1167). */
#ifndef USB_KBD_H
#define USB_KBD_H
#include <stdint.h>

struct usb_kbd { uint8_t prev[8]; };         /* the last report: what is held now */

/* Both feed the shared decoder (ps2kbd_feed), so the boot CPU only, with
 * interrupts off: IRQ1 is its other writer and runs there too. They return how
 * many keys were let go. */
unsigned usb_kbd_report(struct usb_kbd *k, const uint8_t *r);
unsigned usb_kbd_release(struct usb_kbd *k);     /* lets go of every key (DDR-1235 V11) */
#endif
