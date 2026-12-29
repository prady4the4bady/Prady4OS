/* kernel/arch/x86_64/arch_pte.h: access to a page-table entry (DDR-1260 P3).
 *
 * The shared code keeps entries in the x86-64 format. Here the hardware reads that format, so
 * these are plain accesses; other processors translate. */
#pragma once

#define PTE_GET(p)               (*(p))
#define PTE_PUT(p, v)            (*(p) = (v))
#define PTE_OR(p, v)             (*(p) |= (v))
#define PTE_AND(p, v)            (*(p) &= (v))

/* The atomic ones; `mo` is the memory order. */
#define PTE_LOAD(p, mo)          __atomic_load_n(p, mo)
#define PTE_STORE(p, v, mo)      __atomic_store_n(p, v, mo)
#define PTE_FETCH_AND(p, v, mo)  __atomic_fetch_and(p, v, mo)
#define PTE_FETCH_OR(p, v, mo)   __atomic_fetch_or(p, v, mo)

/* A table: one page (kheap.h). */
#define arch_table_alloc()       ptnode_alloc()
#define arch_table_free(p)       ptnode_free(p)
