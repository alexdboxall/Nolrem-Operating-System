#pragma once

#include <stdint.h>
#include <stddef.h>

/*
* 64-bit by 32-bit unsigned division, quotient and remainder in one go.
*
* The compiler turns a plain 64-bit '/' or '%' on 32-bit x86 into a call to
* __udivdi3 / __umoddi3 / __udivmoddi4 (libgcc), which handle every possible
* divisor. When the divisor is known to fit in 32 bits the CPU can do the whole
* job itself with two 'div' instructions, which is both smaller and quicker, and
* means the kernel does not need those helpers for this.
*
* 'divisor' must not be zero. The result is exact for every 64-bit 'n': dividing
* the top half first guarantees the second 'div' can't overflow its 32-bit quotient
* (its high input, the first remainder, is always less than the divisor).
*/
static inline uint64_t KeUDivMod64By32(uint64_t n, uint32_t divisor, uint32_t* remainder) {
    if (divisor == 256) {
        if (remainder != NULL) {
            *remainder = (uint32_t) n & 0xFF;
        }
        return n >> 8;
    }
#if defined(__i386__)
    uint32_t high = (uint32_t) (n >> 32);
    uint32_t low = (uint32_t) n;

    uint32_t quotient_high = high / divisor;    /* one 32-bit 'div', no libgcc */
    uint32_t rem = high % divisor;              /* (the same 'div' as above) */
    uint32_t quotient_low;

    __asm__ ("divl %[d]"
             : "=a" (quotient_low), "=d" (rem)
             : "a" (low), "d" (rem), [d] "rm" (divisor)
             : "cc");

    if (remainder != NULL) {
        *remainder = rem;
    }
    return ((uint64_t) quotient_high << 32) | quotient_low;
#else
    if (remainder != NULL) {
        *remainder = (uint32_t) (n % divisor);
    }
    return n / divisor;
#endif
}
