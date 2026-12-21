#include <common.h>
#include <obj.h>
#include <string.h>
#include <syscall.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

indirect pageable size_t SysCreateEllipseRegion(size_t a, size_t b, size_t c, size_t d) {
    if (KeIsOutOfMemory()) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }
    int x = a;
    int y = b;
    int w = c;
    int h = d;
    if (!CdIsShapeInRange(x, y, w, h)) {
        KeSetLastUserError(EINVAL);
        return 0;
    }
    struct region rgn = CdCreateEllipseRegion(x, y, w, h);
    return (size_t) CdRegionToUserHandle(rgn);
}

export pageableuserexec region_t CreateEllipseRegion(int x, int y, int width, int height) {
    size_t ret = SystemCall(SYS_CreateEllipseRegion, x, y, width, height);
    return (region_t) ret;
}
