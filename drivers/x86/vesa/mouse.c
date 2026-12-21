#include "vesa.h"

/*
 * ClipDraw gives these a buffer to keep what was under the pointer in (see the capabilities, which say how big
 * the elements of it are: this driver wants what is in the screen's memory, as it is, so that putting it back
 * can't change a pixel). Entry [row * width + column] is for that pixel of the pointer, and the ones that were off
 * the screen are not used.
 */

static inline uint32_t VesaMouseLoad(const void* buffer, int index) {
    return vesa.bytes_pp == 2 ? ((const uint16_t*) buffer)[index] : ((const uint32_t*) buffer)[index];
}

static inline void VesaMouseStore(void* buffer, int index, uint32_t raw) {
    if (vesa.bytes_pp == 2) {
        ((uint16_t*) buffer)[index] = (uint16_t) raw;
    } else {
        ((uint32_t*) buffer)[index] = raw;
    }
}

/* `black` and `white` have a row each, whose bit 31 is the pointer's left column. Black wins over white. */
indirect void VesaDrawMouse(struct graphics_driver*, int x, int y, const uint32_t* black, const uint32_t* white,
    void* restore_buffer, int width, int height) {

    if (width > 32) {
        width = 32;     /* a row is only 32 bits */
    }
    uint32_t raw_black = VesaPack(0xFF000000u);
    uint32_t raw_white = VesaPack(0xFFFFFFFFu);

    for (int row = 0; row < height; ++row) {
        int sy = y + row;
        if (sy < 0 || sy >= vesa.height) {
            continue;
        }
        for (int col = 0; col < width; ++col) {
            int sx = x + col;
            if (sx < 0 || sx >= vesa.width) {
                continue;
            }
            volatile uint8_t* p = VesaPixelAddress(sx, sy);
            VesaMouseStore(restore_buffer, row * width + col, VesaGetRaw(p));

            uint32_t bit = 1u << (31 - col);
            if (black[row] & bit) {
                VesaPutRaw(p, raw_black);
            } else if (white[row] & bit) {
                VesaPutRaw(p, raw_white);
            }
        }
    }
}

indirect void VesaRemoveMouse(struct graphics_driver*, int x, int y, void* restore_buffer, int width, int height) {
    if (width > 32) {
        width = 32;
    }
    for (int row = 0; row < height; ++row) {
        int sy = y + row;
        if (sy < 0 || sy >= vesa.height) {
            continue;
        }
        for (int col = 0; col < width; ++col) {
            int sx = x + col;
            if (sx < 0 || sx >= vesa.width) {
                continue;
            }
            VesaPutRaw(VesaPixelAddress(sx, sy), VesaMouseLoad(restore_buffer, row * width + col));
        }
    }
}
