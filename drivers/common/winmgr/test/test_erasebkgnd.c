/*
 * Tests for WM_ERASEBKGND and WmPaintParentBackground(): that a window with no background of its own gets its parent
 * to paint it, in the parent's coordinates and where the window's clip allows, with a DC of its own. The windows have no app
 * and are left behind when it is done (there is no way to destroy a window yet). Call RunWmEraseBkgndTests() once the window
 * manager is running; it is not part of the driver (the Makefile leaves out test/).
 */

#include <common.h>
#include <log.h>
#include <errno.h>
#include <string.h>
#include <_WINMGR/api.h>
#include <_WINMGR/winmgr_internal.h>

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++failures;                                                         \
            KeLogPrintf("ERASE TEST FAILED: %s (line %d)\n", #cond, __LINE__);  \
        }                                                                       \
    } while (0)

/* What the "backed" class (which has a background of its own) was asked to do. */
static struct {
    int count;
    struct window* win;
    struct dc* dc;
    int tx, ty;
    struct region clip;
} last;

static void ForgetLast(void) {
    CdFreeRegion(last.clip);
    memset(&last, 0, sizeof(last));
}

static int BackedProc(struct window* win, struct msg msg) {
    if (msg.type == WM_ERASEBKGND) {
        struct dc* dc = msg.p_arg;
        int tx = 0, ty = 0;
        CdLogicalToDevice(dc, &tx, &ty);        /* where the origin is: the translation, as nothing else is set */
        ++last.count;
        last.win = win;
        last.dc = dc;
        last.tx = tx;
        last.ty = ty;
        CdFreeRegion(last.clip);
        last.clip = CdGetCopyOfClipRegion(dc);
        return 0;
    }
    return WmDefaultWindowProcedure(win, msg);
}

/* A window with no background: it asks its parent. */
static int ClearProc(struct window* win, struct msg msg) {
    if (msg.type == WM_ERASEBKGND) {
        return WmPaintParentBackground(win, msg.p_arg);
    }
    return WmDefaultWindowProcedure(win, msg);
}

static bool SameRegion(struct region a, struct region b) {
    struct region x = CdSubtractRegion(a, b);
    struct region y = CdSubtractRegion(b, a);
    bool same = CdIsRegionEmpty(x) && CdIsRegionEmpty(y);
    CdFreeRegion(x);
    CdFreeRegion(y);
    return same;
}

static struct window* Make(struct window* parent, const char* cls, int x, int y, int w, int h) {
    return WmCreateWindow(NULL, parent, cls, (struct rect) {.x = x, .y = y, .w = w, .h = h}, WS_DEFAULT_CLIP, true);
}

static int ExpectedOriginX(struct window* win) {
    return win->global_offset_cached.x + win->local_client_bound.x - win->local_win_bound.x;
}

static int ExpectedOriginY(struct window* win) {
    return win->global_offset_cached.y + win->local_client_bound.y - win->local_win_bound.y;
}

/* Sends WM_ERASEBKGND to `win` with a DC whose clip is the window's visible region (as painting it would have) and whose
   translation is something that nothing should change. Returns what the window answered. */
static int EraseThrough(struct window* win, struct region* clip_used) {
    struct dc* dc = WmGetDC();
    CHECK(dc != NULL);
    if (dc == NULL) {
        return ENOMEM;
    }
    CdSetClipRegion(dc, win->vis_rgn);
    CdSetTranslation(dc, 77, 88);
    *clip_used = CdGetCopyOfClipRegion(dc);

    int r = WmDispatchMessage((struct msg) {.type = WM_ERASEBKGND, .win = win, .p_arg = dc});

    int tx = 0, ty = 0;
    CdLogicalToDevice(dc, &tx, &ty);
    CHECK(tx == 77 && ty == 88);            /* the caller's DC is as it was */
    CHECK(last.dc != dc);                       /* and it wasn't what the parent drew on */
    WmReturnDC(dc);
    return r;
}

static void TestChildAsksParent(void) {
    struct window* parent = Make(WmGetDesktop(), "t_backed", 400, 300, 300, 250);
    CHECK(parent != NULL);
    if (parent == NULL) return;
    struct window* child = Make(parent, "t_clear", 20, 40, 100, 60);
    CHECK(child != NULL);
    if (child == NULL) return;

    ForgetLast();
    struct region clip;
    CHECK(EraseThrough(child, &clip) == 0);
    CHECK(last.count == 1);
    CHECK(last.win == parent);
    CHECK(last.tx == ExpectedOriginX(parent) && last.ty == ExpectedOriginY(parent));
    CHECK(SameRegion(last.clip, clip));
    CHECK(!CdIsRegionEmpty(last.clip));
    CdFreeRegion(clip);

    /* A window with no background all the way up: each asks the next, and it is the first one that has one that is drawn. */
    struct window* grandchild = Make(child, "t_clear", 10, 10, 40, 20);
    CHECK(grandchild != NULL);
    if (grandchild == NULL) return;
    ForgetLast();
    CHECK(EraseThrough(grandchild, &clip) == 0);
    CHECK(last.count == 1 && last.win == parent);
    CHECK(last.tx == ExpectedOriginX(parent) && last.ty == ExpectedOriginY(parent));
    CHECK(SameRegion(last.clip, clip));
    CdFreeRegion(clip);

    /* No parent to ask (the desktop), and arguments that are no good. */
    struct dc* dc = WmGetDC();
    CHECK(WmPaintParentBackground(WmGetDesktop(), dc) == ENOENT);
    CHECK(WmPaintParentBackground(NULL, dc) == EINVAL);
    CHECK(WmPaintParentBackground(child, NULL) == EINVAL);
    WmReturnDC(dc);

    /* A toplevel window with no background asks the desktop, which is a window like any other, and has none to give: its procedure
       says so (1) and leaves the painting of it to its WM_PAINT. */
    struct window* other = Make(WmGetDesktop(), "t_clear", 420, 320, 100, 100);
    struct window* under_other = Make(other, "t_clear", 5, 5, 20, 20);
    CHECK(other != NULL && under_other != NULL);
    dc = WmGetDC();
    CdSetClipRegion(dc, under_other->vis_rgn);
    CHECK(WmPaintParentBackground(under_other, dc) == 1);       /* `other` asked the desktop in turn */
    CHECK(WmPaintParentBackground(other, dc) == 1);
    WmReturnDC(dc);
}

static void TestDefaultPaintErasesItself(void) {
    struct window* win = Make(WmGetDesktop(), "t_backed", 440, 340, 200, 120);
    CHECK(win != NULL);
    if (win == NULL) return;
    ForgetLast();
    /* The default WM_PAINT asks the window to erase its own background before anything else, in its client coordinates. */
    WmDispatchMessage((struct msg) {.type = WM_PAINT, .win = win});
    CHECK(last.count == 1);
    CHECK(last.win == win);
    CHECK(last.tx == ExpectedOriginX(win) && last.ty == ExpectedOriginY(win));
    CHECK(!CdIsRegionEmpty(last.clip));
}

void RunWmEraseBkgndTests(void) {
    failures = 0;
    WmCreateWindowClass("t_backed", BackedProc, 0);
    WmCreateWindowClass("t_clear", ClearProc, 0);
    TestChildAsksParent();
    TestDefaultPaintErasesItself();
    ForgetLast();
    if (failures == 0) {
        KeLogPrintf("wm erase background tests: ALL PASSED\n");
    } else {
        KeLogPrintf("wm erase background tests: %d FAILED\n", failures);
    }
}
