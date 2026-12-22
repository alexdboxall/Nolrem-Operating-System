/*
 * The few C library functions that ACPICA calls, and that the kernel doesn't export to modules (memcpy() and memset() are
 * inline functions in its headers, and the ctype ones are not exported). They're here so that ACPI.SYS does not depend on
 * the kernel having them. They're not exported from ACPI.SYS either, which is built with -fvisibility=internal.
 *
 * No loop here may be turned into a call to the function it is in (the compiler does that to memcpy-like loops).
 */

#include <stddef.h>
#include <stdint.h>

#define NO_LOOP_IDIOMS __attribute__((optimize("no-tree-loop-distribute-patterns")))

NO_LOOP_IDIOMS void* memcpy(void* restrict dst, const void* restrict src, size_t n) {
    uint8_t* d = dst;
    const uint8_t* s = src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

NO_LOOP_IDIOMS void* memset(void* dst, int c, size_t n) {
    uint8_t* d = dst;
    while (n--) {
        *d++ = (uint8_t) c;
    }
    return dst;
}

int isdigit(int c) {
    return c >= '0' && c <= '9';
}

int isxdigit(int c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int isspace(int c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

int isprint(int c) {
    return c >= 0x20 && c < 0x7F;
}

int toupper(int c) {
    return (c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c;
}

int tolower(int c) {
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}
