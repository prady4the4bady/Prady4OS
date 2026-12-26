/* kernel/drivers/usb/usb_mouse.c — a USB boot mouse's reports (DDR-1235 M4). */
#include "usb_mouse.h"
#include "../input/pointer.h"

static unsigned hold(struct usb_mouse *m, uint32_t now) {
    uint32_t gone = m->held & ~now;
    pointer_buttons(m->held, now);
    m->held = now;
    return (gone & 1u) + (gone >> 1 & 1u) + (gone >> 2 & 1u);
}

unsigned usb_mouse_report(struct usb_mouse *m, const uint8_t *r, uint32_t len) {
    pointer_by((int8_t)r[1], (int8_t)r[2]);
    pointer_moved();
    if (len > 3 && r[3])                     /* the device's own byte; the wheel in practice */
        pointer_wheel((int8_t)r[3]);
    return hold(m, r[0] & 7u);               /* left, right, middle */
}

unsigned usb_mouse_release(struct usb_mouse *m) {
    return hold(m, 0);
}
