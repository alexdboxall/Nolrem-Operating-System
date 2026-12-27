#pragma once

#undef USE_BUILTIN_MEMCPY
#undef USE_BUILTIN_MEMSET

#ifdef USE_BUILTIN_MEMCPY
#define memcpy(dst, src, n) __builtin_memcpy(dst, src, n)
#else
static inline void* memcpy(void* restrict dst, const void* restrict src, size_t n)
{
	uint8_t* a = (uint8_t*) dst;
	const uint8_t* b = (const uint8_t*) src;

	for (size_t i = 0; i < n; ++i) {
		a[i] = b[i];
	}

	return dst;
}
#endif

#ifdef USE_BUILTIN_MEMSET
#define memset(dst, c, n) __builtin_memset(dst, c, n)
#else
__attribute__((always_inline)) static inline void* memset(void* addr, int c, size_t n)
{
	uint8_t* ptr = (uint8_t*) addr;
	for (size_t i = 0; i < n; ++i) {
		ptr[i] = c;
	}

	return addr;
}
#endif

static inline char* strcpy(char* restrict dst, const char* restrict src)
{
	char* ret = dst;

	while ((*dst++ = *src++)) {
		;
	}

	return ret;
}

static inline size_t _strlen(const char* str)
{
	size_t len = 0;
	while (str[len]) {
		++len;
	}
	return len;
}

static inline int strcmp(const char* s1, const char* s2)
{
	while ((*s1) && (*s1 == *s2)) {
		++s1;
		++s2;
	}

	return (*(uint8_t*) s1 - *(uint8_t*) s2);
}

#define strlen(s) (__builtin_constant_p(s) ? __builtin_strlen(s) : _strlen(s))

