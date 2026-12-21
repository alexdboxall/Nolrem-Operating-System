#include <CLIPDRAW/clipdraw_internal.h>
#include <CLIPDRAW/gfx_driver.h>

#include <log.h>

indirect void CdBrushRectFallback(struct graphics_driver* drv, int x1, int y1, int x2, int y2, colour_t primary, colour_t secondary, uint8_t* pattern) {
    CdStartVideoUpdate(x1, y1, x2, y2);
    while (y1 < y2) {
        uint8_t row_pattern = pattern[y1 & 7];

        if (row_pattern == 0) {
            drv->fill_rect(drv, x1, y1, x2, y1 + 1, secondary);

        } else if (row_pattern == 0xFF) {
            drv->fill_rect(drv, x1, y1, x2, y1 + 1, primary);

        } else {
            for (int x = x1; x < x2; ++x) {
                colour_t col = secondary;
                if (row_pattern & (1 << (7 - (x & 7)))) {
                    col = primary;
                }
                drv->fill_rect(drv, x, y1, x + 1, y1 + 1, col);
            }
        }
        ++y1;
    }
    CdEndVideoUpdate(x1, y1, x2, y2);
}

