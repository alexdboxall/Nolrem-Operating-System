#include "vesa.h"
#include <arch.h>
#include <vmm.h>
#include <driver_includeonce.h>

/*
 * VESA.SYS: a graphics driver for a linear framebuffer in a direct colour mode (15, 16, 24 or 32 bits a pixel), at
 * whatever size the bootloader set. The mode is set before the kernel starts, and this driver only draws in it (see
 * bootvideo.h for what it is told). It doesn't change the mode, and doesn't do banked modes or paletted ones.
 *
 * There is no font here, so the kernel's log and the panic message don't appear on the screen (log, panic and
 * draw_string are left NULL, which is how ClipDraw knows). Lines are drawn by ClipDraw's own, on top of fill_rect.
 */

indirect static struct graphics_capabilities VesaGetCapabilities(struct graphics_driver*) {
    struct graphics_capabilities caps;
    memset(&caps, 0, sizeof(caps));
    caps.screen_w_px = (uint16_t) vesa.width;
    caps.screen_h_px = (uint16_t) vesa.height;
    /* The screen's size isn't known, so this is what it would be at 96 pixels to the inch. */
    caps.screen_w_mm = (uint16_t) ((vesa.width * 127) / 480);
    caps.screen_h_mm = (uint16_t) ((vesa.height * 127) / 480);
    caps.bits_per_pixel = (uint32_t) vesa.colour_bits;
    caps.flags = GFXCAPS_CAN_READPIXELS;
    /* What the pointer saves is what is in the screen's memory, so a pixel of 2 bytes takes half the room. */
    caps.desired_mouse_restore_buffer_mode = vesa.bytes_pp == 2 ? MOUSE_BUFFER_UINT16 : MOUSE_BUFFER_FULL_ARGB;
    strcpy(caps.name, "VESA framebuffer");
    return caps;
}

/* Fills in `vesa` from the mode, if it is one that this driver can draw in. */
static pageable bool VesaCheckMode(const struct video_mode_info* m) {
    if (m->framebuffer == 0 || m->width == 0 || m->height == 0 || m->width > 0xFFFF || m->height > 0xFFFF) {
        return false;
    }
    if (m->bits_per_pixel != 15 && m->bits_per_pixel != 16 && m->bits_per_pixel != 24 && m->bits_per_pixel != 32) {
        return false;
    }
    int bytes = (m->bits_per_pixel + 7) / 8;
    if (m->pitch < m->width * (uint32_t) bytes) {
        return false;
    }
    const uint8_t sizes[3] = { m->red_size, m->green_size, m->blue_size };
    const uint8_t positions[3] = { m->red_pos, m->green_pos, m->blue_pos };
    uint32_t mask = 0;
    for (int i = 0; i < 3; ++i) {
        if (sizes[i] < 1 || sizes[i] > 8 || positions[i] + sizes[i] > bytes * 8) {
            return false;
        }
        mask |= ((1u << sizes[i]) - 1) << positions[i];
    }

    vesa.width = (int) m->width;
    vesa.height = (int) m->height;
    vesa.pitch = (int) m->pitch;
    vesa.bytes_pp = bytes;
    vesa.red_size = m->red_size;     vesa.red_pos = m->red_pos;
    vesa.green_size = m->green_size; vesa.green_pos = m->green_pos;
    vesa.blue_size = m->blue_size;   vesa.blue_pos = m->blue_pos;
    vesa.colour_bits = m->red_size + m->green_size + m->blue_size;
    vesa.colour_mask = mask;
    vesa.plain_xrgb = bytes == 4 && m->red_size == 8 && m->green_size == 8 && m->blue_size == 8
                   && m->red_pos == 16 && m->green_pos == 8 && m->blue_pos == 0;
    return true;
}

/* Maps the screen's memory into the kernel, and touches all of it so that no page of it is first used mid-drawing. */
static pageable bool VesaMapFramebuffer(const struct video_mode_info* m) {
    size_t phys = m->framebuffer & ~(size_t) (PAGE_SIZE - 1);
    size_t offset = m->framebuffer - phys;
    size_t bytes = offset + (size_t) (vesa.height - 1) * (size_t) vesa.pitch + (size_t) vesa.width * (size_t) vesa.bytes_pp;

    uint8_t* virt = KeAllocFixedMemory(phys, bytes, VP_WRITE);
    if (virt == NULL) {
        return false;
    }
    for (size_t at = 0; at < bytes; at += PAGE_SIZE) {
        (void) *(volatile uint8_t*) (virt + at);
    }
    vesa.base = virt + offset;
    return true;
}

indirect export pageable void InitDriver(void) {
    struct video_mode_info mode;
    if (!KeGetBootVideoMode(&mode)) {
        KeLogPrintf("VESA: the system wasn't started in a linear framebuffer mode\n");
        return;
    }
    if (!VesaCheckMode(&mode)) {
        KeLogPrintf("VESA: can't draw in this mode (%d x %d, %d bits)\n", (int) mode.width, (int) mode.height, (int) mode.bits_per_pixel);
        return;
    }
    if (!VesaMapFramebuffer(&mode)) {
        KeLogPrintf("VESA: couldn't map the framebuffer at %x\n", (unsigned) mode.framebuffer);
        return;
    }

    /* Everything that isn't set has to be NULL: that is how ClipDraw knows to use its own. */
    struct graphics_driver drv;
    memset(&drv, 0, sizeof(drv));
    drv.fill_rect = VesaFillRect;
    drv.brush_rect = VesaBrushRect;
    drv.invert_rect = VesaInvertRect;
    drv.scroll_rect = VesaScrollRect;
    drv.read_pixel = VesaReadPixel;
    drv.get_capabilities = VesaGetCapabilities;
    drv.draw_glyph = VesaDrawGlyph;
    drv.draw_mouse = VesaDrawMouse;
    drv.remove_mouse = VesaRemoveMouse;
    drv.create_compatible_bitmap = VesaCreateCompatibleBitmap;
    drv.blit_compatible_bitmap = VesaBitmapBlit;
    KeRegisterPrimaryGraphicsDriver(drv);

    VesaFillRect(NULL, 0, 0, vesa.width, vesa.height, BlackColour());
    KeLogPrintf("VESA: %d x %d, %d bits a pixel\n", vesa.width, vesa.height, (int) mode.bits_per_pixel);
}
