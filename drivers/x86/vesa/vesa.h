#pragma once

#include <common.h>
#include <log.h>
#include <string.h>
#include <kgfx.h>
#include <bootvideo.h>
#include <CLIPDRAW/api.h>

/*
 * The framebuffer the driver draws in. Set up once by InitDriver() and not changed after that, so everything else
 * can read it without a lock.
 *
 * Only direct colour is handled: a pixel is 2 (15 or 16 bits), 3 or 4 bytes, with the red, green and blue fields
 * wherever the card put them. Colours come in as 0xAARRGGBB, and are packed by VesaPack().
 */
struct vesa_fb {
    volatile uint8_t* base;     /* the top left pixel */
    int width;
    int height;
    int pitch;                  /* bytes per line */
    int bytes_pp;               /* 2, 3 or 4 */
    int colour_bits;            /* red + green + blue bits (what the user can tell apart): 15, 16 or 24 */
    uint8_t red_size, red_pos;
    uint8_t green_size, green_pos;
    uint8_t blue_size, blue_pos;
    uint32_t colour_mask;       /* every bit of a pixel that is colour (what inverting flips) */
    bool plain_xrgb;            /* 32 bits, 8:8:8 at 16, 8 and 0: packing is just dropping the alpha */
};

extern struct vesa_fb vesa;

/* The pointer casts below are to places that need not be aligned, which is fine on x86. */
#define VESA_P16(p)     ((volatile uint16_t*) (uintptr_t) (p))
#define VESA_P32(p)     ((volatile uint32_t*) (uintptr_t) (p))

/* ARGB (alpha ignored) to what a pixel holds. */
static inline uint32_t VesaPack(uint32_t argb) {
    if (vesa.plain_xrgb) {
        return argb & 0xFFFFFFu;
    }
    uint32_t r = (argb >> 16) & 0xFF;
    uint32_t g = (argb >> 8) & 0xFF;
    uint32_t b = argb & 0xFF;
    return ((r >> (8 - vesa.red_size)) << vesa.red_pos)
         | ((g >> (8 - vesa.green_size)) << vesa.green_pos)
         | ((b >> (8 - vesa.blue_size)) << vesa.blue_pos);
}

/* A channel of 'size' bits stretched to 8 (so that the biggest value comes out as 255, not 248). */
static inline uint32_t VesaExpandChannel(uint32_t v, int size) {
    if (size >= 8) {
        return v;
    }
    uint32_t out = v << (8 - size);
    out |= out >> size;
    out |= out >> (size * 2);
    out |= out >> (size * 4);
    return out & 0xFF;
}

/* What a pixel holds, to opaque ARGB. */
static inline uint32_t VesaUnpack(uint32_t px) {
    uint32_t r = (px >> vesa.red_pos)   & ((1u << vesa.red_size) - 1);
    uint32_t g = (px >> vesa.green_pos) & ((1u << vesa.green_size) - 1);
    uint32_t b = (px >> vesa.blue_pos)  & ((1u << vesa.blue_size) - 1);
    return 0xFF000000u
         | (VesaExpandChannel(r, vesa.red_size) << 16)
         | (VesaExpandChannel(g, vesa.green_size) << 8)
         | VesaExpandChannel(b, vesa.blue_size);
}

static inline volatile uint8_t* VesaPixelAddress(int x, int y) {
    return vesa.base + (size_t) y * (size_t) vesa.pitch + (size_t) x * (size_t) vesa.bytes_pp;
}

/* One pixel, as stored. */
static inline uint32_t VesaGetRaw(volatile uint8_t* p) {
    switch (vesa.bytes_pp) {
    case 2:  return *VESA_P16(p);
    case 4:  return *VESA_P32(p);
    default: return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16);
    }
}

static inline void VesaPutRaw(volatile uint8_t* p, uint32_t px) {
    switch (vesa.bytes_pp) {
    case 2:  *VESA_P16(p) = (uint16_t) px; break;
    case 4:  *VESA_P32(p) = px; break;
    default: p[0] = (uint8_t) px; p[1] = (uint8_t) (px >> 8); p[2] = (uint8_t) (px >> 16); break;
    }
}

/* Clears the part of the rectangle that is off the screen. Returns false if nothing is left. */
static inline bool VesaClipRect(int* x1, int* y1, int* x2, int* y2) {
    if (*x1 < 0) *x1 = 0;
    if (*y1 < 0) *y1 = 0;
    if (*x2 > vesa.width) *x2 = vesa.width;
    if (*y2 > vesa.height) *y2 = vesa.height;
    return *x1 < *x2 && *y1 < *y2;
}

/* Spans this many pixels wide or less are stored a pixel at a time, not with a REP (see VesaFillRect()). */
#define VESA_NARROW_PIXELS  8

/* pixel.c: the memory moving that everything else is built on. */
void VesaFillSpan(volatile uint8_t* dst, int pixels, uint32_t raw);
void VesaCopyBytes(volatile void* dst, const volatile void* src, size_t bytes);

/* rect.c */
void VesaFillRect(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t colour);
void VesaBrushRect(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t primary,
    uint32_t secondary, uint8_t* pattern);
void VesaInvertRect(struct graphics_driver*, int x1, int y1, int x2, int y2, bool half);
void VesaScrollRect(struct graphics_driver*, int x1, int y1, int x2, int y2, int delta_y);
uint32_t VesaReadPixel(struct graphics_driver*, int x, int y);

/* glyph.c */
void VesaDrawGlyph(struct graphics_driver*, int x, int y, struct rect bound, uint32_t col,
    int glyph_w_px, int glyph_h, uint8_t* glyph_col_maj_order);

/* mouse.c */
void VesaDrawMouse(struct graphics_driver*, int x, int y, const uint32_t* black, const uint32_t* white,
    void* restore_buffer, int width, int height);
void VesaRemoveMouse(struct graphics_driver*, int x, int y, void* restore_buffer, int width, int height);

/* bitmap.c */
struct file;
struct compat_bitmap* VesaCreateCompatibleBitmap(struct graphics_driver*, struct file* file, int target_w, int target_h);
void VesaBitmapBlit(struct graphics_driver*, struct compat_bitmap* bmp, struct rect src, struct point dest);
