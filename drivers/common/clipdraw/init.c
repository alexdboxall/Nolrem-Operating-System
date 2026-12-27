
#include <CLIPDRAW/clipdraw_internal.h>
#include <reclaim.h>
#include <kgfx.h>
#include <bootvideo.h>
#include <string.h>
#include <module.h>
#include <vmm.h>
#include <log.h>
#include <panic.h>
#include <driver_includeonce.h>

/*
 * ClipDraw doesn't know how to drive any particular graphics hardware: that is what a graphics driver is, and it
 * is a module (a .SYS file, see the drivers folder). Loading it, and running its InitDriver(), is up to us. The
 * driver gives the kernel what it draws with by calling KeRegisterPrimaryGraphicsDriver() from there.
 *
 * Which one is up to the bootloader, as it is what chose the display's mode: it names the driver that goes with
 * it (VESA.SYS if it left the display in a framebuffer mode, VGA12H.SYS if not). If that one can't be used after
 * all (it isn't there, or it won't work with the mode it finds), the plain VGA one is the last resort.
 *
 * The one that is used stays loaded for as long as the system is running (the kernel's log and panic output go
 * through it), so the module is never closed. (Neither is one that didn't register: it is small, and only costs
 * address space.)
 */
#define CD_GRAPHICS_DRIVER_FOLDER   "drv0:/SYSTEM/"
#define CD_FALLBACK_DRIVER          "VGA12H.SYS"

static pageable bool CdTryGraphicsDriver(const char* name) {
    char path[sizeof(CD_GRAPHICS_DRIVER_FOLDER) + 32];
    if (strlen(name) >= 32) {
        return false;
    }
    strcpy(path, CD_GRAPHICS_DRIVER_FOLDER);
    strcpy(path + sizeof(CD_GRAPHICS_DRIVER_FOLDER) - 1, name);

    struct module_instance* inst;
    int res = KeOpenModule(KeGetKernelVas(), path, MODVER_ANY, 0, 0, &inst);
    if (res != 0) {
        KeLogPrintf("Couldn't load the graphics driver %s (error %d)\n", path, res);
        return false;
    }

    size_t entry = KeResolveSymbol(inst, "InitDriver");
    if (entry == 0) {
        KeLogPrintf("The graphics driver %s has no InitDriver()\n", path);
        return false;
    }
    ((void (*)(void)) entry)();

    /* Everything a driver registers is a function, and every one of them has to have a way to fill a rectangle. */
    return KeGetKernelGraphicsDriver()->fill_rect != NULL;
}

static pageable void CdLoadGraphicsDriver(void) {
    const char* wanted = KeGetBootGraphicsDriverName();
    KeLogPrintf("The graphics driver is %s\n", wanted);
    if (CdTryGraphicsDriver(wanted)) {
        return;
    }
    if (strcmp(wanted, CD_FALLBACK_DRIVER) != 0 && CdTryGraphicsDriver(CD_FALLBACK_DRIVER)) {
        return;
    }
    KeLogPrintf("There is no graphics driver that works\n");
    KePanic(PANIC_DRIVER_FAULT);
}

indirect export pageable void InitDriver(void) {
    /* Cached scaled glyphs can always be regenerated, so give them back when memory is tight. */
    CdInitSyscalls();
    CdInitMouseSubsystem();
    CdInitBrushSubsystem();
    CdInitPenSubsystem();
    CdInitUserRegionSubsystem();
    CdInitDcSubsystem();
    CdInitTypefaceSubsystem();
    
    KeRegisterReclaimCallback(CdPurgeScaledGlyphCacheIfNeeded);

    CdLoadGraphicsDriver();
}