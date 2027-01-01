/*
 * Tests for WS_CLIPCHILDREN and WS_CLIPSIBLINGS in the window manager: what is in a window's visible region. The windows
 * have no app, so nothing is painted, and they are left behind when it is done (there is no way to destroy a window yet),
 * at the bottom right of the screen. Call RunWmClipFlagTests() once the window manager is running; it is not part of the
 * driver (the Makefile leaves out test/).
 */

#include <common.h>
#include <log.h>
#include <_WINMGR/api.h>
#include <_WINMGR/winmgr_internal.h>

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++failures;                                                         \
            KeLogPrintf("CLIP TEST FAILED: %s (line %d)\n", #cond, __LINE__);   \
        }                                                                       \
    } while (0)

/* Whether the screen point is in the window's visible region. */
static bool Visible(struct window* win, int x, int y) {
    struct region pt = CdCreateRectRegion(x, y, 1, 1);
    struct region both = CdIntersectRegion(win->vis_rgn, pt);
    bool in = !CdIsRegionEmpty(both);
    CdFreeRegion(both);
    CdFreeRegion(pt);
    return in;
}

static struct window* Make(struct window* parent, int x, int y, int w, int h) {
    return WmCreateWindow(NULL, parent, NULL, (struct rect) {.x = x, .y = y, .w = w, .h = h}, WS_DEFAULT_CLIP, true);
}

/*
 * Toplevel T at the screen's (300,200) (so its children are at (300+x, 200+y) on the screen, but for the border and title bar
 * this window class has, which is taken to be the same for every window here), and it is big enough to have windows in.
 * Points are picked well inside the windows, so that the non-client area doesn't matter.
 */
static void TestDefaults(void) {
    struct window* top = Make(WmGetDesktop(), 300, 200, 300, 250);
    CHECK(top != NULL);
    if (top == NULL) return;
    CHECK((top->style & (WS_CLIPCHILDREN | WS_CLIPSIBLINGS)) == (WS_CLIPCHILDREN | WS_CLIPSIBLINGS));

    struct window* kid = Make(top, 20, 40, 100, 100);
    CHECK(kid != NULL);
    if (kid == NULL) return;
    int kx = kid->global_offset_cached.x + 50;
    int ky = kid->global_offset_cached.y + 50;
    CHECK(Visible(kid, kx, ky));
    CHECK(!Visible(top, kx, ky));               /* the child is taken out of the parent */

    /* Siblings: the one in front is taken out of the one behind. */
    struct window* front = Make(top, 70, 90, 100, 100);
    int fx = front->global_offset_cached.x + 10;
    int fy = front->global_offset_cached.y + 10;        /* (where it overlaps `kid`) */
    CHECK(Visible(front, fx, fy));
    CHECK(!Visible(kid, fx, fy));
    CHECK(Visible(kid, kx - 40, ky - 40));              /* not overlapped */
}

static void TestNoClipChildren(void) {
    struct window* top = Make(WmGetDesktop(), 320, 220, 300, 250);
    CHECK(top != NULL);
    if (top == NULL) return;
    top->style &= ~WS_CLIPCHILDREN;

    struct window* kid = Make(top, 20, 40, 100, 100);
    CHECK(kid != NULL);
    if (kid == NULL) return;
    int kx = kid->global_offset_cached.x + 50;
    int ky = kid->global_offset_cached.y + 50;
    CHECK(Visible(kid, kx, ky));
    CHECK(Visible(top, kx, ky));                /* both of them have it */

    /* Moving the child doesn't take it out of the parent where it goes, and the parent still has where it was. */
    WmChangePosition(kid, (struct rect) {.x = 120, .y = 40, .w = 100, .h = 100}, true, true);
    int nx = kid->global_offset_cached.x + 50;
    int ny = kid->global_offset_cached.y + 50;
    CHECK(nx != kx);
    CHECK(Visible(kid, nx, ny) && Visible(top, nx, ny));
    CHECK(Visible(top, kx, ky) && !Visible(kid, kx, ky));

    /* A window recomputed from scratch (as it is when raised) agrees. */
    WmRaiseToTop(kid, true);
    CHECK(Visible(top, nx, ny));
}

static void TestNoClipSiblings(void) {
    struct window* top = Make(WmGetDesktop(), 340, 240, 300, 250);
    CHECK(top != NULL);
    if (top == NULL) return;
    struct window* back = Make(top, 20, 40, 100, 100);
    back->style &= ~WS_CLIPSIBLINGS;
    struct window* front = Make(top, 70, 90, 100, 100);         /* created later, so in front of `back` */
    CHECK(back != NULL && front != NULL);
    if (back == NULL || front == NULL) return;

    int ox = front->global_offset_cached.x + 10;
    int oy = front->global_offset_cached.y + 10;        /* inside both */
    CHECK(Visible(front, ox, oy));
    /* `back` was made before the flag was cleared, so is missing this until it is next worked out from scratch: move it. */
    WmChangePosition(back, (struct rect) {.x = 20, .y = 40, .w = 100, .h = 100}, true, true);
    CHECK(Visible(back, ox, oy));
    CHECK(Visible(front, ox, oy));

    /* Moving the window in front does not take its place from back. */
    WmChangePosition(front, (struct rect) {.x = 60, .y = 80, .w = 100, .h = 100}, true, true);
    CHECK(Visible(back, ox, oy));
    /* A new window in front still doesn't. */
    struct window* newer = Make(top, 60, 80, 100, 100);
    CHECK(newer != NULL);
    CHECK(Visible(back, ox, oy));
    CHECK(Visible(newer, ox, oy));
}

void RunWmClipFlagTests(void) {
    failures = 0;
    TestDefaults();
    TestNoClipChildren();
    TestNoClipSiblings();
    if (failures == 0) {
        KeLogPrintf("wm clip flag tests: ALL PASSED\n");
    } else {
        KeLogPrintf("wm clip flag tests: %d FAILED\n", failures);
    }
}
