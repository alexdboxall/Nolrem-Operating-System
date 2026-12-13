#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <kgfx.h>
#include <timer.h>
#include <stdatomic.h>
#include "winmgr_internal.h"
#include "../CLIPDRAW/font/font_structures.h"

#define TITLEBAR_COL_1              0xFF000080
#define TITLEBAR_COL_2              0xFF00CAFF
#define TITLEBAR_INACTIVE_COL_1     0xFF404040
#define TITLEBAR_INACTIVE_COL_2     0xFF808080

#define SYSTEM_TYPEFACE_FILE    "drv0:/SYSTEM/FONT/SYSTEM.TYP"
#define SYSTEM_FONT_POINTS      8

/* Opened the first time something is painted, and kept for good. */
static _Atomic(struct font*) wm_system_font = NULL;

/* NULL if the typeface couldn't be opened (the file isn't there yet, or no memory); the next call tries again. */
static struct font* WmGetSystemFont(void) {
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

/* How many times the whole set of lines is drawn per paint. Raise it to make the timing less noisy. */
#ifndef WM_PAINT_TEST_PASSES
#define WM_PAINT_TEST_PASSES    1
#endif

/* Writes "NNNN " (n, at least 4 digits, then a space) to out, and returns how many bytes that was. */
static int WmFormatLineNumber(char* out, int n) {
    char digits[12];
    int count = 0;
    unsigned v = (unsigned) n;
    do {
        digits[count++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v != 0);
    int len = 0;
    for (int pad = count; pad < 4; ++pad) {
        out[len++] = '0';
    }
    while (count > 0) {
        out[len++] = digits[--count];
    }
    out[len++] = ' ';
    return len;
}

static void WmHandleWmPaint(struct window* win) {
    struct dc* dc = WmBeginPaint(win);
    if (dc == NULL) {
        KeLogPrintf("WM_PAINT: no DC for window %x (out of memory), it stays dirty\n", (size_t) win);
        return;     /* out of memory; the window stays dirty */
    }
    KeLogPrintf("WM_PAINT: window %x, client %d,%d %dx%d, offset %d,%d\n", (size_t) win, 
        win->local_client_bound.x, win->local_client_bound.y, win->local_client_bound.w, win->local_client_bound.h,
        win->global_offset_cached.x, win->global_offset_cached.y);

    CdPaintRectWithBrush(
        dc, 
        0,
        0,
        win->local_win_bound.w,
        win->local_win_bound.h,
        CdGetStockBrush(STOCK_BRUSH_WHITE)
    );

    /*
     * Text speed test: fill the window with lines of text, one under the other, and log how long it took. The
     * DC has this window's origin and clip (what's visible and dirty), so this is in window coordinates and
     * can't land on anything else, and lines that run off the bottom are cut off by the clip.
     */
    struct font* fn = WmGetSystemFont();
    if (fn == NULL) {
        KeLogPrintf("WM_PAINT: window %x has no text as there is no system font\n", (size_t) win);
    } else {
        struct region no_extra_clip = CdEverythingRegion();
        if (CdIsRegionBad(no_extra_clip)) {
            KeLogPrintf("WM_PAINT: out of memory making the text clip region\n");
        } else {
            static const char* const lines[] = {
                "The quick brown fox jumps over the lazy dog.",
                "Nolrem Operating System: text goes in, pixels come out.",
                "Pack my box with five dozen liquor jugs! 0123456789",
                "Sphinx of black quartz, judge my vow. (kerning: AVATAR, Ty, WA)",
                "How vexingly quick daft zebras jump; {[<>]} ~!@#$%^&*",
                "A very very very very very very very very long line that will not fit in most windows at all.",
            };
            const int num_lines_text = (int) (sizeof(lines) / sizeof(lines[0]));

            int line_step = fn->lineheight_px > 0 ? fn->lineheight_px : 1;
            int max_width = win->local_client_bound.w - 16;
            int height = win->local_client_bound.h;
            int flags = TEXTLINEOUT_TOP | TEXTLINEOUT_LEFT | TEXTLINEOUT_USEKERN 
                | TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR | TEXTLINEOUT_UTF8;

            int drawn_lines = 0;
            int total_chars = 0;
            int first_error = 0;
            uint64_t start = KeGetTimeSinceBoot();
            for (int pass = 0; pass < WM_PAINT_TEST_PASSES; ++pass) {
                for (int y = 8, n = 0; y < height; y += line_step, ++n) {
                    char text[128];
                    int len = WmFormatLineNumber(text, n);
                    const char* body = lines[n % num_lines_text];
                    for (int k = 0; body[k] != '\0' && len < (int) sizeof(text) - 1; ++k) {
                        text[len++] = body[k];
                    }
                    text[len] = '\0';

                    int chars_drawn = 0;
                    int err = CdDrawTextLine(dc, fn, text, (struct point) { .x = 8, .y = y }, 
                        max_width < 0 ? 0 : max_width, no_extra_clip, BlackColour(), flags, &chars_drawn, 0);
                    if (err != 0 && first_error == 0) {
                        first_error = err;
                    }
                    total_chars += chars_drawn;
                    ++drawn_lines;
                }
            }
            uint64_t elapsed_us = (KeGetTimeSinceBoot() - start) / 1000;

            KeLogPrintf("WM_PAINT: window %x (%dx%d): %d lines, %d chars in %d us (%d us/line), first error %d\n", 
                (size_t) win, win->local_client_bound.w, win->local_client_bound.h, drawn_lines, total_chars, 
                (int) elapsed_us, drawn_lines > 0 ? (int) (elapsed_us / (uint64_t) drawn_lines) : 0, first_error);
            CdFreeRegion(no_extra_clip);
        }
    }

    WmEndPaint(win, dc);
}

static bool WmUseGradientTitlebar(struct dc* dc) {
    struct graphics_driver* drv = CdGetOutputDriver(dc);
    struct graphics_capabilities caps = drv->get_capabilities(drv);
    return caps.bits_per_pixel >= 15;
}

static void WmDefaultNonClientPaint(struct dc* dc, struct window* win) {
    bool has_border = WmDoesWindowShowBorder(win);
    int border_width = has_border ? BORDER_WIDTH : 0;
    int shadow = has_border ? SHADOW_CUT_IN : 0;

    int width = win->local_client_bound.w;

    bool foreground = WmGetForegroundWindow() == win;

    uint32_t col1 = foreground ? TITLEBAR_COL_1 : TITLEBAR_INACTIVE_COL_1;
    uint32_t col2 = foreground ? TITLEBAR_COL_2 : TITLEBAR_INACTIVE_COL_2;

    struct brush* blue = CdCreateSolidBrush(col1);

    if (WmUseGradientTitlebar(dc)) {
        int initial_part = width / 3;
        int remaining_part = width - initial_part;
        int gradient_part = remaining_part / 4 * 3;
        int end_part = remaining_part - gradient_part;
        CdPaintRectWithBrush(
            dc, border_width, border_width, initial_part, TITLEBAR_HEIGHT, blue
        );
        CdPaintGradientRectHz(
            dc, border_width + initial_part, border_width, gradient_part, TITLEBAR_HEIGHT,
            col1, col2
        );
        CdSetBrushColour(blue, col2);
        CdPaintRectWithBrush(
            dc, border_width + initial_part + gradient_part, border_width, end_part, TITLEBAR_HEIGHT, blue
        );
    } else {
        CdPaintRectWithBrush(
            dc, border_width, border_width, width, TITLEBAR_HEIGHT, blue
        );
    }
    
    KeDerefObject(blue);

    CdPaintRectWithBrush(dc, 
        0,
        0,
        win->local_win_bound.w - shadow,
        border_width,
        CdGetStockBrush(STOCK_BRUSH_SYSTEM)
    );
    CdPaintRectWithBrush(dc, 
        0,
        win->local_win_bound.h - border_width - shadow,
        win->local_win_bound.w - shadow,
        border_width,
        CdGetStockBrush(STOCK_BRUSH_SYSTEM)
    );
    CdPaintRectWithBrush(dc, 
        0,
        win->local_win_bound.h - shadow,
        win->local_win_bound.w,
        border_width,
        CdGetStockBrush(STOCK_BRUSH_BLACK)
    );
    CdPaintRectWithBrush(dc, 
        0,
        0,
        border_width,
        win->local_win_bound.h - shadow - border_width,
        CdGetStockBrush(STOCK_BRUSH_SYSTEM)
    );    
    CdPaintRectWithBrush(dc, 
        win->local_win_bound.w - shadow - border_width,
        0,
        border_width,
        win->local_win_bound.h - shadow,
        CdGetStockBrush(STOCK_BRUSH_SYSTEM)
    );
    CdPaintRectWithBrush(dc, 
        win->local_win_bound.w - shadow,
        0,
        border_width,
        win->local_win_bound.h,
        CdGetStockBrush(STOCK_BRUSH_BLACK)
    );
}


/* Point relative to the top-left of the window. */
static int WmHandleHitTest(struct window* win, struct point p) {
    bool has_border = WmDoesWindowShowBorder(win);
    int shadow = has_border ? SHADOW_CUT_IN : 0;

    int retv = 0;
    if (p.y >= shadow && p.y < TITLEBAR_HEIGHT + shadow) retv |= HIT_TITLEBAR;
    if (WmIsPointInRect(p.x, p.y, win->local_client_bound)) {
        retv |= HIT_CLIENT;
    } else {
        retv |= HIT_NONCLIENT;
    }

    if (!has_border) {
        return retv;
    }

    if (p.x < BORDER_WIDTH) retv |= HIT_LEFT_BORDER;
    if (p.y < BORDER_WIDTH) retv |= HIT_TOP_BORDER;
    if (p.x >= win->local_win_bound.w - BORDER_WIDTH) retv |= HIT_RIGHT_BORDER;
    if (p.y >= win->local_win_bound.h - BORDER_WIDTH) retv |= HIT_BOTTOM_BORDER;

    /* Make the bottom right corner bigger. */
    if (p.x >= win->local_win_bound.w - CORNER_WIDTH && p.y > win->local_win_bound.h - CORNER_WIDTH) {
        retv |= HIT_RIGHT_BORDER | HIT_BOTTOM_BORDER;
    }

    return retv;
}

static int WmHandleToplevelMousedown(struct window* win, struct msg msg) {
    static uint64_t prev_time = 0;
    static struct point prev_pt;
    uint64_t time = KeGetTimeSinceBoot();
    uint64_t time_delta = time - prev_time;
    prev_time = time;

    struct point p = msg.point_arg1;
    WmLock();
    p.x -= win->global_offset_cached.x;
    p.y -= win->global_offset_cached.y;
    WmRaiseToTop(win, false);
    struct wm_activation activation;
    WmChangeForegroundWindow(win, WA_CLICKACTIVATE, &activation);
    WmUnlock();
    WmAnnounceActivation(&activation);

    int retv = WmDispatchMessage((struct msg) {
        .win = win,
        .type = WM_HITTEST,
        .point_arg1 = p
    });
    WmLock();
    if (retv & (HIT_BOTTOM_BORDER | HIT_LEFT_BORDER | HIT_RIGHT_BORDER | HIT_TOP_BORDER)) {
        WmStartResizingWindow(win, retv); 

    } else if (retv & HIT_TITLEBAR) {
        bool maxed = win->style & WS_MAXIMISED;
        bool double_click = time_delta < DOUBLE_CLICK_MS * 1000 * 1000
                            && ABS(p.x - prev_pt.x) < 3
                            && ABS(p.y - prev_pt.y) < 3;

        if (maxed) {
            if (double_click) {
                win->style &= ~WS_MAXIMISED;
                WmChangePosition(win, win->restore_pos, false);
            }

        } else {
            if (double_click) {
                win->restore_pos = win->local_win_bound;
                win->style |= WS_MAXIMISED;
                WmChangePosition(win, WmGetDesktop()->local_win_bound, false);
            } else {
                WmStartDraggingWindow(win);
            }
        }
    }
    prev_pt = p;
    WmUnlock();
    return retv;
}

static int WmHandleSetCursor(struct window* win, struct msg msg) {
    /* 
     * WM_SETCURSOR message goes to most nested child possible. Often they'll
     * just default win proc it up to the parent, and through the chain until
     * the toplevel says 'normal' or such.
     */
    WmLock();
    if (win->parent == WmGetDesktop() || win->parent == NULL) {
        int hit = WmHandleHitTest(win, msg.point_arg1);
        if ((hit & HIT_RIGHT_BORDER) && (hit & HIT_BOTTOM_BORDER)) {
            CdSetStandardCursor(CURSOR_TLDR);
        } else if ((hit & HIT_LEFT_BORDER) && (hit & HIT_TOP_BORDER)) {
            CdSetStandardCursor(CURSOR_TLDR);
        } else if ((hit & HIT_RIGHT_BORDER) && (hit & HIT_TOP_BORDER)) {
            CdSetStandardCursor(CURSOR_TRDL);
        } else if ((hit & HIT_LEFT_BORDER) && (hit & HIT_BOTTOM_BORDER)) {
            CdSetStandardCursor(CURSOR_TRDL);
        } else if ((hit & HIT_RIGHT_BORDER) || (hit & HIT_LEFT_BORDER)) {
            CdSetStandardCursor(CURSOR_HORZ);
        } else if ((hit & HIT_TOP_BORDER) || (hit & HIT_BOTTOM_BORDER)) {
            CdSetStandardCursor(CURSOR_VERT);
        } else {
            CdSetStandardCursor(CURSOR_NORMAL);
        }
        WmUnlock();
        return 0;

    }

    /*
     * A child window that doesn't care what the cursor looks like leaves it to its parent, and so on up to the toplevel
     * window. The point is relative to the window it is sent to, so it has to be moved by where this window sits in
     * its parent.
     */
    struct window* parent = win->parent;
    KeRefObject(parent);
    struct msg forwarded = {
        .win = parent,
        .type = WM_SETCURSOR,
        .point_arg1 = {
            .x = msg.point_arg1.x + win->local_win_bound.x,
            .y = msg.point_arg1.y + win->local_win_bound.y,
        },
    };
    bool local = parent->app == NULL || parent->app == win->app;
    WmUnlock();

    /* The window procedure runs without the lock held, so this is done with it let go of. Windows in the same
       application are handled now, so the cursor is settled before this message returns. */
    int retv = WmPostOrDispatchMessage(forwarded, local);
    KeDerefObject(parent);
    return retv < 0 ? 0 : retv;
}


void WmGetManagedWindowText(struct window* win, char** ptr_to_out_buffer, size_t max, bool lock);


static int WmDefaultSetWindowText(struct window* win, struct msg msg) {
    WmSetManagedWindowText(win, (char*) msg.p_arg, true);
    return 0;
}

static int WmDefaultGetWindowText(struct window* win, struct msg msg) {
    WmGetManagedWindowText(win, &((char*) msg.p_arg), msg.i_arg, true);
    return 0;
}

export int WmDefaultWindowProcedure(struct window* win, struct msg msg) {
    switch (msg.type) {
    case WM_PAINT:
        WmHandleWmPaint(win);
        return 0;

    case WM_NCPAINT:
        WmDefaultNonClientPaint((struct dc*) msg.p_arg, win);
        return 0;

    case WM_HITTEST:
        KeLogPrintf("Doing hit test...\n");
        return WmHandleHitTest(win, msg.point_arg1);

    case WM_TOPLEVEL_MOUSEDOWN:
        return WmHandleToplevelMousedown(win, msg);

    case WM_SETCURSOR:
        return WmHandleSetCursor(win, msg);

    case WM_SETWINTEXT:
        return WmDefaultSetWindowText(win, msg);

    case WM_GETWINTEXT:
        return WmDefaultGetWindowText(win, msg);
        
    case WM_CREATE:
    case WM_ACTIVATE:
    case WM_ACTIVATE_APP:
        /* Only notifications, and the window is repainted by whoever changed it. Nothing more to do by default. */
        return 0;

    default:
        return -1;
    }
}
