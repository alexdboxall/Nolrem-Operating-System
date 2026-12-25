#include <common.h>
#include <string.h>
#include <limits.h>
#include <log.h>
#include <heap.h>
#include <errno.h>

#include <CLIPDRAW/dynamic_array.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/region_internal.h>
#include <CLIPDRAW/clipdraw_internal.h>

#include "iter_ctxt.h"

struct iterate_region_thunk_context {
    void* user_context;
    int (*rect_callback)(struct rect r, void* context, int rv, bool* cancel);
};

struct iterate_in_rect_context {
    int x0, y0, x1, y1;
    int (*callback)(struct rect r, void* context, int rv, bool* cancel);
    void* context;
};

indirect static bool CdIterateRegionThunk(int y0, int y1, int x0, int x1, int* retv, void* context) {
    struct iterate_region_thunk_context* thunk_context = (struct iterate_region_thunk_context*) context;
    struct rect r = (struct rect) {
        .x = (int) x0,
        .y = (int) y0,
        .w = (int) (x1 - x0),
        .h = (int) (y1 - y0)
    };
    bool cancel = false;
    *retv = thunk_context->rect_callback(r, thunk_context->user_context, *retv, &cancel);
    return cancel;
}

int CdIterateRegion(
    struct region rgn, 
    int (*rect_callback)(struct rect r, void* context, int rv, bool* cancel), 
    void* context,
    int init_rv
) {
    struct iterate_region_thunk_context thunk_context = (struct iterate_region_thunk_context) {
        .user_context = context,
        .rect_callback = rect_callback
    };

    /* 
     * This lives in our frame for the whole of the iteration, which is exactly
     * as stable as the context needs it to be. No allocation, so no failure.
     */
    uint8_t prev_small_mode[16];
    struct region_iteration_context ctxt = CdCreateIterationContext(&rgn, prev_small_mode);
    return CdIterateRegionCoroutine(rgn, init_rv, (void*)&thunk_context, &ctxt, NULL, CdIterateRegionThunk);
}

indirect static bool CdIterateInRectBandCallback(int y0, int y1, int* retv, void* context) {
    (void) y1;
    (void) retv;
    struct iterate_in_rect_context* c = context;

    /* The bands go down the region, so once one is below the rectangle, the rest of them are as well. */
    return y0 >= c->y1;
}

indirect static bool CdIterateInRectRectCallback(int y0, int y1, int x0, int x1, int* retv, void* context) {
    struct iterate_in_rect_context* c = context;

    /* All in ints: a region can be a lot bigger than a struct rect can say (CdEverythingRegion), but the part that is in the rectangle can't be. */
    int top = y0 > c->y0 ? y0 : c->y0;
    int bottom = y1 < c->y1 ? y1 : c->y1;
    int left = x0 > c->x0 ? x0 : c->x0;
    int right = x1 < c->x1 ? x1 : c->x1;
    if (top >= bottom || left >= right) {
        return false;
    }

    struct rect r = {
        .x = (int16_t) left,
        .y = (int16_t) top,
        .w = (int16_t) (right - left),
        .h = (int16_t) (bottom - top)
    };
    bool cancel = false;
    *retv = c->callback(r, c->context, *retv, &cancel);
    return cancel;
}

int CdIterateRegionInRect(
    struct region rgn,
    int x0, int y0, int x1, int y1,
    int (*callback)(struct rect r, void* context, int rv, bool* cancel),
    void* context,
    int init_rv
) {
    if (x0 >= x1 || y0 >= y1) {
        return init_rv;
    }

    struct iterate_in_rect_context c = {
        .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1,
        .callback = callback,
        .context = context
    };
    uint8_t prev_small_mode[16];
    struct region_iteration_context ctxt = CdCreateIterationContext(&rgn, prev_small_mode);
    return CdIterateRegionCoroutine(rgn, init_rv, &c, &ctxt, CdIterateInRectBandCallback, CdIterateInRectRectCallback);
}
