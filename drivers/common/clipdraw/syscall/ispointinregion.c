#include <common.h>
#include <obj.h>
#include <string.h>
#include <syscall.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

indirect pageable size_t SysIsPointInRegion(size_t a, size_t x, size_t y, size_t) {
    if (KeIsOutOfMemory()) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }
    struct uregion* ua = KeValidateUserObjectAndAtomicallyRef((void*) a, OBJ_REGION);
    if (ua == NULL) {
        KeSetLastUserError(EINVAL);
        return 0;
    }

    bool in = CdIsPointInRegion(ua->rgn, x, y);
    KeDerefObject(ua);
    return in;
}

export pageableuserexec bool IsPointInRegion(region_t a, int x, int y) {
    return (region_t) SystemCall4(SYS_IsPointInRegion, (size_t) a, x, y);
}