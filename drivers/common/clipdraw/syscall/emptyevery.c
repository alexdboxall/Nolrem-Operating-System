#include <common.h>
#include <obj.h>
#include <string.h>
#include <syscall.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

#define TYPE_EMPTY  0
#define TYPE_EVERY  1

indirect pageable size_t SysEmptyOrEveryRegion(size_t type, size_t, size_t, size_t) {
    if (KeIsOutOfMemory()) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }
    if (type == TYPE_EMPTY) {
        return (size_t) CdRegionToUserHandle(CdEmptyRegion());
    } else if (type == TYPE_EVERY) {
        return (size_t) CdRegionToUserHandle(CdEverythingRegion());
    } else {
        KeSetLastUserError(EINVAL);
        return 0;
    }
}

export pageableuserexec region_t EmptyRegion(void) {
    size_t ret = SystemCall2(SYS_EmptyOrEveryRegion, TYPE_EMPTY);
    return (region_t) ret;
}

export pageableuserexec region_t EverythingRegion(void) {
    size_t ret = SystemCall2(SYS_EmptyOrEveryRegion, TYPE_EVERY);
    return (region_t) ret;
}
