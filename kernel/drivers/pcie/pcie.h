/* kernel/drivers/pcie/pcie.h — the devices on all PCI buses (DDR-1280).
 *
 * Configuration space is the window that the ACPI table MCFG names, at
 * base + (bus<<20 | dev<<15 | func<<12), or on a PC without that table the
 * ports 0xCF8/0xCFC, which reach 256 bytes of each function.
 */
#pragma once
#include <stdint.h>

struct pcie_device {
    uint8_t  bus, dev, func;
    uint16_t vendor_id, device_id;
    uint8_t  class_code, subclass, prog_if, revision;
};

void     pcie_init(void);
uint32_t pcie_read32(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off);
uint64_t pcie_cfg_phys(uint8_t bus);         /* its configuration space, or 0 (DDR-1244) */
/* n bytes inside one aligned word through the ports; -ENODEV where the window is used. */
int      pcie_port_cfg(uint8_t bus, uint8_t dev, uint8_t func, uint64_t at, unsigned n, uint64_t *v, int wr);
void     pcie_write32(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off, uint32_t val);
unsigned pcie_device_count(void);
const struct pcie_device *pcie_device_get(unsigned i);

/* MSI-X capability helpers (DDR-774a) — device-agnostic, so any driver (virtio
 * today, NVMe in DDR-774b) can program its own vector. The caller maps the table
 * BAR itself and passes the VA of entry 0. */

/* Locate the MSI-X capability (ID 0x11). Returns its config-space offset, or 0
 * when absent. On success *bir is the table's BAR index and *table_off its byte
 * offset within that BAR. */
uint8_t pcie_msix_find(uint8_t bus, uint8_t dev, uint8_t func,
                       uint8_t *bir, uint32_t *table_off);

/* Enable MSI-X and program table entry 0 to deliver `vector` to `apic_id`
 * (fixed delivery, edge, unmasked). `entry0` is the mapped VA of the table. */
void pcie_msix_program(uint8_t bus, uint8_t dev, uint8_t func, uint8_t cap,
                       volatile uint32_t *entry0, uint8_t vector, uint32_t apic_id);

/* Disable this function's INTx assertions (command register bit 10). */
void pcie_intx_disable(uint8_t bus, uint8_t dev, uint8_t func);

/* DDR-1243: every device's configuration around a suspend. -1: configuration
 * space does not answer any more. */
void pcie_save(void);
int  pcie_restore(void);
