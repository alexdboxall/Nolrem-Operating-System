#pragma once

#include <common.h>
#include <log.h>
#include <string.h>
#include <kgfx.h>
#include <CLIPDRAW/api.h>

#define TOTAL_ROWS      480
#define BYTES_PER_ROW   80

#define VRAM_BASE       ((volatile uint8_t*) 0xC00A0000)

#define VGA_ATTR_INDEX  0x3C0
#define VGA_ATTR_DATA   0x3C0
#define VGA_MISC_WRITE  0x3C2
#define VGA_SEQ_INDEX   0x3C4
#define VGA_SEQ_DATA    0x3C5
#define VGA_CRTC_INDEX  0x3D4
#define VGA_CRTC_DATA   0x3D5
#define VGA_GC_INDEX    0x3CE
#define VGA_GC_DATA     0x3CF
#define VGA_INSTAT_READ 0x3DA
#define VGA_DAC_WRITE_INDEX 0x3C8
#define VGA_DAC_DATA        0x3C9

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %b0, %w1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %w1, %b0" : "=a"(ret) : "Nd"(port) : "memory");
    return ret;
}

/*
 * Writes `count` bytes of `value` to video memory, as dwords where it can (a dword is 32 pixels). Only for when the
 * byte is wanted exactly as it is: write mode 2 with a bit mask of all ones, where the card takes each byte as a colour
 * for the 8 pixels of it and has no use for what is in the latches, so nothing has to be read first. The dwords are
 * not 4-aligned to begin with, so the bytes before the first aligned one are done singly.
 */
static inline void VgaFillBytes(volatile uint8_t* dst, int count, uint8_t value) {
    while (count > 0 && ((uintptr_t) dst & 3)) {
        *dst++ = value;
        --count;
    }
    size_t dwords = (size_t) count >> 2;
    if (dwords != 0) {
        __asm__ volatile ("rep stosl" : "+D" (dst), "+c" (dwords) : "a" ((uint32_t) value * 0x01010101u) : "memory");
    }
    for (int i = 0; i < (count & 3); ++i) {
        *dst++ = value;
    }
}

void VgaGetDither(uint32_t col, uint8_t* outbuffer);

uint8_t VgaNearestColour(uint32_t col);

void VgaSwitchToMode12h(void);
void VgaReadGlyphs(void);
uint8_t* VgaGetGlyph(char c);
colour_t VgaConvertColourToARGB(int vgacol);
void VgaInitPalette(void);

void VGADrawGlyph(struct graphics_driver*, int x, int y, struct rect bound, uint32_t col,
    int glyph_w_px, int glyph_h, uint8_t* glyph_col_maj_order);
    
struct file;

void VgaInvertRect(struct graphics_driver*, int x1, int y1, int x2, int y2, bool half);
void VgaScrollRect(struct graphics_driver*, int x_start, int y_start, int x_end, int y_end, int delta_y);
void VgaPutSolidRect(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t colour);
void VgaPutBrushRect(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t primary,
    uint32_t secondary, uint8_t* pattern);
void VgaPenLine(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t colour, int thickness, uint8_t* pattern, int pat_width, int pat_height);
void VGADrawMouse(struct graphics_driver*, int x, int y, const uint32_t* black, const uint32_t* white, void* _restore_buffer, int width, int height);
void VGARemoveMouse(struct graphics_driver*, int x, int y, void* _restore_buffer, int width, int height);
struct compat_bitmap* VGACreateCompatibleBitmap(struct graphics_driver*, struct file* file,
                                                 int target_w, int target_h);
void VGABitmapBlit(struct graphics_driver*, struct compat_bitmap* bmp,
                    struct rect src, struct point dest);