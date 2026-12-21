#include <CLIPDRAW/clipdraw_internal.h>
#include <CLIPDRAW/gfx_driver.h>

/*
 * draw_glyph for drivers that don't have their own: fills each horizontal run of set pixels with fill_rect.
 * Same contract as the driver call (see gfx_driver.h), and like the VGA driver it only draws opaque colours.
 */
indirect void CdDrawGlyphFallback(struct graphics_driver* drv, int x, int y, struct rect bound, uint32_t col,
    int glyph_w_px, int glyph_h, uint8_t* glyph_col_maj_order) {
    if ((col >> 24) != 0xFF) return;
    if (glyph_w_px <= 0 || glyph_h <= 0 || !glyph_col_maj_order) return;

    int x1 = x, y1 = y;
    int x2 = x + glyph_w_px, y2 = y + glyph_h;
    if (x1 < bound.x) x1 = bound.x;
    if (y1 < bound.y) y1 = bound.y;
    if (x2 > bound.x + bound.w) x2 = bound.x + bound.w;
    if (y2 > bound.y + bound.h) y2 = bound.y + bound.h;
    if (x1 >= x2 || y1 >= y2) return;

    for (int sy = y1; sy < y2; ++sy) {
        int run_start = -1;
        for (int sx = x1; sx < x2; ++sx) {
            int gx = sx - x;
            bool set = (glyph_col_maj_order[(gx >> 3) * glyph_h + (sy - y)] >> (7 - (gx & 7))) & 1;
            if (set && run_start < 0) {
                run_start = sx;
            } else if (!set && run_start >= 0) {
                drv->fill_rect(drv, run_start, sy, sx, sy + 1, col);
                run_start = -1;
            }
        }
        if (run_start >= 0) {
            drv->fill_rect(drv, run_start, sy, x2, sy + 1, col);
        }
    }
}
