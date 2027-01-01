
#include <obj.h>
#include <heap.h>
#include <log.h>
#include <phys.h>
#include <mutex.h>
#include <omf.h>
#include <kgfx.h>
#include <_WINMGR/winmgr_internal.h>

#define DESKTOP_COLOUR 0xFF2080FF //0xFF00C9FF

static struct window* desktop_window;
static struct brush* desktop_brush;
static struct app* desktop_app;

export struct window* WmGetDesktop(void) {
    return desktop_window;
}

struct compat_bitmap* desktop_bitmap = NULL;
//static int oom = 0;
indirect int WmDesktopWinProc(struct window* win, struct msg msg) {
    if (win != desktop_window) { 
        return -1;
    }
    switch (msg.type) {
    case WM_SETCURSOR:
        CdSetStandardCursor(CURSOR_NORMAL);
        return 0;

    case WM_ERASEBKGND:
        /* Don't handle this - fall through to paint. */
        return 1;

    case WM_PAINT: {
        struct dc* dc = WmBeginPaint(win);
        if (dc == NULL) {
            return 0;       /* out of memory; still dirty, so it is painted when there is some */
        }
        if (desktop_bitmap == NULL) {//} && KeGetFreeMemory() > 1024 * 1024 * 4) {
            struct open_mapped_file omf;
            if (KeOpenAndMapFile("drv0:/SYSTEM/WATTLE.BMP", OMF_TRANSPARENT_DECOMPRESS, &omf) == 0) {
                desktop_bitmap = CdCreateCompatibleBitmapStretched(dc, omf.f, win->local_win_bound.w, win->local_win_bound.h);
                KeOmfClose(&omf);
            }
        }
        /*if (KeIsMemoryLow() || oom > 0 || desktop_bitmap == NULL) {
            if (KeIsMemoryLow() && oom == 0) {
                WmInvalidateWindow(desktop_window, true);
            }
            oom = 256;
            CdPaintRectWithBrush(dc, 0, 0, win->local_win_bound.w, win->local_win_bound.h, desktop_brush);
        } else {
            if (oom > 0 && !KeIsMemoryRunningLow()) {
                --oom;
                if (oom == 0) {
                    WmInvalidateWindow(desktop_window, true);
                }
            }*/
            CdPaintBitmap(dc, desktop_bitmap, (struct point) {.x = 0, .y = 0});
        //}
        WmEndPaint(win, dc);
        return 0;
    }
    
    default:
        return WmDefaultWindowProcedure(win, msg);
    }
}

pageable void WmInitDesktopWindowSubsystem() {
    desktop_app = WmCreateApp();
    desktop_brush = CdCreateSolidBrush(DESKTOP_COLOUR);
    WmCreateWindowClass(".DESKTOP", WmDesktopWinProc, CS_ALLCLIENT);
    struct graphics_driver* kg = KeGetKernelGraphicsDriver();
    struct graphics_capabilities caps = kg->get_capabilities(kg);
    int w = caps.screen_w_px;
    int h = caps.screen_h_px;
    desktop_window = WmCreateWindow(desktop_app, NULL, ".DESKTOP", (struct rect) {.x = 0, .y = 0, .w = w, .h = h}, WS_CLIPCHILDREN, false);
}
