#include <common.h>
#include <obj.h>
#include <string.h>
#include <transfer.h>
#include <syscall.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

indirect pageable size_t SysCreateRoundedRectRegion(size_t rect_ptr, size_t radius, size_t, size_t) {
    if (KeIsOutOfMemory()) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }
    struct rect rect;
    struct transfer tr = KeCreateTransferReadingFromUser((const void*) rect_ptr, sizeof(struct rect), 0);
    int res = KePerformTransfer(&rect, &tr, sizeof(struct rect));
    if (res != 0) {
        KeSetLastUserError(res);
        return 0;
    }
    int x = rect.x;
    int y = rect.y;
    int w = rect.w;
    int h = rect.h;
    /* 'radius' is a size_t here, so a negative one arrives as a huge value, and is rejected by this too. */
    if (!CdIsShapeInRange(x, y, w, h) || radius > INT16_MAX) {
        KeSetLastUserError(EINVAL);
        return 0;
    }
    struct region rgn = CdCreateRoundedRectRegion(x, y, w, h, (int) radius);
    return (size_t) CdRegionToUserHandle(rgn);
}

export pageableuserexec region_t CreateRoundedRectRegion(int x, int y, int w, int h, int radius) {
    struct rect r;
    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;
    size_t ret = SystemCall3(SYS_CreateRoundedRectRegion, (size_t) &r, radius);
    return (region_t) ret;
}
