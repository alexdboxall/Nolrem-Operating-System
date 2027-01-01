/*
 * The few C library functions that ACPICA calls, and that the kernel doesn't export to modules (memcpy(), memset(), strcpy(),
 * strcmp() and strlen() are inline functions in its headers, and the ctype ones are not exported). ACPICA doesn't include
 * those headers (acclib.h declares these as ordinary functions), so each call is to a function that has to exist somewhere. They're here so that ACPI.SYS does not depend on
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

NO_LOOP_IDIOMS size_t strlen(const char* s) {
    size_t n = 0;
    while (s[n]) {
        ++n;
    }
    return n;
}

NO_LOOP_IDIOMS char* strcpy(char* restrict dst, const char* restrict src) {
    char* ret = dst;
    while ((*dst++ = *src++)) {
        ;
    }
    return ret;
}

NO_LOOP_IDIOMS int strcmp(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *(const uint8_t*) a - *(const uint8_t*) b;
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
