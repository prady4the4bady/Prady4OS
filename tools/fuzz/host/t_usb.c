/* tools/fuzz/host/t_usb.c -- what a USB device answers (DDR-1264 4.1).
 * The image: one sector for each answer, two bytes of length, one of speed, then from byte 4 on the answer.
 * Each parser gets a buffer that is as long as the answer. */
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "usb_desc.h"
#include "usb_hub.h"
#include "usb_scsi.h"

const char t_name[] = "usb";
const int  t_ops = 0;
const int  t_blocks = 100;

enum { DEVICE, CONFIG, HUB, CSW, INQUIRY, CAPACITY, SENSE, KINDS };
#define ROOM 4096u                                         /* of the image, for one answer */

static u8 *answer(u32 kind, u32 *len, u32 *speed) {
    const u8 *at = g_disk + kind * ROOM;
    host_read(kind * ROOM, 512);
    *len = (at[0] | (u32)at[1] << 8) % (ROOM - 3);
    *speed = at[2] % 8;
    host_read(kind * ROOM, *len + 4);
    u8 *b = malloc(*len ? *len : 1);
    if (!b)
        abort();
    memcpy(b, at + 4, *len);
    return b;
}

void t_run(const struct input *in) {
    u32 len, speed;
    (void)in;
    if (g_size < KINDS * ROOM)
        return;

    u8 *b = answer(DEVICE, &len, &speed);
    struct usb_devinfo *d = malloc(sizeof *d);
    int mps = usb_parse_mps0(b, len, speed);
    if (mps == 0 || mps > 512)
        host_finding("an endpoint 0 of no size, or a wrong one");
    if (usb_parse_device(b, len, speed, d) == 0 && (!d->n_cfg || !d->mps0))
        host_finding("a device without a configuration");
    free(d);
    free(b);

    b = answer(CONFIG, &len, &speed);
    struct usb_config *c = malloc(sizeof *c);
    memset(c, 0xA5, sizeof *c);
    if (usb_parse_config(b, len, speed, c) == 0) {
        if (c->n_iface > USB_MAX_IFACE)
            host_finding("more interfaces than there is room for");
        for (u32 i = 0; i < c->n_iface; i++) {
            if (c->iface[i].n_ep > USB_MAX_EP)
                host_finding("more endpoints than there is room for");
            for (u32 k = 0; !c->iface[i].bad && k < c->iface[i].n_ep; k++) {
                const struct usb_ep *e = &c->iface[i].ep[k];
                if (!e->mps || e->mps > 1024 || e->exp > 15 || e->mult > 2 || e->type > 3 || !(e->addr & 15))
                    host_finding("an endpoint with a number that no controller takes");
            }
        }
    }
    free(c);
    free(b);

    b = answer(HUB, &len, &speed);
    struct usb_hub h;
    if (usb_parse_hub(b, len, &h) == 0 && (!h.ports || h.ports > USB_HUB_PORTS))
        host_finding("a hub with no ports or too many");
    free(b);

    b = answer(CSW, &len, &speed);
    u32 rest = 0, want = 512u << speed;
    int r = usb_csw(b, len, 7, want, &rest);
    if (r >= 0 && rest > want)
        host_finding("more left over than was asked for");
    free(b);

    b = answer(INQUIRY, &len, &speed);
    (void)usb_disk_kind(b, len);
    free(b);

    b = answer(CAPACITY, &len, &speed);
    u32 sectors = 0;
    if (usb_capacity(b, len, &sectors) == 0 && !sectors)
        host_finding("a disk without sectors");
    free(b);

    b = answer(SENSE, &len, &speed);
    (void)usb_sense(b, len);
    free(b);
}
