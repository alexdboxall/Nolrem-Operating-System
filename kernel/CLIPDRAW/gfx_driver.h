#pragma once

#include <stdint.h>
#include "clipdraw_internal.h"

struct compat_bitmap;

#define GFXCAPS_CAN_READPIXELS  (1 << 0)

#define MOUSE_BUFFER_FULL_ARGB  0
#define MOUSE_BUFFER_UINT8      1
#define MOUSE_BUFFER_UINT16     2

struct graphics_capabilities {
    char name[32];
    uint16_t screen_w_mm;
    uint16_t screen_h_mm;
    uint16_t screen_w_px;
    uint16_t screen_h_px;
    uint32_t bits_per_pixel : 8;
    uint32_t desired_mouse_restore_buffer_mode : 2;
    uint32_t flags : 22;
};

struct graphics_driver {
    void* mouse_restore_buffer;      // ALLOCATED BY KERNEL THE FIRST TIME IT IS USED
    void (*fill_rect)(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t col);
    void (*brush_rect)(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t primary, uint32_t secondary, uint8_t* pattern);
    void (*invert_rect)(struct graphics_driver*, int x1, int y1, int x2, int y2, bool half);
    void (*scroll_rect)(struct graphics_driver*, int x1, int y1, int x2, int y2, int delta_y);
    uint32_t (*read_pixel)(struct graphics_driver*, int x, int y);
    struct graphics_capabilities (*get_capabilities)(struct graphics_driver*);
    void (*log)(char c);
    void (*panic)(const char* s);
    /*
     * Draws the set bits of a 1-bit-per-pixel bitmap in the solid colour `col`, leaving the other pixels alone.
     *
     * The bitmap is `glyph_w_px` x `glyph_h` pixels with its top left at (x, y). It is stored in strips of 8
     * columns: strip k (columns 8k..8k+7) is `glyph_h` consecutive bytes, one per row, top row first, with the
     * leftmost pixel of the strip in bit 7. Nothing outside `bound` (nor off the screen) may be touched.
     * Drivers that leave this NULL get a fallback built on fill_rect.
     */
    void (*draw_glyph)(struct graphics_driver*, int x, int y, struct rect bound, uint32_t col, int glyph_w_px, int glyph_h, uint8_t* glyph_col_maj_order);
    void (*thin_line)(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t colour);
    void (*solid_line)(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t colour, int thickness);
    void (*pen_line)(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t colour, int thickness, uint8_t* pattern, int pat_width, int pat_height, bool inv_instead);
    void (*draw_mouse)(struct graphics_driver*, int x, int y, const uint32_t* black, const uint32_t* white, void* restore_buffer, int width, int height);
    void (*remove_mouse)(struct graphics_driver*, int x, int y, void* _restore_buffer, int width, int height);
    struct compat_bitmap* (*create_compatible_bitmap)(struct graphics_driver*, struct file* bmp_data, int target_width, int target_height);
    
    /* DRIVERS ARE RESPONSIBLE FOR CALLING     
            CdStartVideoUpdate(dest.x, dest.y, dest.x + src.w, dest.y + src.h);
            CdEndVideoUpdate(dest.x, dest.y, dest.x + src.w, dest.y + src.h);
        THEMSELVES, WITHIN THE blit_compatible_bitmap CALL. THIS LETS THEM WIRE
        IN MEMORY, THEN START THE UPDATE - THIS PREVENTS PAGE FAULTS LOADING
        THINGS IN OVER A LOCK HOLD (WHICH MAKES THE HARDFAULT HANDLER UGLIER)
    */
    void (*blit_compatible_bitmap)(struct graphics_driver*, struct compat_bitmap* bmp, struct rect src, struct point dst);

    /*
     * Draws a line of text in the driver's own built in font (the one that `log` and `panic` use), with its top left at
     * (x, y), in the solid colour `col`, at a size of `pt` points (8 is the font's own size). It draws straight onto the
     * screen, without being clipped to anything else (only the screen).
     *
     * It is for what has to work without the rest of ClipDraw (fonts, regions, device contexts): the system error
     * box, and debugging. Anything else should use CdDrawTextLine. Drivers without such a font leave this NULL, and
     * whoever wants it has to cope with that.
     */
    void (*draw_string)(struct graphics_driver*, int x, int y, int pt, uint32_t col, const char* s, bool bold, bool italic);
};
