#include "vesa.h"

struct vesa_fb vesa;

/* The video memory is slow to get at, so what is written is written in as few, as wide, goes as possible. */

static inline void VesaStosl(volatile void* dst, uint32_t value, size_t count) {
    __asm__ volatile ("rep stosl" : "+D" (dst), "+c" (count) : "a" (value) : "memory");
}

/*
 * 24 bits a pixel: the bytes are b0, b1, b2, b0, b1, b2... with no alignment, so what is written in a dword depends
 * on where in that it falls. A whole number of dwords is a multiple of 12 bytes, 4 pixels, which has the same bytes in
 * the same places, so those are made once and then stored 3 at a time: a third of the writes (and none of them narrower
 * than the card can take in one) of doing a byte at a time.
 */
static void VesaFillSpan24(volatile uint8_t* dst, int pixels, uint32_t raw) {
    const uint8_t c[3] = { (uint8_t) raw, (uint8_t) (raw >> 8), (uint8_t) (raw >> 16) };
    size_t bytes = (size_t) pixels * 3;
    unsigned phase = 0;         /* which of the 3 is next */

    while (bytes != 0 && ((uintptr_t) dst & 3)) {
        *dst++ = c[phase];
        phase = phase == 2 ? 0 : phase + 1;
        --bytes;
    }

    uint32_t w[3];
    for (unsigned k = 0; k < 3; ++k) {
        unsigned p = (phase + 4 * k) % 3;
        w[k] = (uint32_t) c[p] | ((uint32_t) c[(p + 1) % 3] << 8) | ((uint32_t) c[(p + 2) % 3] << 16)
             | ((uint32_t) c[(p + 3) % 3] << 24);
    }

    while (bytes >= 12) {
        VESA_P32(dst)[0] = w[0];
        VESA_P32(dst)[1] = w[1];
        VESA_P32(dst)[2] = w[2];
        dst += 12;
        bytes -= 12;
    }
    unsigned k = 0;
    while (bytes >= 4) {
        *VESA_P32(dst) = w[k++];
        dst += 4;
        bytes -= 4;
    }
    phase = (phase + 4 * k) % 3;
    while (bytes != 0) {
        *dst++ = c[phase];
        phase = phase == 2 ? 0 : phase + 1;
        --bytes;
    }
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
        VesaFillSpan24(dst, pixels, raw);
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
