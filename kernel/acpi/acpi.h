/* kernel/acpi/acpi.h — minimal ACPI table discovery (Phase 3).
 *
 * Finds the RSDP, walks the RSDT/XSDT, and returns ACPI tables by signature.
 * This unblocks MCFG (PCIe ECAM, now), and later MADT (APIC) and FADT (power).
 * Tables above the identity map (1 GiB) are mapped when they are read (DDR-1278).
 */
#pragma once
#include <stdint.h>

struct acpi_sdt_header {
    char     signature[4];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     oemid[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed));

/* DDR-978: `rsdp_hint` is the physical RSDP address the boot loader found, or 0.
 * UEFI must supply it (firmware publishes the RSDP via the EFI Configuration
 * Table, not the legacy 0xE0000 window); BIOS passes 0 and the legacy scan runs.
 * The value is validated (signature + checksum) before use. */
void acpi_init(uint64_t rsdp_hint);                         /* locate RSDP + RSDT/XSDT */
const struct acpi_sdt_header *acpi_find_table(const char sig[4]);   /* NULL if absent */

/* DDR-746: FADT (FACP) power management. acpi_power_init parses the PM1x_CNT
 * ports + the DSDT \_S5_ sleep-type values; acpi_poweroff performs an ACPI S5
 * soft-off (does not return on success). acpi_power_available reports whether
 * the S5 path was found (poweroff is a no-op if not). */
void acpi_power_init(void);
int  acpi_power_available(void);
__attribute__((noreturn)) void acpi_poweroff(void);

/* DDR-1244, for acpi_os.c. acpi_table: the i-th of acpi_tables(), 0 if it cannot be read.
 * acpi_global_lock: -EBUSY: the firmware has it. */
const struct acpi_sdt_header *acpi_dsdt(void);
uint32_t acpi_tables(void);
const struct acpi_sdt_header *acpi_table(uint32_t i);
unsigned acpi_s3_type(void);
int      acpi_global_lock(int take);

/* DDR-892: was \_S3_ found? DDR-1243: and all that a sleep needs? */
int  acpi_s3_available(void);
int  acpi_s3_ready(void);

/* DDR-1243, interrupts off. arm: the firmware jumps to `vector` after the wake;
 * the clock chip's alarm and the power button wake the machine. enter: returns
 * only while the machine is still up. woken: it is up again or did not go down.
 * disarm: WOKE_* (powerctl.h). */
void     acpi_s3_arm(uint32_t vector);
void     acpi_s3_enter(void);
int      acpi_s3_woken(void);
unsigned acpi_s3_disarm(void);
__attribute__((noreturn)) void acpi_reboot(void);   /* DDR-747: ACPI/PC reset */
