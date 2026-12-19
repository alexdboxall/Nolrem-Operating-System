
#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <_WINMGR/winmgr_internal.h>

bool WmIsPointInRect(int x, int y, struct rect r) {
    return (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h);
}

// ADDS A REFERENCE!
struct window* WmGetToplevelAtPoint(int x, int y, bool lock) {
    if (lock) WmLock();
    struct window* win = WmGetDesktop()->first_child;
    while (win) {
        if (WmIsPointInRect(x, y, WmGetGlobalPosition(win, false))) {
            KeRefObject(win);
            if (lock) WmUnlock();
            return win;
        }
        win = win->next_sibling;
    }
    if (lock) WmUnlock();
    return NULL;
}

// ADDS A REFERENCE! (Never NULL: it is the desktop if the point isn't over anything else.)
struct window* WmGetDeepestAtPoint(int x, int y, bool lock) {
    if (lock) WmLock();
    struct window* retv = WmGetDesktop();
    struct window* win = retv->first_child;
    while (win) {
        if (WmIsPointInRect(x, y, WmGetGlobalPosition(win, false))) {
            retv = win;
            win = win->first_child;
            continue;
        }
        win = win->next_sibling;
    }
    KeRefObject(retv);
    if (lock) WmUnlock();
    return retv;
}
