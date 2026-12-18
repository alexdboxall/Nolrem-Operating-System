
#include <CLIPDRAW/clipdraw_internal.h>
#include <reclaim.h>
#include <module.h>
#include <vmm.h>
#include <log.h>
#include <panic.h>

/*
 * ClipDraw doesn't know how to drive any particular graphics hardware: that is what a graphics driver is, and it
 * is a module (a .SYS file, see the drivers folder). Loading it, and running its InitDriver(), is up to us. The
 * driver gives the kernel what it draws with by calling KeRegisterPrimaryGraphicsDriver() from there.
 *
 * It stays loaded for as long as the system is running (the kernel's log and panic output go through it), so the
 * module is never closed.
 */
#define CD_GRAPHICS_DRIVER_PATH     "drv0:/SYSTEM/VGA12H.SYS"

static pageable void CdLoadGraphicsDriver(void) {
    struct module_instance* inst;
    int res = KeOpenModule(KeGetKernelVas(), CD_GRAPHICS_DRIVER_PATH, MODVER_ANY, 0, 0, &inst);
    if (res != 0) {
        KeLogPrintf("Couldn't load the graphics driver %s (error %d)\n", CD_GRAPHICS_DRIVER_PATH, res);
        KePanic(PANIC_DRIVER_FAULT);
    }

    size_t entry = KeResolveSymbol(inst, "InitDriver");
    if (entry == 0) {
        KeLogPrintf("The graphics driver %s has no InitDriver()\n", CD_GRAPHICS_DRIVER_PATH);
        KePanic(PANIC_DRIVER_FAULT);
    }
    ((void (*)(void)) entry)();
}

export pageable void InitDriver(void) {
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