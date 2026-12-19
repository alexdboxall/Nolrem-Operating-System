#include "vesa.h"

struct vesa_fb vesa;

/* The video memory is slow to get at, so what is written is written in as few, as wide, goes as possible. */

static inline void VesaStosl(volatile void* dst, uint32_t value, size_t count) {
    __asm__ volatile ("rep stosl" : "+D" (dst), "+c" (count) : "a" (value) : "memory");
}

/* Sets 'pixels' pixels in a row to 'raw' (what VesaPack() gave). */
void VesaFillSpan(volatile uint8_t* dst, int pixels, uint32_t raw) {
    if (pixels <= 0) {
        return;
    }
    switch (vesa.bytes_pp) {
    case 4:
        VesaStosl(dst, raw, (size_t) pixels);
        break;

    case 2:
        /* Two at a time, once whatever is odd about the start is out of the way. */
        if ((uintptr_t) dst & 2) {
            *VESA_P16(dst) = (uint16_t) raw;
            dst += 2;
            --pixels;
        }
        VesaStosl(dst, (raw & 0xFFFFu) | (raw << 16), (size_t) (pixels >> 1));
        if (pixels & 1) {
            *VESA_P16(dst + (size_t) (pixels - 1) * 2) = (uint16_t) raw;
        }
        break;

    default:
        for (int i = 0; i < pixels; ++i) {
            dst[0] = (uint8_t) raw;
            dst[1] = (uint8_t) (raw >> 8);
            dst[2] = (uint8_t) (raw >> 16);
            dst += 3;
        }
        break;
    }
}

/* memcpy for when one side is the video memory (or both). The ranges must not overlap. */
void VesaCopyBytes(volatile void* dst, const volatile void* src, size_t bytes) {
    size_t words = bytes >> 2;
    size_t rest = bytes & 3;
    __asm__ volatile ("rep movsl" : "+D" (dst), "+S" (src), "+c" (words) : : "memory");
    __asm__ volatile ("rep movsb" : "+D" (dst), "+S" (src), "+c" (rest) : : "memory");
}
