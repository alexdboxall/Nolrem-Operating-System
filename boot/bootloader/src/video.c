#include <bootloader.h>
#include <util.h>
#include <video.h>

static struct boot_video_mode video_modes[BOOT_MAX_VIDEO_MODES];
static struct boot_video video;

/*
 * This is also where the driver names are copied from. There is no string.h here, and nothing in this file can
 * be allowed to turn into a call to something that isn't (so no structure assignments either).
 */
static void CopyString(char* dst, size_t dst_size, const char* src) {
    size_t i = 0;
    while (i + 1 < dst_size && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

bool BootVideoModeIsUsable(const struct boot_video_mode* m) {
    size_t info = m->info;
    if (BOOTVIDEO_VGA_TEXT(info) || BOOTVIDEO_VGA_16(info) || BOOTVIDEO_BANKED(info)) {
        return false;
    }
    if (m->framebuffer == NULL) {
        return false;
    }

    size_t bpp = BOOTVIDEO_GET_BPP(info);
    if (bpp != 15 && bpp != 16 && bpp != 24 && bpp != 32) {
        return false;
    }
    size_t bytes = (bpp + 7) / 8;

    if (m->width < BOOT_PREFERRED_WIDTH || m->height < BOOT_PREFERRED_HEIGHT || m->width > 0xFFFF || m->height > 0xFFFF) {
        return false;
    }
    if (m->pitch < m->width * bytes || m->pitch > 0xFFFFFFFFu / m->height) {
        return false;
    }

    const uint8_t sizes[3] = { m->red_size, m->green_size, m->blue_size };
    const uint8_t positions[3] = { m->red_pos, m->green_pos, m->blue_pos };
    for (int i = 0; i < 3; ++i) {
        if (sizes[i] < 1 || sizes[i] > 8 || positions[i] + sizes[i] > bytes * 8) {
            return false;
        }
    }
    return true;
}

/* Lower is better. */
static size_t DistanceFromPreferred(const struct boot_video_mode* m) {
    if (m->width == BOOT_PREFERRED_WIDTH && m->height == BOOT_PREFERRED_HEIGHT) {
        return 0;
    }
    /* (Both are at least the preferred size, and at most 0xFFFF each, so this fits.) */
    size_t area = (m->width - BOOT_PREFERRED_WIDTH) + (m->height - BOOT_PREFERRED_HEIGHT);
    return 1 + area;
}

/* Lower is better: 32 bits is the exact colour that the drawing is done in, 16 is the quickest to draw. */
static int DepthRank(size_t bpp) {
    switch (bpp) {
    case 32: return 0;
    case 16: return 1;
    case 24: return 2;
    default: return 3;
    }
}

size_t BootPickVideoMode(const struct boot_video_mode* modes, size_t count) {
    size_t best = count;
    for (size_t i = 0; i < count; ++i) {
        if (!BootVideoModeIsUsable(&modes[i])) {
            continue;
        }
        if (best == count) {
            best = i;
            continue;
        }
        size_t d1 = DistanceFromPreferred(&modes[i]);
        size_t d2 = DistanceFromPreferred(&modes[best]);
        if (d1 != d2) {
            if (d1 < d2) {
                best = i;
            }
            continue;
        }
        if (DepthRank(BOOTVIDEO_GET_BPP(modes[i].info)) < DepthRank(BOOTVIDEO_GET_BPP(modes[best].info))) {
            best = i;
        }
    }
    return best;
}

bool BootHasFramebufferModes(void) {
    return GetFw()->get_video_modes != NULL && GetFw()->get_video_modes(video_modes, BOOT_MAX_VIDEO_MODES) != 0;
}

void BootChooseGraphics(struct kernel_boot_info* info, bool allow_framebuffer) {
    info->video = NULL;
    CopyString(info->graphics_driver, sizeof(info->graphics_driver), BOOT_VGA_DRIVER);

    if (!allow_framebuffer || GetFw()->get_video_modes == NULL || GetFw()->set_video_mode == NULL) {
        return;
    }
    if (!DoesFileExist("System/" BOOT_FRAMEBUFFER_DRIVER)) {
        return;
    }

    size_t count = GetFw()->get_video_modes(video_modes, BOOT_MAX_VIDEO_MODES);
    if (count > BOOT_MAX_VIDEO_MODES) {
        count = BOOT_MAX_VIDEO_MODES;
    }
    size_t best = BootPickVideoMode(video_modes, count);
    if (best == count) {
        return;
    }

    if (GetFw()->set_video_mode(video_modes[best].firmware_id) != 0) {
        return;
    }

    video.current_mode = best;
    video.total_modes = count;
    video.framebuffer = video_modes[best].framebuffer;
    video.all_modes = video_modes;
    info->video = &video;
    CopyString(info->graphics_driver, sizeof(info->graphics_driver), BOOT_FRAMEBUFFER_DRIVER);
}
