#include "vesa.h"

/* See gfx_driver.h for the format of the bitmap: strips of 8 columns, a byte a row, the top row first. */
indirect void VesaDrawGlyph(struct graphics_driver*, int x, int y, struct rect bound, uint32_t col,
    int glyph_w_px, int glyph_h, uint8_t* glyph_col_maj_order) {

    if (!IsOpaqueColour(col) || glyph_w_px <= 0 || glyph_h <= 0 || glyph_col_maj_order == NULL) {
        return;
    }

    /* The part of the glyph that is inside the bound, and on the screen. */
    int x1 = x, y1 = y;
    int x2 = x + glyph_w_px, y2 = y + glyph_h;
    if (x1 < bound.x) x1 = bound.x;
    if (y1 < bound.y) y1 = bound.y;
    if (x2 > bound.x + bound.w) x2 = bound.x + bound.w;
    if (y2 > bound.y + bound.h) y2 = bound.y + bound.h;
    if (!VesaClipRect(&x1, &y1, &x2, &y2)) {
        return;
    }

    uint32_t raw = VesaPack(col);
    int bpp = vesa.bytes_pp;

    for (int sy = y1; sy < y2; ++sy) {
        const uint8_t* src = glyph_col_maj_order + (sy - y);
        volatile uint8_t* row = VesaPixelAddress(0, sy);

        /* Strip by strip, which is also what lets the (many) empty ones be skipped in one go. */
        int first_strip = (x1 - x) >> 3;
        int last_strip = (x2 - 1 - x) >> 3;
        for (int strip = first_strip; strip <= last_strip; ++strip) {
            uint8_t bits = src[strip * glyph_h];
            if (bits == 0) {
                continue;
            }
            int strip_x = x + strip * 8;
            for (int k = 0; k < 8; ++k) {
                int px = strip_x + k;
                if (px < x1 || px >= x2) {
                    continue;
                }
                if (bits & (0x80 >> k)) {
                    VesaPutRaw(row + (size_t) px * (size_t) bpp, raw);
                }
            }
        }
    }
}
