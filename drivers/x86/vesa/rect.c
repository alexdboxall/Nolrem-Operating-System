#include "vesa.h"

indirect void VesaFillRect(struct graphics_driver*, int x1, int y1, int x2, int y2, uint32_t colour) {
    if (!IsOpaqueColour(colour)) {
        return;
    }
    if (!VesaClipRect(&x1, &y1, &x2, &y2)) {
        return;
    }
    uint32_t raw = VesaPack(colour);
    int count = x2 - x1;
    volatile uint8_t* row = VesaPixelAddress(x1, y1);

    /*
     * ClipDraw draws its lines with this, so a lot of what it is asked for is a pixel or two wide, and for those the cost
     * is all in the going round: the call, the choice of size, and the REP's start-up (several clocks, before the first
     * store, on a 486) are all more than the stores. So they are done here, with the choice made once.
     */
    if (count <= VESA_NARROW_PIXELS && vesa.bytes_pp != 3) {
        if (vesa.bytes_pp == 4) {
            for (int y = y1; y < y2; ++y) {
                for (int i = 0; i < count; ++i) {
                    VESA_P32(row)[i] = raw;
                }
                row += vesa.pitch;
            }
        } else {
            for (int y = y1; y < y2; ++y) {
                for (int i = 0; i < count; ++i) {
                    VESA_P16(row)[i] = (uint16_t) raw;
                }
                row += vesa.pitch;
            }
        }
        return;
    }

    for (int y = y1; y < y2; ++y) {
        VesaFillSpan(row, count, raw);
        row += vesa.pitch;
    }
}

/*
 * `pattern` is 8 rows of 8 pixels (bit 7 of a row is its leftmost pixel), repeated across the whole screen (so it is
 * lined up with pixel (0, 0), not with the rectangle). A set bit is the primary colour and a clear one is the
 * secondary. A colour that isn't opaque leaves its pixels alone.
 */
indirect void VesaBrushRect(struct graphics_driver* drv, int x1, int y1, int x2, int y2, uint32_t primary,
    uint32_t secondary, uint8_t* pattern) {

    bool primary_opaque = IsOpaqueColour(primary);
    bool secondary_opaque = IsOpaqueColour(secondary);
    if (!primary_opaque && !secondary_opaque) {
        return;
    }
    if (primary == secondary) {
        VesaFillRect(drv, x1, y1, x2, y2, primary);
        return;
    }
    if (!VesaClipRect(&x1, &y1, &x2, &y2)) {
        return;
    }

    uint32_t raw_primary = VesaPack(primary);
    uint32_t raw_secondary = VesaPack(secondary);
    int bpp = vesa.bytes_pp;

    volatile uint8_t* row = VesaPixelAddress(x1, y1);
    for (int y = y1; y < y2; ++y) {
        uint8_t sel = pattern[y & 7];
        volatile uint8_t* p = row;
        for (int x = x1; x < x2; ++x) {
            bool use_primary = (sel >> (7 - (x & 7))) & 1;
            if (use_primary ? primary_opaque : secondary_opaque) {
                VesaPutRaw(p, use_primary ? raw_primary : raw_secondary);
            }
            p += bpp;
        }
        row += vesa.pitch;
    }
}

/*
 * Flips every colour bit. `half` does it to every other pixel, in a chequerboard (the ones where x + y is even), so
 * that doing it twice, or once on top of a half one, is still sensible.
 */
indirect void VesaInvertRect(struct graphics_driver*, int x1, int y1, int x2, int y2, bool half) {
    if (!VesaClipRect(&x1, &y1, &x2, &y2)) {
        return;
    }
    uint32_t mask = vesa.colour_mask;
    int bpp = vesa.bytes_pp;

    volatile uint8_t* row = VesaPixelAddress(x1, y1);
    for (int y = y1; y < y2; ++y) {
        volatile uint8_t* p = row;
        if (!half && bpp == 4) {
            for (int x = x1; x < x2; ++x) {
                *VESA_P32(p) ^= mask;
                p += 4;
            }
        } else {
            int x = x1;
            if (half && ((x1 + y) & 1)) {
                /* Start on a pixel that is to be done. */
                ++x;
                p += bpp;
            }
            int step = half ? 2 : 1;
            for (; x < x2; x += step) {
                VesaPutRaw(p, VesaGetRaw(p) ^ mask);
                p += bpp * step;
            }
        }
        row += vesa.pitch;
    }
}

/*
 * Moves what is in the rectangle (x1, y1) to (x2, y2), not including the right and bottom edge, up by `delta_y`
 * lines (down if it is negative), and fills what that leaves with black. Nothing outside the rectangle is touched.
 */
indirect void VesaScrollRect(struct graphics_driver*, int x1, int y1, int x2, int y2, int delta_y) {
    if (delta_y == 0 || !VesaClipRect(&x1, &y1, &x2, &y2)) {
        return;
    }
    int height = y2 - y1;
    int count = x2 - x1;
    size_t bytes = (size_t) count * (size_t) vesa.bytes_pp;
    uint32_t black = VesaPack(0xFF000000u);

    int distance = delta_y < 0 ? -delta_y : delta_y;
    if (distance >= height) {
        for (int y = y1; y < y2; ++y) {
            VesaFillSpan(VesaPixelAddress(x1, y), count, black);
        }
        return;
    }

    if (delta_y > 0) {
        /* Top first, so that nothing is copied from after it has been written over. */
        for (int y = y1; y < y2 - distance; ++y) {
            VesaCopyBytes(VesaPixelAddress(x1, y), VesaPixelAddress(x1, y + distance), bytes);
        }
        for (int y = y2 - distance; y < y2; ++y) {
            VesaFillSpan(VesaPixelAddress(x1, y), count, black);
        }
    } else {
        for (int y = y2 - 1; y >= y1 + distance; --y) {
            VesaCopyBytes(VesaPixelAddress(x1, y), VesaPixelAddress(x1, y - distance), bytes);
        }
        for (int y = y1; y < y1 + distance; ++y) {
            VesaFillSpan(VesaPixelAddress(x1, y), count, black);
        }
    }
}

/* Opaque black for anywhere that isn't on the screen. */
indirect uint32_t VesaReadPixel(struct graphics_driver*, int x, int y) {
    if (x < 0 || y < 0 || x >= vesa.width || y >= vesa.height) {
        return 0xFF000000u;
    }
    return VesaUnpack(VesaGetRaw(VesaPixelAddress(x, y)));
}
