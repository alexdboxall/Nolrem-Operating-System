#include <common.h>
#include <obj.h>
#include <string.h>
#include <syscall.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

#define OP_RESTRICT     0
#define OP_GET          1

/*
 * The DC's clip region is what keeps drawing inside the window that the DC is for, so a program is only allowed to
 * make it smaller: there is no call to replace it, as that could make it larger. (It can't be made larger again once
 * restricted, either, so a program that wants to draw in parts should get a new DC for each, or draw with regions.)
 *
 *      RESTRICT    `a` is a region handle, in the DC's logical coordinates (what the painting calls use). The clip
 *                  region becomes what it overlaps. Returns 0 or an errno.
 *      GET         Returns a handle to a copy of the clip region, in device coordinates (those of the window), or
 *                  0 with the last error set.
 */
indirect pageable size_t SysDcClipRegion(size_t dc_handle, size_t op, size_t a, size_t) {
    if (op != OP_RESTRICT && op != OP_GET) {
        KeSetLastUserError(EINVAL);
        return op == OP_GET ? 0 : EINVAL;
    }
    if (KeIsOutOfMemory()) {
        KeSetLastUserError(ENOMEM);
        return op == OP_GET ? 0 : ENOMEM;
    }
    struct dc* dc = KeValidateUserObjectAndAtomicallyRef((void*) dc_handle, OBJ_DC);
    if (dc == NULL) {
        KeSetLastUserError(EINVAL);
        return op == OP_GET ? 0 : EINVAL;
    }

    size_t retv = 0;
    if (op == OP_GET) {
        struct region copy = CdGetCopyOfClipRegion(dc);
        if (CdIsRegionBad(copy)) {
            KeSetLastUserError(ENOMEM);
        } else {
            retv = (size_t) CdRegionToUserHandle(copy);
            if (retv == 0) {
                KeSetLastUserError(ENOMEM);
            }
        }
    } else {
        struct uregion* urgn = KeValidateUserObjectAndAtomicallyRef((void*) a, OBJ_REGION);
        if (urgn == NULL) {
            retv = EINVAL;
        } else {
            struct cd_mapping m;
            CdGetDcMapping(dc, &m);
            struct region device = CdMapRegionToDevice(&m, CdUserRegionToRegion(urgn));
            if (CdIsRegionBad(device)) {
                retv = ENOMEM;
            } else {
                retv = CdRestrictClipRegion(dc, device);
                CdFreeRegion(device);
            }
            KeDerefObject(urgn);
        }
        if (retv != 0) {
            KeSetLastUserError((int) retv);
        }
    }
    KeDerefObject(dc);
    return retv;
}

export pageableuserexec int RestrictDcClipRegion(dc_t dc, region_t rgn) {
    return (int) SystemCall4(SYS_DcClipRegion, (size_t) dc, OP_RESTRICT, (size_t) rgn);
}

export pageableuserexec region_t GetDcClipRegion(dc_t dc) {
    return (region_t) SystemCall3(SYS_DcClipRegion, (size_t) dc, OP_GET);
}
