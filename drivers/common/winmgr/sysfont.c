#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <errno.h>
#include <kgfx.h>
#include <timer.h>
#include <stdatomic.h>
#include <_WINMGR/winmgr_internal.h>
#include <CLIPDRAW/font/font_structures.h>

#define SYSTEM_TYPEFACE_FILE    "drv0:/SYSTEM/FONT/SYSTEM.TYP"
#define SYSTEM_FONT_POINTS      8

static _Atomic(struct font*) wm_system_font = NULL;
static _Atomic(struct font*) wm_system_font_bold = NULL;


static pageable no_inline bool WmLoadStockFonts(void) {
    struct typeface* tf = CdOpenTypeface(SYSTEM_TYPEFACE_FILE);
    if (tf == NULL) {
        return false;
    }
    struct font* fnt_reg = CdOpenFont(tf, MakeFontStyle(SYSTEM_FONT_POINTS, 0, false, false));
    if (fnt_reg == NULL) {
        KeDerefObject(tf);
        return false;
    }
    struct font* fnt_bld = CdOpenFont(tf, MakeFontStyle(SYSTEM_FONT_POINTS, 0, true, false));
    if (fnt_bld == NULL) {
        KeDerefObject(tf);
        KeDerefObject(fnt_reg);
        return false;
    }
    KeDerefObject(tf);

    /* Two windows can paint for the first time together. One of them wins and the other gives its copy back. */
    struct font* expected = NULL;
    if (!atomic_compare_exchange_strong(&wm_system_font, &expected, fnt_reg)) {
        KeDerefObject(fnt_reg);
    }
    expected = NULL;
    if (!atomic_compare_exchange_strong(&wm_system_font_bold, &expected, fnt_bld)) {
        KeDerefObject(fnt_bld);
    }
    return true;
}

/* Does not add reference - just like a stock brush, do NOT deref this! */
export struct font* WmGetSystemFont(void) {
    while (true) {
        struct font* fn = atomic_load(&wm_system_font);
        if (fn != NULL) {
            return fn;
        }
        bool ok = WmLoadStockFonts();
        if (!ok) {
            return NULL;
        }
    }
}


/* Does not add reference - just like a stock brush, do NOT deref this! */
export struct font* WmGetSystemFontBold(void) {
    while (true) {
        struct font* fn = atomic_load(&wm_system_font_bold);
        if (fn != NULL) {
            return fn;
        }
        bool ok = WmLoadStockFonts();
        if (!ok) {
            return NULL;
        }
    }
}
