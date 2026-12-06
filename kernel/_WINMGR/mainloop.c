
#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <msgbox.h>
#include <vfs.h>
#include <timer.h>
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
#include "winmgr_internal.h"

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

static void WmStopResizingWindow(void) {
    if (resizing_win != NULL) {
        struct rect r = resizing_win->local_win_bound;
        
        r = WmApplyResizeDelta(r, mouse_x - drag_mouse_start_x, mouse_y - drag_mouse_start_y,
                                resize_hit_test_results);
        
        WmChangePosition(resizing_win, r, true); 
        KeDerefObject(resizing_win);
        resizing_win = NULL;
    }
}

static void WmStopDraggingWindow(void) {
    if (dragging_win != NULL) {
        struct rect r = dragging_win->local_win_bound;
        r.x += mouse_x - drag_mouse_start_x;
        r.y += mouse_y - drag_mouse_start_y;
        WmChangePosition(dragging_win, r, true); 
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
    }
}

static void WmRepaintIfNeeded(struct window* win) {
    if (WmCheckIfPaintRequired(win)) {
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
static void WmTestAppThread(void* context) {
    KeBeginNewThread();
    struct app* app = context;
    struct msg msg;
    while (true) {
        if (WmAppGetMessage(app, &msg, false) == 0) {
            WmDispatchMessage(msg);
        }
    }
}

/*
static void TestDiskRead(void*) {
    KeBeginNewThread();
    struct file* f;
    KeOpenFile("raw-fd0:", O_RDONLY, 0, &f);
    uint8_t* fmm = KeAllocFileMemory(f, 0, 1440 * 1024, 0, 0);
    for (int i = 0; i < 1440 * 2; ++i) {
        uint8_t* fm = fmm + i * 512;
        KeLogPrintf("Sector %d: %X %X %X ... %X %X\n", i, fm[0], fm[1], fm[2], fm[510], fm[511]);
    }
    KeFreeMemory(fmm, 1440 * 1024);
    KeLogPrintf("Freed memory.\n");
    KeDerefObject(f);

    int res = KeOpenFile("drv0:/test3.c", O_RDONLY, 0, &f);
    KeLogPrintf("KeOpenFile: res = %d\n", res);
    fmm = KeAllocFileMemory(f, 0, 4096, 0, 0);
    for (int i = 0; i < 4096; ++i) {
        KeLogPrintf("%c (0x%X)\n", fmm[i], fmm[i]);
    }
    KeFreeMemory(fmm, 4096);
    KeDerefObject(f);

    while (true) {
        KeSleepMilli(100000);
        KeSchedule();
    }
}*/

export pageable _Noreturn void WmMainloop(void) {
    KeSetThreadPriority(KeGetCurrentThread(), PRIORITY_MAX);

    struct msg msg;
    wm_mainloop_started = true;

    struct rect w1pos = (struct rect) {
        .x = 75, .y = 75, .w = 300, .h = 350
    };
    struct rect w2pos = (struct rect) {
        .x = 175, .y = 175, .w = 450, .h = 150
    };
    struct rect w3pos = (struct rect) {
        .x = 50, .y = 50, .w = 50, .h = 50
    };

    struct app* test_app = WmCreateApp();
    if (test_app != NULL) {
        struct window* win = WmCreateWindow(test_app, WmGetDesktop(), NULL, w1pos, true);
        struct window* win2 = WmCreateWindow(test_app, WmGetDesktop(), NULL, w2pos, true);
        if (win2 != NULL) {
            WmCreateWindow(test_app, win2, NULL, w3pos, true);
        }
        (void) win;

        /* The app is never given up (this is the reference WmCreateApp returned), so the thread needs none of its own.
           The creation of the windows woke it, so it sends them their first WM_PAINT as soon as it starts. */
        KeCreateThread(KeGetKernelVas(), WmTestAppThread, test_app);
    }

    WmCallWinProc(WmGetDesktop(), (struct msg) {
        .type = WM_PAINT
    });

    //KeCreateThread(KeGetKernelVas(), TestDiskRead, NULL);

    size_t prev_kb_free = 0;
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
        {
            size_t kb_free = KeGetFreeMemory() / 1024;
            char str[16];
            strcpy(str, "---- KB free");
            str[3] = ((kb_free / 1) % 10) + '0';
            str[2] = ((kb_free / 10) % 10) + '0';
            str[1] = ((kb_free / 100) % 10) + '0';
            str[0] = ((kb_free / 1000) % 10) + '0';

            if (prev_kb_free != kb_free) {
                prev_kb_free = kb_free;
                struct region rgn = CdCreateRectRegion(0, 0, 200, 20);
                WmInvalidateRegion(WmGetDesktop(), rgn, true);
                CdFreeRegion(rgn);
                WmRepaintIfNeeded(WmGetDesktop());    
            }
            extern void VGADrawString(int x, int y, int pt, uint8_t col, const char* s, bool bold, bool italic);
            VGADrawString(0, 0, 12, 0, str, false, false);
        }
    }

    (void) WmProcessMessage;
    (void) msg;
}
