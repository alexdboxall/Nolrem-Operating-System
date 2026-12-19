#pragma once

#include <bootloader.h>

/* The most modes we keep (they have to fit in the same page as the rest of what the kernel is handed: see the linker script). */
#define BOOT_MAX_VIDEO_MODES    96

/*
 * The mode that is wanted if there is one, and the closest to it that there is if not. This is what the desktop is
 * laid out for at the moment.
 */
#define BOOT_PREFERRED_WIDTH    1024//640
#define BOOT_PREFERRED_HEIGHT   768 //480

/* The graphics drivers (file names in the SYSTEM folder) that go with each way of leaving the display. */
#define BOOT_FRAMEBUFFER_DRIVER "VESA.SYS"
#define BOOT_VGA_DRIVER         "VGA12H.SYS"

/*
 * Whether the framebuffer driver can draw in a mode. This is what that driver asks of the mode too, so a mode that
 * passes here is not one that the driver gives up on after the display has been switched.
 */
bool BootVideoModeIsUsable(const struct boot_video_mode* mode);

/*
 * The index of the best of the usable modes (the nearest to the preferred size, then the nicest colour), or
 * 'count' if none of them are usable.
 */
size_t BootPickVideoMode(const struct boot_video_mode* modes, size_t count);

/*
 * Chooses the graphics driver, and if it is the framebuffer one, switches the display to the mode it will run in.
 * Fills in 'video' and 'graphics_driver' in the boot structure. This is the last thing to do before the kernel is
 * started, as the text screen is gone after it.
 *
 * With 'allow_framebuffer' false, or if there are no modes (no VBE, nothing linear), or the switch fails, or the
 * driver file isn't there, the display is left alone and the VGA driver is the choice, which does its own setup.
 * 'video' is NULL then.
 */
void BootChooseGraphics(struct kernel_boot_info* info, bool allow_framebuffer);

/* Whether the firmware has any modes at all, for the boot options. Doesn't change anything. */
bool BootHasFramebufferModes(void);
