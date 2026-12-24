/* DDR-1235 P1: USB descriptors, checked. A device chooses every byte of them,
 * so nothing outside this parser reads one. Plain C over an array: the kernel
 * and the host test (tools/ci/usb_desc_test.c) compile the same file. */
#ifndef USB_DESC_H
#define USB_DESC_H
#include <stdint.h>

/* Speeds as the root port reports them (xHCI 7.2.1). 5 to 7 are faster kinds
 * of SuperSpeed with the same descriptor rules. */
#define USB_FULL  1u
#define USB_LOW   2u
#define USB_HIGH  3u
#define USB_SUPER 4u

#define USB_MAX_TOTAL 4096u          /* one page, the driver's buffer */
#define USB_MAX_IFACE 8u
#define USB_MAX_EP    4u

/* Why a device is refused, one number for each rule (printed by the driver). */
#define USB_BAD_LEN    1             /* too few bytes, or a wrong length field   */
#define USB_BAD_TYPE   2             /* not the descriptor that was asked for    */
#define USB_BAD_MPS0   3             /* endpoint 0 size not allowed at the speed */
#define USB_BAD_NCFG   4             /* no configuration                         */
#define USB_BAD_TOTAL  5             /* total length wrong, too big, or not here */
#define USB_BAD_WALK   6             /* a descriptor under 2 bytes or past the end */
#define USB_BAD_IFLEN  7             /* an interface descriptor under 9 bytes    */
#define USB_BAD_IFDUP  8             /* setting 0 of one interface twice         */
#define USB_BAD_EPLEN  9             /* an endpoint descriptor under 7 bytes     */
#define USB_BAD_EPPOS  10            /* an endpoint before any interface         */

#define USB_EP_ISO   1u
#define USB_EP_BULK  2u
#define USB_EP_INTR  3u

struct usb_devinfo {
    uint16_t bcd, vid, pid;
    uint16_t mps0;                   /* in bytes, at every speed */
    uint8_t  cls, sub, proto, n_cfg;
};

struct usb_ep {
    uint16_t mps;                    /* bytes in one transaction */
    uint8_t  addr;                   /* bit 7: IN */
    uint8_t  type;                   /* 0 control, or USB_EP_... */
    uint8_t  interval;               /* as sent */
    uint8_t  exp;                    /* interrupt: asked every 2^exp * 125 us, 0 to 15 */
    uint8_t  mult;                   /* high speed: extra transactions, 0 to 2 */
};

struct usb_iface {
    uint8_t num, cls, sub, proto;
    uint8_t bad;                     /* an endpoint broke a rule: not to be used */
    uint8_t n_ep;
    struct usb_ep ep[USB_MAX_EP];
};

struct usb_config {
    uint8_t value, n_iface;
    struct usb_iface iface[USB_MAX_IFACE];     /* setting 0 of each. Keep it last. */
};

/* Both return 0, or -USB_BAD_... with nothing usable in *out. `len` is what the
 * device sent; `speed` is the port's. */
int usb_parse_device(const uint8_t *b, uint32_t len, uint32_t speed, struct usb_devinfo *out);
int usb_parse_config(const uint8_t *b, uint32_t len, uint32_t speed, struct usb_config *out);
/* The size of endpoint 0 from the first 8 bytes of a device descriptor, or
 * -USB_BAD_...: at full speed it has to be known before all 18 can be read. */
int usb_parse_mps0(const uint8_t *b, uint32_t len, uint32_t speed);

#endif
