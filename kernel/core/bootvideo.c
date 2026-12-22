#include <common.h>
#include <bootvideo.h>
#include <bootloader.h>
#include <arch.h>
#include <string.h>

static struct video_mode_info boot_mode;
static bool have_boot_mode = false;

/*
 * A bootloader that doesn't say where the colour is in a pixel (a channel size 
 * of 0 all round) gets the usual layout for that depth. 
 */
static pageable bool KeFillColourLayout(struct video_mode_info* m) {
    switch (m->bits_per_pixel) {
    case 32:
    case 24:
        m->red_size = 8;   m->red_pos = 16;
        m->green_size = 8; m->green_pos = 8;
        m->blue_size = 8;  m->blue_pos = 0;
        return true;
    case 16:
        m->red_size = 5;   m->red_pos = 11;
        m->green_size = 6; m->green_pos = 5;
        m->blue_size = 5;  m->blue_pos = 0;
        return true;
    case 15:
        m->red_size = 5;   m->red_pos = 10;
        m->green_size = 5; m->green_pos = 5;
        m->blue_size = 5;  m->blue_pos = 0;
        return true;
    default:
        /* 8 bits and fewer are paletted */
        return false;
    }
}

/* 
 * The filepath of the driver for the boot graphics driver. This is set by the 
 * bootloader to match the video mode it set. The x86 fallback is VGA mode 12.
 * Set by `KeInitBootGraphicsDriver`.
 */
static char graphics_driver[sizeof(((struct kernel_boot_info*) 0)->graphics_driver)] = "VGA12H.SYS";

/* 
 * Loads the bootloader's information about the graphics driver to load into
 * kernel memory. 
 */
static pageable void KeLoadBootGraphicsDriverName(const struct kernel_boot_info* boot_info) {
    const char* name = boot_info->graphics_driver;
    size_t len = 0;
    while (len < sizeof(graphics_driver) - 1 && name[len] != '\0' && name[len] != '/' && name[len] != ':') {
        graphics_driver[len] = name[len];
        ++len;
    }
    if (len == 0) {
        /* Use the default if the bootloader didn't provide anything. */
        return;
    }
    graphics_driver[len] = '\0';
}

/*
 * The pointers in what the bootloader hands over are physical addresses, like 
 * the RAM table's: the first 'ARCH_KRNL_MAPPING_BASE' bytes of them are what 
 * the kernel sees from there up.
 */
pageable void KeInitBootVideo(const struct kernel_boot_info* boot_info) {
    have_boot_mode = false;
    KeLoadBootGraphicsDriverName(boot_info);

    if (boot_info->video == NULL) {
        return;
    }
    const struct boot_video* video = (const struct boot_video*) ((size_t) boot_info->video + ARCH_KRNL_MAPPING_BASE);
    if (video->all_modes == NULL || video->current_mode >= video->total_modes || video->framebuffer == NULL) {
        return;
    }
    const struct boot_video_mode* modes = (const struct boot_video_mode*) ((size_t) video->all_modes + ARCH_KRNL_MAPPING_BASE);
    const struct boot_video_mode* mode = &modes[video->current_mode];

    size_t info = mode->info;
    if (BOOTVIDEO_VGA_TEXT(info) || BOOTVIDEO_VGA_16(info) || BOOTVIDEO_BANKED(info)) {
        return;
    }

    struct video_mode_info m;
    memset(&m, 0, sizeof(m));
    m.framebuffer = (uint32_t) (size_t) video->framebuffer;
    m.width = (uint32_t) mode->width;
    m.height = (uint32_t) mode->height;
    m.pitch = (uint32_t) mode->pitch;
    m.bits_per_pixel = (uint8_t) BOOTVIDEO_GET_BPP(info);
    m.red_size = mode->red_size;     m.red_pos = mode->red_pos;
    m.green_size = mode->green_size; m.green_pos = mode->green_pos;
    m.blue_size = mode->blue_size;   m.blue_pos = mode->blue_pos;
    if (m.red_size == 0 && m.green_size == 0 && m.blue_size == 0 && !KeFillColourLayout(&m)) {
        return;
    }
    boot_mode = m;
    have_boot_mode = true;
}

export pageable const char* KeGetBootGraphicsDriverName(void) {
    return graphics_driver;
}

export pageable bool KeGetBootVideoMode(struct video_mode_info* out) {
    if (!have_boot_mode || out == NULL) {
        return false;
    }
    *out = boot_mode;
    return true;
}
