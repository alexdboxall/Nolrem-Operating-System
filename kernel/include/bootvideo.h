#pragma once

#include <stdint.h>
#include <stdbool.h>

/*
 * The linear framebuffer that the bootloader left the display in (a VESA mode, set before the kernel started), as
 * a graphics driver needs to know it. Everything is as the card reports it (VBE's mode information block has the
 * same fields), nothing is worked out from anything else.
 *
 * Only modes with direct colour are described here (there is no palette to set up), and the memory has to be one
 * flat range: a banked mode isn't one.
 */
struct video_mode_info {
    uint32_t framebuffer;       /* physical address of the top left pixel */
    uint32_t width;             /* pixels */
    uint32_t height;
    uint32_t pitch;             /* bytes from the start of one line to the start of the next (more than width * pixel size when padded) */
    uint8_t  bits_per_pixel;    /* what a pixel takes up in memory, padding included: 15, 16, 24 or 32 (15 and 16 both take 2 bytes) */

    /* Where the colour is in a pixel. A channel is 'size' bits wide, and its lowest bit is bit 'pos' of the pixel. */
    uint8_t  red_size,   red_pos;
    uint8_t  green_size, green_pos;
    uint8_t  blue_size,  blue_pos;
};

struct kernel_boot_info;

/*
 * Takes a copy of the mode (and the name of the graphics driver) out of what the bootloader gave us. A bootloader
 * that set no mode is fine (there is just no mode then). Early: it has to be before the memory it is in is reused.
 */
void KeInitBootVideo(const struct kernel_boot_info* boot_info);

/*
 * The file name, in the SYSTEM folder, of the graphics driver that the bootloader chose to go with the display's
 * mode, like "VESA.SYS". "VGA12H.SYS" if it didn't say. Never NULL or empty.
 */
const char* KeGetBootGraphicsDriverName(void);

/* Fills in 'out' and returns true, or returns false if the system wasn't started in a linear framebuffer mode. */
bool KeGetBootVideoMode(struct video_mode_info* out);
