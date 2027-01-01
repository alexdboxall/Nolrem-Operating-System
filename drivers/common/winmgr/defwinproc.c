#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <kgfx.h>
#include <timer.h>
#include <stdatomic.h>
#include <errno.h>
#include <_WINMGR/winmgr_internal.h>
#include <CLIPDRAW/font/font_structures.h>

#define TITLEBAR_COL_1              0xFF000080
#define TITLEBAR_COL_2              0xFF0080E0
#define TITLEBAR_INACTIVE_COL_1     0xFF404040
#define TITLEBAR_INACTIVE_COL_2     0xFF808080

static pageable no_inline void WmDefaultEraseBackground(struct dc* dc, struct window* win) {
    CdPaintRectWithBrush(
        dc, 
        0,
        0,
        win->local_client_bound.w,
        win->local_client_bound.h,
        CdGetStockBrush(STOCK_BRUSH_WHITE)
    );
}

static pageable no_inline void WmHandleWmPaint(struct window* win) {
    struct dc* dc = WmBeginPaint(win);
    /* Just calling these funcs marks the region as being validated,
     * and also runs WM_ERASEBKGND. */
    WmEndPaint(win, dc);
}

static pageable no_inline bool WmUseGradientTitlebar(struct dc* dc) {
    struct graphics_driver* drv = CdGetOutputDriver(dc);
    struct graphics_capabilities caps = drv->get_capabilities(drv);
    return caps.bits_per_pixel >= 15;
}

static pageable no_inline void WmDefaultNonClientPaint(struct dc* dc, struct window* win) {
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

    char titlebar_text[96];
    WmGetText(win, titlebar_text, sizeof(titlebar_text));
    if (titlebar_text[0] == 0) {
        return;
    }

    CdDrawTextLine(
        dc, 
        WmGetSystemFontBold(), 
        titlebar_text, 
        (struct point) {.x = border_width + 3, .y = border_width + 3}, 
        win->local_win_bound.w - border_width * 2 - 6, 
        CdEverythingRegion(), 
        WhiteColour(),
        TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR | TEXTLINEOUT_TOP | TEXTLINEOUT_LEFT
            | TEXTLINEOUT_USEKERN | TEXTLINEOUT_UTF8 
            | TEXTLINEOUT_STOP_ON_NEWLINE | TEXTLINEOUT_STOP_ON_TAB,
        NULL,
        0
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

export bool WmIsRectEqual(struct rect* a, struct rect* b) {
    return a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h;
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
    bool allow_vt = !(win->winclass->flags & CS_NOVTRESIZE);
    bool allow_hz = !(win->winclass->flags & CS_NOHZRESIZE);
    if (!allow_hz) {
        retv &= ~(HIT_LEFT_BORDER | HIT_RIGHT_BORDER);
    }
    if (!allow_vt) {
        retv &= ~(HIT_TOP_BORDER | HIT_BOTTOM_BORDER);
    }
    if (retv & (HIT_BOTTOM_BORDER | HIT_LEFT_BORDER | HIT_RIGHT_BORDER | HIT_TOP_BORDER)) {
        WmStartResizingWindow(win, retv);

    } else if (retv & HIT_TITLEBAR) {
        bool maxed = win->style & WS_MAXIMISED;
        bool double_click = time_delta < DOUBLE_CLICK_MS * 1000 * 1000
                            && ABS(p.x - prev_pt.x) < 3
                            && ABS(p.y - prev_pt.y) < 3;
        bool allow_hz = !(win->winclass->flags & CS_NOHZRESIZE);
        bool allow_vt = !(win->winclass->flags & CS_NOVTRESIZE);
        bool allow_maximise = allow_hz && allow_vt;
        if (maxed) {
            if (double_click) {
                win->style &= ~WS_MAXIMISED;
                WmChangePosition(win, win->restore_pos, false, true);
            }

        } else {
            if (double_click) {
                /* Common to any form of maximisation. */
                if (allow_hz || allow_vt) {
                    win->restore_pos = win->local_win_bound;
                    win->style |= WS_MAXIMISED;
                }

                if (allow_maximise) {
                    WmChangePosition(win, WmGetDesktop()->local_win_bound, false, false);

                } else if (allow_hz) {
                    struct rect target = (struct rect) {
                        .x = 0,
                        .y = win->local_win_bound.y,
                        .w = WmGetDesktop()->local_win_bound.w,
                        .h = win->local_win_bound.h,
                    };
                    WmChangePosition(win, target, false, false);
                    
                } else if (allow_vt) {
                    struct rect target = (struct rect) {
                        .x = win->local_win_bound.x,
                        .y = 0,
                        .w = win->local_win_bound.w,
                        .h = WmGetDesktop()->local_win_bound.h,
                    };
                    WmChangePosition(win, target, false, false);
                }
                
            } else {
                WmStartDraggingWindow(win);
            }
        }
    }
    prev_pt = p;
    WmUnlock();
    return retv;
}

static void WmSetDiagCursor(int base, bool allow_hz, bool allow_vt) {
    if (allow_hz && allow_vt) {
        CdSetStandardCursor(base);
    } else if (!allow_hz && !allow_vt) {
        CdSetStandardCursor(CURSOR_NORMAL);
    } else if (allow_hz) {
        CdSetStandardCursor(CURSOR_HORZ);
    } else {
        CdSetStandardCursor(CURSOR_VERT);
    }
}

static int WmHandleSetCursor(struct window* win, struct msg msg) {
    /* 
     * WM_SETCURSOR message goes to most nested child possible. Often they'll
     * just default win proc it up to the parent, and through the chain until
     * the toplevel says 'normal' or such.
     */
    WmLock();
    bool allow_hz = !(win->winclass->flags & CS_NOHZRESIZE);
    bool allow_vt = !(win->winclass->flags & CS_NOVTRESIZE);
    if (win->parent == WmGetDesktop() || win->parent == NULL) {
        int hit = WmHandleHitTest(win, msg.point_arg1);

        if ((hit & HIT_RIGHT_BORDER) && (hit & HIT_BOTTOM_BORDER)) {
            WmSetDiagCursor(CURSOR_TLDR, allow_hz, allow_vt);

        } else if ((hit & HIT_LEFT_BORDER) && (hit & HIT_TOP_BORDER)) {
            WmSetDiagCursor(CURSOR_TLDR, allow_hz, allow_vt);

        } else if ((hit & HIT_RIGHT_BORDER) && (hit & HIT_TOP_BORDER)) {
            WmSetDiagCursor(CURSOR_TRDL, allow_hz, allow_vt);

        } else if ((hit & HIT_LEFT_BORDER) && (hit & HIT_BOTTOM_BORDER)) {
            WmSetDiagCursor(CURSOR_TRDL, allow_hz, allow_vt);

        } else if (((hit & HIT_RIGHT_BORDER) || (hit & HIT_LEFT_BORDER)) && allow_hz) {
            CdSetStandardCursor(CURSOR_HORZ);

        } else if (((hit & HIT_TOP_BORDER) || (hit & HIT_BOTTOM_BORDER)) && allow_vt) {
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
    /* The message is passed by value, so a buffer made for the caller couldn't be handed back (and would leak). */
    char* buffer = msg.p_arg;
    if (buffer == NULL || msg.i_arg <= 0) {
        return EINVAL;
    }
    WmGetManagedWindowText(win, &buffer, (size_t) msg.i_arg, true);
    return 0;
}

indirect export int WmDefaultWindowProcedure(struct window* win, struct msg msg) {
    switch (msg.type) {
    case WM_PAINT:
        WmHandleWmPaint(win);
        return 0;

    case WM_NCPAINT:
        WmDefaultNonClientPaint((struct dc*) msg.p_arg, win);
        return 0;

    case WM_ERASEBKGND:
        if (msg.p_arg == NULL) {
            return EINVAL;
        }
        WmDefaultEraseBackground((struct dc*) msg.p_arg, win);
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

    case WM_GETWINTEXTLEN:
        return WmGetManagedWindowTextLength(win, true);
        
    case WM_CREATE:
    case WM_ACTIVATE:
    case WM_ACTIVATE_APP:
        /* Only notifications, and the window is repainted by whoever changed it. Nothing more to do by default. */
        return 0;

    default:
        return -1;
    }
}
