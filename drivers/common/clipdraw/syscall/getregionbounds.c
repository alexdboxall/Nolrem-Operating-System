#include <common.h>
#include <obj.h>
#include <string.h>
#include <transfer.h>
#include <syscall.h>
#include <usersys.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

indirect pageable size_t SysGetRegionBounds(size_t rect_ptr, size_t rgn, size_t, size_t) {
    if (KeIsOutOfMemory()) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }
    struct uregion* ua = KeValidateUserObjectAndAtomicallyRef((void*) rgn, OBJ_REGION);
    if (ua == NULL) {
        KeSetLastUserError(EINVAL);
        return 0;
    }
    struct rect rect = CdGetRegionBounds(ua->rgn);
    KeDerefObject(ua);

    struct transfer tr = KeCreateTransferWritingToUser((void*) rect_ptr, sizeof(struct rect), 0);
    return KePerformTransfer(&rect, &tr, sizeof(struct rect));
}

export pageableuserexec struct rect GetRegionBounds(region_t rgn) {
    struct rect r;
    size_t res = SystemCall3(SYS_GetRegionBounds, (size_t) &r, (size_t) rgn);
    if (res == 0) {
        return r;
    } else {
        struct rect r2 = {0};
        SetLastError((int) res);
        return r2; 
    }
}
