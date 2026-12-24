/* DDR-1235: the USB descriptor parser. The rules are U2 to U6 and V9 there. */
#include "usb_desc.h"

#define DT_DEVICE    1u
#define DT_CONFIG    2u
#define DT_INTERFACE 4u
#define DT_ENDPOINT  5u

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

int usb_parse_mps0(const uint8_t *b, uint32_t len, uint32_t speed) {
    if (len < 8 || b[0] != 18)
        return -USB_BAD_LEN;
    if (b[1] != DT_DEVICE)
        return -USB_BAD_TYPE;
    uint8_t m = b[7];
    int ok = speed == USB_FULL ? (m == 8 || m == 16 || m == 32 || m == 64)
           : speed == USB_LOW  ? m == 8
           : speed == USB_HIGH ? m == 64
           : speed >= USB_SUPER && m == 9;           /* an exponent: 512 bytes */
    if (!ok)
        return -USB_BAD_MPS0;
    return speed >= USB_SUPER ? 512 : m;
}

int usb_parse_device(const uint8_t *b, uint32_t len, uint32_t speed, struct usb_devinfo *out) {
    if (len < 18)
        return -USB_BAD_LEN;
    int mps0 = usb_parse_mps0(b, len, speed);
    if (mps0 < 0)
        return mps0;
    if (!b[17])
        return -USB_BAD_NCFG;
    out->bcd   = le16(b + 2);
    out->cls   = b[4];
    out->sub   = b[5];
    out->proto = b[6];
    out->mps0  = (uint16_t)mps0;
    out->vid   = le16(b + 8);
    out->pid   = le16(b + 10);
    out->n_cfg = b[17];
    return 0;
}

/* U6: the largest transaction for a speed and an endpoint type; 0: none. */
static uint16_t mps_limit(uint32_t speed, uint8_t type) {
    static const uint16_t lim[4][4] = {      /* control, isochronous, bulk, interrupt */
        {  64, 1023,   64,   64 },           /* full  */
        {   8,    0,    0,    8 },           /* low   */
        {  64, 1024,  512, 1024 },           /* high  */
        { 512, 1024, 1024, 1024 },           /* super */
    };
    if (speed == 0)
        return 0;
    return lim[speed > USB_SUPER ? USB_SUPER - 1 : speed - 1][type];
}

/* xHCI 6.2.3.6. High speed and above send the exponent plus one, slower devices
 * send milliseconds. A value out of range only sets the pace: the nearest one
 * in range will do. */
static uint8_t interval_exp(uint32_t speed, uint8_t v) {
    if (speed >= USB_HIGH)
        return (uint8_t)(v < 1 ? 0 : v > 16 ? 15 : v - 1);
    uint8_t n = 3;                                   /* 1 ms is 8 times 125 us */
    while (v >>= 1)
        n++;
    return n;                                        /* up to 10 */
}

/* d has at least 7 bytes. Returns 0 when the endpoint keeps the rules. */
static int parse_ep(const uint8_t *d, uint32_t speed, uint32_t *used, struct usb_ep *e) {
    uint16_t w = le16(d + 4);
    e->addr     = d[2];
    e->type     = d[3] & 3u;
    e->interval = d[6];
    e->exp      = e->type == USB_EP_INTR ? interval_exp(speed, d[6]) : 0;
    e->mult     = 0;
    if (speed == USB_HIGH && (e->type & 1u)) {       /* isochronous and interrupt */
        e->mult = (uint8_t)((w >> 11) & 3u);
        w &= (uint16_t)~0x1800u;
    }
    e->mps = w;
    uint32_t num = d[2] & 0x0Fu;
    uint32_t bit = 1u << (num + ((d[2] & 0x80u) ? 16u : 0u));
    if (num == 0 || (d[2] & 0x70u) || e->mult == 3 ||
        w == 0 || w > mps_limit(speed, e->type) || (*used & bit))
        return -1;
    *used |= bit;
    return 0;
}

static int walk(const uint8_t *b, uint32_t total, uint32_t speed, struct usb_config *out) {
    uint32_t seen[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };   /* interface numbers with a setting 0 */
    uint32_t used = 0;                               /* endpoint numbers: OUT low, IN high */
    struct usb_iface *cur = 0;                       /* the setting 0 being filled, or 0   */
    int any = 0;

    for (uint32_t o = 0; o < total; o += b[o]) {
        if (total - o < 2 || b[o] < 2 || b[o] > total - o)
            return -USB_BAD_WALK;
        const uint8_t *d = b + o;
        if (d[1] == DT_INTERFACE) {
            if (d[0] < 9)
                return -USB_BAD_IFLEN;
            any = 1;
            cur = 0;
            if (d[3] != 0)                           /* another setting: never selected */
                continue;
            uint32_t bit = 1u << (d[2] & 31u);
            if (seen[d[2] >> 5] & bit)
                return -USB_BAD_IFDUP;
            seen[d[2] >> 5] |= bit;
            if (out->n_iface >= USB_MAX_IFACE)
                continue;
            cur = &out->iface[out->n_iface++];
            cur->num   = d[2];
            cur->cls   = d[5];
            cur->sub   = d[6];
            cur->proto = d[7];
            cur->bad   = 0;
            cur->n_ep  = 0;
        } else if (d[1] == DT_ENDPOINT) {
            if (d[0] < 7)
                return -USB_BAD_EPLEN;
            if (!any)
                return -USB_BAD_EPPOS;
            if (!cur)
                continue;
            struct usb_ep e;
            if (parse_ep(d, speed, &used, &e) != 0)
                cur->bad = 1;
            else if (cur->n_ep < USB_MAX_EP)
                cur->ep[cur->n_ep++] = e;
        }
    }
    return 0;
}

int usb_parse_config(const uint8_t *b, uint32_t len, uint32_t speed, struct usb_config *out) {
    out->n_iface = 0;
    if (len < 9 || b[0] < 9)
        return -USB_BAD_LEN;
    if (b[1] != DT_CONFIG)
        return -USB_BAD_TYPE;
    uint32_t total = le16(b + 2);
    if (total < 9 || total > USB_MAX_TOTAL || total > len)
        return -USB_BAD_TOTAL;
    out->value = b[5];
    int r = walk(b, total, speed, out);
    if (r != 0)
        out->n_iface = 0;
    return r;
}
