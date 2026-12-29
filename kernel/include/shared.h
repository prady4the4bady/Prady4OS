/* kernel/include/shared.h — a value that several processors use without a lock, on purpose (DDR-1262 part 3).
 *
 * Each is one whole access: never torn, never made twice by the compiler. No order against other memory is
 * promised; whoever needs that uses __atomic_* directly. A plain access to such a value is a race, and the
 * test kernel built with SAN=race reports it. */
#pragma once

#define SH_GET(x)    __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define SH_SET(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)
#define SH_ADD(x, n) ((void)__atomic_fetch_add(&(x), (n), __ATOMIC_RELAXED))
