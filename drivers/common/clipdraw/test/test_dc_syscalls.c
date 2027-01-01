/*
 * Tests for the DC system calls (syscall/dcmapping.c and dcclipregion.c). They call the handlers directly from a kernel
 * thread, as the dispatcher would, so they turn on KeDebugTrustKernelThreadPointers() while they run, to be able to pass pointers
 * of their own. Call RunClipdrawDcSyscallTests() once CLIPDRAW is loaded; it is not
 * part of the driver (the Makefile leaves out test/).
 *
 * Failures are logged and counted (rather than asserted) so that this also reports on a release build.
 */

#include <common.h>
#include <obj.h>
#include <errno.h>
#include <log.h>
#include <syscall.h>
#include <transfer.h>
#include <thread.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++failures;                                                         \
            KeLogPrintf("CLIPDRAW DC TEST FAILED: %s (line %d)\n", #cond, __LINE__); \
        }                                                                       \
    } while (0)

/* The operation numbers of dcmapping.c and dcclipregion.c. */
enum { SET_WORG, SET_WEXT, SET_VORG, SET_VEXT, GET_WORG, GET_WEXT, GET_VORG, GET_VEXT, L2D, D2L };
enum { CLIP_RESTRICT, CLIP_GET };

/* What Deref() does to a handle, without the system call (this is a kernel thread). */
static void Close(size_t handle) {
    struct user_obj_ref* ref = KeValidateUserRefAndAtomicallyRef((void*) handle);
    if (ref != NULL) {
        KeUserDeref(ref);
        KeDerefObject(ref);
    }
}

static int LastErr(void) {
    return KeGetCurrentThread()->last_error;
}

static void TestMapping(void) {
    struct dc* dc = CdCreateDc();
    CHECK(dc != NULL);
    if (dc == NULL) {
        return;
    }
    size_t h = (size_t) KeCreateUserRef(dc);        /* takes our reference */
    CHECK(h != 0);

    /* Nothing, rubbish, and a handle for something else. */
    KeSetLastUserError(0);
    CHECK(SysDcMapping(0, SET_WORG, 1, 1) == EINVAL && LastErr() == EINVAL);
    CHECK(SysDcMapping(h, 99, 1, 1) == EINVAL);
    size_t rgn = (size_t) CdRegionToUserHandle(CdCreateRectRegion(0, 0, 4, 4));
    CHECK(rgn != 0);
    CHECK(SysDcMapping(rgn, SET_WORG, 1, 1) == EINVAL);

    /* The same limits as the kernel's own functions. */
    CHECK(SysDcMapping(h, SET_WEXT, 0, 5) == EINVAL);
    CHECK(SysDcMapping(h, SET_VEXT, 5, 0) == EINVAL);
    CHECK(SysDcMapping(h, SET_WEXT, 40000, 5) == EINVAL);
    CHECK(SysDcMapping(h, SET_WORG, 40000, 5) == EINVAL);
    CHECK(SysDcMapping(h, SET_VORG, 5, (size_t) -40000) == EINVAL);

    /* The ones that work, and that they get to the DC (including negative numbers, which come through as big words). */
    int x, y;
    CHECK(SysDcMapping(h, SET_WORG, 5, (size_t) -7) == 0);
    CHECK(SysDcMapping(h, SET_VORG, 15, 20) == 0);
    CHECK(SysDcMapping(h, SET_WEXT, 1, 1) == 0);
    CHECK(SysDcMapping(h, SET_VEXT, 2, (size_t) -2) == 0);
    CdGetWindowOrg(dc, &x, &y);
    CHECK(x == 5 && y == -7);
    CdGetViewportOrg(dc, &x, &y);
    CHECK(x == 15 && y == 20);
    CdGetWindowExt(dc, &x, &y);
    CHECK(x == 1 && y == 1);
    CdGetViewportExt(dc, &x, &y);
    CHECK(x == 2 && y == -2);

    /* A failed set leaves it as it was. */
    CHECK(SysDcMapping(h, SET_VEXT, 3, 0) == EINVAL);
    CdGetViewportExt(dc, &x, &y);
    CHECK(x == 2 && y == -2);

    /* The ones with a pointer: it's a point, written to (and read from) in place. */
    struct point pt = { 0, 0 };
    CHECK(SysDcMapping(h, GET_WORG, (size_t) &pt, 0) == 0 && pt.x == 5 && pt.y == -7);
    CHECK(SysDcMapping(h, GET_VORG, (size_t) &pt, 0) == 0 && pt.x == 15 && pt.y == 20);
    CHECK(SysDcMapping(h, GET_WEXT, (size_t) &pt, 0) == 0 && pt.x == 1 && pt.y == 1);
    CHECK(SysDcMapping(h, GET_VEXT, (size_t) &pt, 0) == 0 && pt.x == 2 && pt.y == -2);

    /* (x - 5) * 2 + 15, and (y + 7) * -2 + 20. */
    pt = (struct point) { 8, -5 };
    CHECK(SysDcMapping(h, L2D, (size_t) &pt, 0) == 0);
    CHECK(pt.x == 21 && pt.y == 16);
    CHECK(SysDcMapping(h, D2L, (size_t) &pt, 0) == 0);
    CHECK(pt.x == 8 && pt.y == -5);

    /* A pointer that is nowhere (a failed copy says so, and the DC isn't harmed). */
    CHECK(SysDcMapping(h, GET_WORG, 0, 0) != 0);
    CHECK(SysDcMapping(h, L2D, 0, 0) != 0);
    CdGetWindowOrg(dc, &x, &y);
    CHECK(x == 5 && y == -7);

    Close(rgn);
    Close(h);
}

static struct rect BoundsOf(struct region rgn) {
    return CdGetRegionBounds(rgn);
}

static void TestClipRegion(void) {
    struct dc* dc = CdCreateDc();
    CHECK(dc != NULL);
    if (dc == NULL) {
        return;
    }
    size_t h = (size_t) KeCreateUserRef(dc);
    size_t r1 = (size_t) CdRegionToUserHandle(CdCreateRectRegion(0, 0, 10, 10));
    size_t r2 = (size_t) CdRegionToUserHandle(CdCreateRectRegion(100, 100, 5, 5));
    CHECK(h != 0 && r1 != 0 && r2 != 0);

    /* Bad arguments. */
    CHECK(SysDcClipRegion(h, 7, r1, 0) == EINVAL);
    CHECK(SysDcClipRegion(0, CLIP_RESTRICT, r1, 0) == EINVAL);
    KeSetLastUserError(0);
    CHECK(SysDcClipRegion(0, CLIP_GET, 0, 0) == 0 && LastErr() == EINVAL);
    CHECK(SysDcClipRegion(h, CLIP_RESTRICT, 0, 0) == EINVAL);
    CHECK(SysDcClipRegion(h, CLIP_RESTRICT, h, 0) == EINVAL);           /* a DC isn't a region */
    CHECK(SysDcClipRegion(r1, CLIP_RESTRICT, r1, 0) == EINVAL);         /* nor is a region a DC */

    /* It starts as everything, so restricting to a rectangle gives the rectangle. */
    CHECK(SysDcClipRegion(h, CLIP_RESTRICT, r1, 0) == 0);
    struct region copy = CdGetCopyOfClipRegion(dc);
    struct rect b = BoundsOf(copy);
    CHECK(b.x == 0 && b.y == 0 && b.w == 10 && b.h == 10);
    CdFreeRegion(copy);

    /* ...and a copy of it comes back from GET, which is its own region. */
    size_t got = SysDcClipRegion(h, CLIP_GET, 0, 0);
    CHECK(got != 0 && got != r1);
    struct uregion* ur = KeValidateUserObjectAndAtomicallyRef((void*) got, OBJ_REGION);
    CHECK(ur != NULL);
    if (ur != NULL) {
        b = BoundsOf(CdUserRegionToRegion(ur));
        CHECK(b.x == 0 && b.y == 0 && b.w == 10 && b.h == 10);
        KeDerefObject(ur);
    }
    Close(got);

    /* It can't be made bigger again: restricting with a region that is elsewhere leaves nothing. */
    CHECK(SysDcClipRegion(h, CLIP_RESTRICT, r2, 0) == 0);
    copy = CdGetCopyOfClipRegion(dc);
    CHECK(CdIsRegionEmpty(copy));
    CdFreeRegion(copy);

    /* The region is in logical coordinates: with a mapping it is moved to where it is in the device. */
    struct dc* dc2 = CdCreateDc();
    CHECK(dc2 != NULL);
    if (dc2 != NULL) {
        size_t h2 = (size_t) KeCreateUserRef(dc2);
        CHECK(SysDcMapping(h2, 2 /* SET_VORG */, 100, 50) == 0);
        CHECK(SysDcClipRegion(h2, CLIP_RESTRICT, r1, 0) == 0);
        copy = CdGetCopyOfClipRegion(dc2);
        b = BoundsOf(copy);
        CHECK(b.x == 100 && b.y == 50 && b.w == 10 && b.h == 10);
        CdFreeRegion(copy);
        Close(h2);
    }

    Close(r1);
    Close(r2);
    Close(h);
}

void RunClipdrawDcSyscallTests(void) {
    failures = 0;
    KeDebugTrustKernelThreadPointers(true);
    TestMapping();
    TestClipRegion();
    KeDebugTrustKernelThreadPointers(false);
    if (failures == 0) {
        KeLogPrintf("clipdraw dc syscall tests: ALL PASSED\n");
    } else {
        KeLogPrintf("clipdraw dc syscall tests: %d FAILED\n", failures);
    }
}
