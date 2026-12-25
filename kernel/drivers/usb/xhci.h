/* kernel/drivers/usb/xhci.h — xHCI controller and its USB devices (DDR-1161, 1235). */
#ifndef PRADYOS_XHCI_H
#define PRADYOS_XHCI_H
#include <stdint.h>
void xhci_init(uint8_t bus, uint8_t dev, uint8_t func);   /* the PCI scan */
void xhci_start(void);  /* the scheduler runs: the thread that sets the devices up */
void xhci_poll(void);   /* the boot CPU's clock tick, for a controller without MSI-X */
int  xhci_scanned(void);  /* every device that was there at boot has had its turn */
#endif
