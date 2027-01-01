#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <msgbox.h>
#include <vfs.h>
#include <timer.h>
#include <module.h>
#include <errno.h>
#include <cpu.h>
#include <string.h>
#include <spinlock.h>
#include <arch.h>
#include <fcntl.h>
#include <interrupt.h>
#include <vmm.h>
#include <thread.h>
#include <scheduler.h>
#include <kgfx.h>
#include <phys.h>
#include <stdatomic.h>
#include <reclaim.h>
#include <_WINMGR/winmgr_internal.h>
#include <CLIPDRAW/font/font_structures.h>
#include <driver_includeonce.h>

bool wm_mainloop_started = false;

struct point prev_mouse_pt;
int mouse_x = 0;
int mouse_y = 0;
int prev_mouse_buttons = 0;
int mouse_buttons = 0;

static struct window* dragging_win = NULL;
static struct window* resizing_win = NULL;
static int resize_hit_test_results = 0;
static int drag_mouse_start_x = 0;
static int drag_mouse_start_y = 0;
static struct rect drag_win_og_bounds;

#define MOUSE_BUTTON_LEFT           1

static void WmDrawInvFrame(struct rect pos) {
    const int BORDER = 3;
    struct dc* dc = WmGetDC();
    if (dc == NULL) {
        return;     /* out of memory: skip drawing the drag frame */
    }
    CdActualInvertRect(dc, pos.x, pos.y, pos.x + pos.w, pos.y + BORDER, true);
    CdActualInvertRect(dc, pos.x, pos.y + pos.h - BORDER, pos.x + pos.w, pos.y + pos.h, true);
    CdActualInvertRect(dc, pos.x, pos.y + BORDER, pos.x + BORDER, pos.y + pos.h - BORDER, true);
    CdActualInvertRect(dc, pos.x + pos.w - BORDER, pos.y + BORDER, pos.x + pos.w, pos.y + pos.h - BORDER, true);
    WmReturnDC(dc);
}


/* Reasonable floor so a border can't be dragged past its opposite edge. Mirrors
   the client-size clamp in SetInternalWindowBounds. */
#define MIN_WINDOW_W (BORDER_WIDTH * 2 + SHADOW_CUT_IN + 20)
#define MIN_WINDOW_H (BORDER_WIDTH * 2 + TITLEBAR_HEIGHT + SHADOW_CUT_IN + 20)

/* Applies a resize identified by hit_test_results (see HIT_*_BORDER) to `base`,
   given how far the mouse has moved (dx, dy) since the resize started. If the
   drag would shrink a dimension past the minimum, that dimension is clamped
   without letting the fixed (non-dragged) edge move. */
static struct rect WmApplyResizeDelta(struct rect base, int dx, int dy, int hit_test_results) {
    struct rect r = base;

    if (hit_test_results & HIT_LEFT_BORDER) {
        r.x += dx;
        r.w -= dx;
    }
    if (hit_test_results & HIT_RIGHT_BORDER) {
        r.w += dx;
    }
    if (hit_test_results & HIT_TOP_BORDER) {
        r.y += dy;
        r.h -= dy;
    }
    if (hit_test_results & HIT_BOTTOM_BORDER) {
        r.h += dy;
    }

    if (r.w < MIN_WINDOW_W) {
        if (hit_test_results & HIT_LEFT_BORDER) {
            r.x -= (MIN_WINDOW_W - r.w);
        }
        r.w = MIN_WINDOW_W;
    }
    if (r.h < MIN_WINDOW_H) {
        if (hit_test_results & HIT_TOP_BORDER) {
            r.y -= (MIN_WINDOW_H - r.h);
        }
        r.h = MIN_WINDOW_H;
    }

    return r;
}

/*
 * Starting a drag or a resize while one is still going (a button-up that never arrived, or a resize border that was
 * clicked mid-drag) would overwrite the window that is held, and the reference we took on it would never be given back.
 */
static void WmAbandonDragAndResize(void) {
    if (dragging_win != NULL) {
        KeDerefObject(dragging_win);
        dragging_win = NULL;
    }
    if (resizing_win != NULL) {
        KeDerefObject(resizing_win);
        resizing_win = NULL;
    }
}

void WmStartDraggingWindow(struct window* win) {
    WmAbandonDragAndResize();
    KeRefObject(win);
    drag_mouse_start_x = mouse_x;
    drag_mouse_start_y = mouse_y;
    drag_win_og_bounds = win->local_client_bound;
    dragging_win = win;
}

void WmStartResizingWindow(struct window* win, int hit_test_results) {
    WmAbandonDragAndResize();
    KeRefObject(win);
    drag_mouse_start_x = mouse_x;
    drag_mouse_start_y = mouse_y;
    drag_win_og_bounds = win->local_client_bound;
    resizing_win = win;   
    resize_hit_test_results = hit_test_results; 
}

static bool WmIsSameRect(struct rect a, struct rect b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static void WmStopResizingWindow(void) {
    if (resizing_win != NULL) {
        struct rect r = resizing_win->local_win_bound;
        
        r = WmApplyResizeDelta(r, mouse_x - drag_mouse_start_x, mouse_y - drag_mouse_start_y,
                                resize_hit_test_results);
        if (!WmIsSameRect(r, resizing_win->local_win_bound)) {
            WmChangePosition(resizing_win, r, true, true); 
        }
        KeDerefObject(resizing_win);
        resizing_win = NULL;
    }
}

static void WmStopDraggingWindow(void) {
    if (dragging_win != NULL) {
        struct rect r = dragging_win->local_win_bound;
        r.x += mouse_x - drag_mouse_start_x;
        r.y += mouse_y - drag_mouse_start_y;
        if (!WmIsSameRect(r, dragging_win->local_win_bound)) {
            WmChangePosition(dragging_win, r, true, true); 
        }
        KeDerefObject(dragging_win);
        dragging_win = NULL;
    }
}

static bool WmHandleMouse(int mx, int my, int click_bits) {
    mouse_x = mx;
    mouse_y = my;

    struct point mouse_pt = (struct point) {.x = mouse_x, .y = mouse_y};
    bool moved = prev_mouse_pt.x != mouse_x || prev_mouse_pt.y != mouse_y;

    if (moved) {
        CdRemoveMouse();
        if (dragging_win) {
            struct rect r = dragging_win->local_win_bound;
            r.x += prev_mouse_pt.x - drag_mouse_start_x;
            r.y += prev_mouse_pt.y - drag_mouse_start_y;
            WmDrawInvFrame(r);

            r = dragging_win->local_win_bound;
            r.x += mouse_x - drag_mouse_start_x;
            r.y += mouse_y - drag_mouse_start_y;
            WmDrawInvFrame(r);
        }
        if (resizing_win) {
            struct rect r = WmApplyResizeDelta(resizing_win->local_win_bound,
                prev_mouse_pt.x - drag_mouse_start_x, prev_mouse_pt.y - drag_mouse_start_y,
                resize_hit_test_results);
            WmDrawInvFrame(r);

            r = WmApplyResizeDelta(resizing_win->local_win_bound,
                mouse_x - drag_mouse_start_x, mouse_y - drag_mouse_start_y,
                resize_hit_test_results);
            WmDrawInvFrame(r);
        }
        CdDrawMouse(mouse_x, mouse_y);
    }

    /* Cursor changing. We don't perform this if dragging/resizing in order to
     * lock the cursor as it currently is (otherwise it'd reset to normal). */
    if (moved && !dragging_win && !resizing_win) {
        WmLock();
        struct window* deepest_child = WmGetDeepestAtPoint(mouse_x, mouse_y, false);
        if (deepest_child != NULL && (
            WmGetForegroundWindow() == deepest_child || WmIsAncestor(WmGetForegroundWindow(), deepest_child)
        )) {
            struct point pt;
            pt.x = mouse_x - deepest_child->global_offset_cached.x;
            pt.y = mouse_y - deepest_child->global_offset_cached.y;
            if (WmIsAppHung(deepest_child->app, false)) {
                CdSetStandardCursor(CURSOR_WAIT);
            } else {
                WmPostMessage((struct msg) {
                    .win = deepest_child,
                    .type = WM_SETCURSOR,
                    .point_arg1 = pt
                });
            }
        } else {
            /* Not over any normal window - i.e. it's over the desktop. */
            struct window* desktop = WmGetDesktop();
            struct point pt;
            pt.x = mouse_x;
            pt.y = mouse_y;
            WmPostMessage((struct msg) {
                .win = desktop,
                .type = WM_SETCURSOR,
                .point_arg1 = pt
            });
        }
        WmUnlock();
        KeDerefObject(deepest_child);       /* WmGetDeepestAtPoint adds a reference */
    }

    prev_mouse_buttons = mouse_buttons;
    mouse_buttons = click_bits;

    // Mouse down
    if ((mouse_buttons & MOUSE_BUTTON_LEFT) && !(prev_mouse_buttons & MOUSE_BUTTON_LEFT)) {
        struct window* win = WmGetToplevelAtPoint(mouse_x, mouse_y, true);
        
        if (win != NULL) {
            if (WmIsAppHung(win->app, true)) {
                /* TODO: probably show a 'this window isn't responding' message */
            }
            WmCallWinProc(win, (struct msg) {
                .win = win,
                .type = WM_TOPLEVEL_MOUSEDOWN,
                .point_arg1 = (struct point) {
                    .x = mouse_x,
                    .y = mouse_y,
                }
            });
            KeDerefObject(win);
        } else {
            WmSetForegroundWindow(NULL);
        }
    }
    
    bool retv = false;

    // Mouse up
    if (!(mouse_buttons & MOUSE_BUTTON_LEFT) && (prev_mouse_buttons & MOUSE_BUTTON_LEFT)) {
        if (dragging_win != NULL) {
            WmStopDraggingWindow();
            retv = true;
        }
        if (resizing_win != NULL) {
            WmStopResizingWindow();
            retv = true;
        }
    }

    prev_mouse_pt = mouse_pt;
    return retv;
}


static void WmProcessMessage(struct msg msg) {
    switch (msg.type) {
    case SYSMSG_LOWMEMORY:
        KeReclaimMemory();
        break;

    case SYSMSG_MOUSEEVENT:
        WmHandleMouse(msg.rect_arg.x, msg.rect_arg.y, msg.i_arg);
        break;

    case SYSMSG_THREAD_TERM:
        KeCleanupTerminatedThread((struct thread*) msg.p_arg);
        break;

    case SYSMSG_UNLOAD_MODULE:
        /* A module that has failed after it was started, and that can't say so by what InitDriver() returned. */
        KeFinishModuleUnload((struct module_instance*) msg.p_arg);
        break;
    }
}

static void WmRepaintIfNeeded(struct window* win) {
    /* The application threads change a window's regions (under the lock) at any time. */
    WmLock();
    bool needed = WmCheckIfPaintRequired(win);
    WmUnlock();
    if (needed) {
        WmCallWinProc(win, (struct msg) {
            .type = WM_PAINT,
            .win = win
        });
    }
}

/*
 * Stands in for a usermode application, until there are real ones: it owns the test windows, and pumps their
 * messages (the same way as GetMessage/DispatchMessage would) on a thread of its own, alongside the window manager's
 * thread, which pumps the desktop's. WmAppGetMessage paints its windows (when they are invalidated, a wake-up is
 * posted to it) before it returns each message.
 */
indirect static void WmTestAppThread(void* context) {
    KeBeginNewThread();
    struct app* app = context;
    struct msg msg;
    while (true) {
        if (WmAppGetMessage(app, &msg, false) == 0) {
            WmDispatchMessage(msg);
        }
    }
}

/* Appends an unsigned number, in decimal, to the end of 'str' (which has room for 'max' bytes in all). */
static pageable void AppendNumber(char* str, size_t max, size_t value) {
    size_t len = strlen(str);
    if (len < max) {
        FormatInt(str + len, max - len, value, 10);
    }
}

#define GAUGE_X     175
#define GAUGE_Y     10
#define GAUGE_W     100
#define GAUGE_H     25

indirect static pageable int RamMonitorWindowProc(struct window* win, struct msg msg) {
    static uint64_t idle = 0;
    static uint64_t prev = 0;
    uint64_t now        = KeGetTimeSinceBoot();
    uint64_t idle_total = KeGetTimeSpentInIdle();
    static uint64_t idle_delta = 0;
    idle_delta += idle_total - idle;
    static uint64_t time_delta = 0;
    time_delta += now - prev;
    static int cpu_use_percent = 0;

    if (idle == 0 || prev == 0) {
        /* Prevent nonsense the first time */
        cpu_use_percent = -1;
    } else if (time_delta > MS_TO_NS(1000)) {
        /* Idle time is summed over every CPU, so the time available is wall time x CPUs. */
        uint64_t capacity = time_delta * (uint64_t) KeGetNumActiveCpus();
        if (idle_delta > capacity) {
            idle_delta = capacity;      /* the time is charged in whole ticks, so a short window can overshoot */
        }
        cpu_use_percent = (int) (100 * (capacity - idle_delta) / capacity);
        time_delta = 0;
        idle_delta = 0;
    }

    idle = idle_total;
    prev = now;

    switch (msg.type) {
    case WM_PAINT: {
        struct dc* dc = WmBeginPaint(win);
        CdPaintRectWithBrush(
            dc,
            0, 0, win->local_client_bound.w, win->local_client_bound.h,
            CdGetStockBrush(STOCK_BRUSH_WHITE)
        );
        CdDrawTextLine(
            dc, 
            WmGetSystemFontBold(), 
            "Free Memory:", 
            (struct point) {.x = 10, .y = 10}, 
            200,
            CdEverythingRegion(), 
            BlackColour(),
            TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR | TEXTLINEOUT_TOP | TEXTLINEOUT_LEFT
                | TEXTLINEOUT_USEKERN | TEXTLINEOUT_UTF8 
                | TEXTLINEOUT_STOP_ON_NEWLINE | TEXTLINEOUT_STOP_ON_TAB,
            NULL,
            0
        );
        char str[128];
        size_t free_kb = KeGetFreeMemory() / 1024;
        size_t total_kb = KeGetTotalMemory() / 1024;
        int percent = total_kb != 0 ? (int) (free_kb * 100 / total_kb) : 0;

        char unit_prefix[2] = "K";
        if (total_kb > 99999) {
            unit_prefix[0] = 'M';
            total_kb /= 1024;
            free_kb /= 1024;
        }

        str[0] = 0;
        AppendNumber(str, sizeof(str), free_kb);
        strcat(str, " / ");
        AppendNumber(str, sizeof(str), total_kb);
        strcat(str, " ");
        strcat(str, unit_prefix);
        strcat(str, "B (");
        AppendNumber(str, sizeof(str), percent);
        strcat(str, "% free)");

        CdDrawTextLine(
            dc, 
            WmGetSystemFont(), 
            str, 
            (struct point) {.x = 10, .y = 10 + 15}, 
            500,
            CdEverythingRegion(), 
            BlackColour(),
            TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR | TEXTLINEOUT_TOP | TEXTLINEOUT_LEFT
                | TEXTLINEOUT_USEKERN | TEXTLINEOUT_UTF8 
                | TEXTLINEOUT_STOP_ON_NEWLINE | TEXTLINEOUT_STOP_ON_TAB,
            NULL,
            0
        );

        /* The black rectangle is the border; the inside is the bar, then white for the unfilled part. */
        CdPaintRectWithBrush(dc, GAUGE_X, GAUGE_Y, GAUGE_W, GAUGE_H, CdGetStockBrush(STOCK_BRUSH_BLACK));

        int inner_x = GAUGE_X + 1;
        int inner_y = GAUGE_Y + 1;
        int inner_w = GAUGE_W - 2;
        int inner_h = GAUGE_H - 2;
        int fill_w = total_kb != 0 ? (int) (free_kb * inner_w / total_kb) : 0;
        if (fill_w > inner_w) fill_w = inner_w;

        colour_t col = percent > 25 ? CreateColour(0, 0x80, 0)
                     : percent > 10 ? CreateColour(230, 160, 0)
                     :                CreateColour(0xFF, 0, 0);
        struct brush* fill = CdCreateSolidBrush(col);
        if (fill != NULL && fill_w > 0) {
            CdPaintRectWithBrush(dc, inner_x, inner_y, fill_w, inner_h, fill);
        }
        if (fill != NULL) {
            KeDerefObject(fill);        /* same as the titlebar brush in defwinproc.c */
        }
        if (fill_w < inner_w) {
            CdPaintRectWithBrush(dc, inner_x + fill_w, inner_y, inner_w - fill_w, inner_h,
                                 CdGetStockBrush(STOCK_BRUSH_WHITE));
        }


        CdDrawTextLine(
            dc, 
            WmGetSystemFontBold(), 
            "CPU Usage:", 
            (struct point) {.x = 10, .y = 50}, 
            200,
            CdEverythingRegion(), 
            BlackColour(),
            TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR | TEXTLINEOUT_TOP | TEXTLINEOUT_LEFT
                | TEXTLINEOUT_USEKERN | TEXTLINEOUT_UTF8 
                | TEXTLINEOUT_STOP_ON_NEWLINE | TEXTLINEOUT_STOP_ON_TAB,
            NULL,
            0
        );

        if (cpu_use_percent == -1) {
            strcpy(str, "Calculating...");
        } else {
            str[0] = 0;
            AppendNumber(str, sizeof(str), cpu_use_percent);
            strcat(str, "%");
        }
        
        CdDrawTextLine(
            dc, 
            WmGetSystemFont(), 
            str, 
            (struct point) {.x = 10, .y = 50 + 15}, 
            500,
            CdEverythingRegion(), 
            BlackColour(),
            TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR | TEXTLINEOUT_TOP | TEXTLINEOUT_LEFT
                | TEXTLINEOUT_USEKERN | TEXTLINEOUT_UTF8 
                | TEXTLINEOUT_STOP_ON_NEWLINE | TEXTLINEOUT_STOP_ON_TAB,
            NULL,
            0
        );

        WmEndPaint(win, dc);
        return 0;
    }
    default:
        return WmDefaultWindowProcedure(win, msg);
    }
}

/* Let some additional setup work happen concurrently with message pumping. */
/* Any function calling `KeBeginNewThread` must be resident. */
indirect void WmBackgroundBootThread(void*) {
    KeBeginNewThread();
    ArchInit3();
    KeTerminateThread(KeGetCurrentThread());
}

/* The windows that are there until there are real applications to make some. Only runs once, at the start. */
static pageable no_inline void WmCreateTestWindows(void) {
    struct rect w1pos = (struct rect) {
        .x = 10, .y = 10, .w = 300, .h = 125 //75
    };
    struct rect w2pos = (struct rect) {
        .x = 175, .y = 175, .w = 450, .h = 150
    };
    struct rect w3pos = (struct rect) {
        .x = 50, .y = 50, .w = 300, .h = 150
    };

    WmCreateWindowClass("ram", RamMonitorWindowProc, CS_NOVTRESIZE | CS_NOHZRESIZE);

    struct app* test_app = WmCreateApp();
    if (test_app != NULL) {
        struct window* win2 = WmCreateWindow(test_app, WmGetDesktop(), NULL, w2pos, WS_DEFAULT_CLIP, true);
        WmSetManagedWindowText(win2, "Window 2", true);
        if (win2 != NULL) {
            WmCreateWindow(test_app, win2, ".edit", w3pos, WS_DEFAULT_CLIP, true);
        }

        struct window* win = WmCreateWindow(test_app, WmGetDesktop(), "ram", w1pos, WS_DEFAULT_CLIP, true);
        WmSetManagedWindowText(win, "RAM Monitor", true);

        /* The app is never given up (this is the reference WmCreateApp returned), so the thread needs none of its own.
           The creation of the windows woke it, so it sends them their first WM_PAINT as soon as it starts. */
        KeCreateThread(KeGetKernelVas(), WmTestAppThread, test_app);
    }
}

indirect export _Noreturn void WmMainloop(void) {
    KeSetThreadPriority(KeGetCurrentThread(), PRIORITY_MAX);

    struct msg msg;
    wm_mainloop_started = true;

    WmCreateTestWindows();

    WmCallWinProc(WmGetDesktop(), (struct msg) {
        .type = WM_PAINT
    });

    KeCreateThread(KeGetKernelVas(), WmBackgroundBootThread, NULL);

    while (true) {
        extern bool anything_happened;
        /* On an error 'msg' still holds the previous message, which must not be handled twice. */
        if (KeGetMessage(KeGetSystemMessageBox(), &msg, TIMEOUT_INFINITE) == 0) {
            WmProcessMessage(msg);
        }

        int r = WmAppGetMessage(WmGetDesktop()->app, &msg, true);
        if (r == 0) {
            WmDispatchMessage(msg);
        }

        if (anything_happened) {
            anything_happened = false;      
            WmRepaintIfNeeded(WmGetDesktop());
        }
    }

    (void) WmProcessMessage;
    (void) msg;
}