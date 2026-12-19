#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <kgfx.h>
#include <timer.h>
#include <stdatomic.h>
#include <_WINMGR/winmgr_internal.h>
#include <CLIPDRAW/font/font_structures.h>

#define SYSTEM_TYPEFACE_FILE    "drv0:/SYSTEM/FONT/SYSTEM.TYP"
#define SYSTEM_FONT_POINTS      8

static _Atomic(struct font*) wm_system_font = NULL;
static _Atomic(struct font*) wm_system_font_bold = NULL;

/* Does not add reference - just like a stock brush, do NOT deref this! */
export struct font* WmGetSystemFont(void) {
    struct font* fn = atomic_load(&wm_system_font);
    if (fn != NULL) {
        return fn;
    }

    struct typeface* tf = CdOpenTypeface(SYSTEM_TYPEFACE_FILE);
    if (tf == NULL) {
        return NULL;
    }
    fn = CdOpenFont(tf, MakeFontStyle(SYSTEM_FONT_POINTS, 0, false, false));
    KeDerefObject(tf);          /* the font holds its own reference, if it was made */
    if (fn == NULL) {
        return NULL;
    }

    /* Two windows can paint for the first time together. One of them wins and the other gives its copy back. */
    struct font* expected = NULL;
    if (!atomic_compare_exchange_strong(&wm_system_font, &expected, fn)) {
        KeDerefObject(fn);
        return expected;
    }
    return fn;
}


/* Does not add reference - just like a stock brush, do NOT deref this! */
export struct font* WmGetSystemFontBold(void) {
    struct font* fn = atomic_load(&wm_system_font_bold);
    if (fn != NULL) {
        return fn;
    }

    struct typeface* tf = CdOpenTypeface(SYSTEM_TYPEFACE_FILE);
    if (tf == NULL) {
        return NULL;
    }
    fn = CdOpenFont(tf, MakeFontStyle(SYSTEM_FONT_POINTS, 0, true, false));
    KeDerefObject(tf);          /* the font holds its own reference, if it was made */
    if (fn == NULL) {
        return NULL;
    }

    /* Two windows can paint for the first time together. One of them wins and the other gives its copy back. */
    struct font* expected = NULL;
    if (!atomic_compare_exchange_strong(&wm_system_font_bold, &expected, fn)) {
        KeDerefObject(fn);
        return expected;
    }
    return fn;
}
