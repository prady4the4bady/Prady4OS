/* kernel/acpi/acpi_os.h -- DDR-1244: what the kernel gives the AML interpreter,
 * and the thread that runs it. */
#pragma once
#include <stdint.h>
#include "aml.h"
#include "powerctl.h"

struct boot_info;

void acpi_os_init(const struct boot_info *bi);      /* keeps the memory map */
void acpi_os_start(void);                           /* the thread; it loads the tables */

/* From any thread. 0, -ENODEV, -EIO; without `wait` the last answer or -EAGAIN. */
int  acpi_battery(unsigned long n, struct battery_info *out, int wait);
/* Around a sleep: \_PTS and \_WAK. */
void acpi_sleep_prepare(void);
void acpi_sleep_done(void);

/* Below: on the interpreter's thread only. */
void acpi_wait_ms(unsigned ms);
int  acpi_sta(struct aml_node *dev, uint32_t *sta); /* 0xF without a _STA */

void ec_find(struct aml_node *dev);                 /* ec.c */
int  ec_present(void);
int  ec_rw(uint64_t at, uint64_t *v, int write);

void battery_find(struct aml_node *dev);            /* battery.c */
int  battery_read(unsigned long n, struct battery_info *out);
extern unsigned g_batteries, g_mains;
