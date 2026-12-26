/* kernel/drivers/nvme/nvme.h — NVMe controller driver (DDR-765).
 *
 * Detection is by PCIe class 0x01 / subclass 0x08 (mass storage / NVM).
 */
#pragma once
#include <stdint.h>

/* Bring up the NVMe controller at the given PCIe B/D/F: map BAR0, enable the
 * controller, create the queues and register the disk. Safe no-op if the
 * controller never readies. I/O is polled until it returns, and sleeps after. */
void nvme_init(uint8_t bus, uint8_t dev, uint8_t func);

/* DDR-1241 §3: smoke-nvme-irq. Both write to the disk, only to a test disk. */
void nvme_io_probe(void);
void nvme_slow_probe(void);
void nvme_counts(uint32_t *irq, uint32_t *hand);
