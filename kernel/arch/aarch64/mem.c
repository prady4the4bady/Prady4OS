/* kernel/arch/aarch64/mem.c: the copy and fill below the shared kernel/string.c (DDR-1260 P3).
 * Eight bytes at a time when both ends allow it: device memory takes aligned accesses only. */
#include <stddef.h>
#include <stdint.h>

void *fast_memcpy(void *dst, const void *src, size_t n);
void *fast_memset(void *dst, int c, size_t n);

void *fast_memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7) == 0)
        for (; n >= 8; n -= 8, d += 8, s += 8)
            *(volatile uint64_t *)(void *)d = *(const volatile uint64_t *)(const void *)s;
    while (n--)
        *(volatile unsigned char *)d++ = *s++;
    return dst;
}

void *fast_memset(void *dst, int c, size_t n) {
    unsigned char *d = dst;
    uint64_t v = (unsigned char)c * 0x0101010101010101ull;
    if (((uintptr_t)d & 7) == 0)
        for (; n >= 8; n -= 8, d += 8)
            *(volatile uint64_t *)(void *)d = v;
    while (n--)
        *(volatile unsigned char *)d++ = (unsigned char)c;
    return dst;
}
