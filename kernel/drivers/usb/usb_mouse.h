/* kernel/drivers/usb/usb_mouse.h — reports of a USB boot mouse (DDR-1235 M4). */
#ifndef USB_MOUSE_H
#define USB_MOUSE_H
#include <stdint.h>

#define USB_MOUSE_MIN 3                      /* bytes: buttons, right, down */

struct usb_mouse { uint32_t held; };         /* the buttons this mouse holds */

/* Both feed the shared pointer (pointer.h), so the boot CPU only, with interrupts
 * off. They return how many buttons were let go. `len` is at least USB_MOUSE_MIN. */
unsigned usb_mouse_report(struct usb_mouse *m, const uint8_t *r, uint32_t len);
unsigned usb_mouse_release(struct usb_mouse *m);     /* lets go of every button (V11) */
#endif
