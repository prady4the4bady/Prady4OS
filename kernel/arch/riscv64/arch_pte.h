/* kernel/arch/riscv64/arch_pte.h: access to a page-table entry (DDR-1260 P6, 8.2).
 *
 * The shared code keeps entries in the x86-64 format. A riscv64 entry has room for two bits of
 * software only, so every table has a second page behind it with the entries in the shared format:
 * mmu.c. A pointer to an entry is always a pointer into such a table. */
#pragma once
#include <stdint.h>

uint64_t rv_pte_get(const uint64_t *p);
void     rv_pte_put(uint64_t *p, uint64_t v);
uint64_t rv_pte_change(uint64_t *p, uint64_t keep, uint64_t set);   /* gives the old one */
void    *arch_table_alloc(void);                          /* an empty table, or 0 */
void     arch_table_free(void *p);

#define PTE_GET(p)               rv_pte_get(p)
#define PTE_PUT(p, v)            rv_pte_put(p, v)
#define PTE_OR(p, v)             ((void)rv_pte_change(p, ~0ull, v))
#define PTE_AND(p, v)            ((void)rv_pte_change(p, v, 0))
#define PTE_LOAD(p, mo)          rv_pte_get(p)
#define PTE_STORE(p, v, mo)      rv_pte_put(p, v)
#define PTE_FETCH_AND(p, v, mo)  rv_pte_change(p, v, 0)
#define PTE_FETCH_OR(p, v, mo)   rv_pte_change(p, ~0ull, v)
