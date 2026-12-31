#include <common.h>
#include <obj.h>
#include <string.h>
#include <transfer.h>
#include <syscall.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

#define OP_SET_WINDOW_ORG       0
#define OP_SET_WINDOW_EXT       1
#define OP_SET_VIEWPORT_ORG     2
#define OP_SET_VIEWPORT_EXT     3
#define OP_GET_WINDOW_ORG       4
#define OP_GET_WINDOW_EXT       5
#define OP_GET_VIEWPORT_ORG     6
#define OP_GET_VIEWPORT_EXT     7
#define OP_LOGICAL_TO_DEVICE    8
#define OP_DEVICE_TO_LOGICAL    9

static int CdSysWritePoint(size_t user_ptr, int x, int y) {
    /* Everything that can be here fits (origins are 16 bit, extents are limited to 32767), but the points are clamped anyway. */
    struct point pt = {
        .x = (int16_t) (x < INT16_MIN ? INT16_MIN : (x > INT16_MAX ? INT16_MAX : x)),
        .y = (int16_t) (y < INT16_MIN ? INT16_MIN : (y > INT16_MAX ? INT16_MAX : y)),
    };
    struct transfer tr = KeCreateTransferWritingToUser((void*) user_ptr, sizeof(struct point), 0);
    return KePerformTransfer(&pt, &tr, sizeof(struct point));
}

static int CdSysReadPoint(size_t user_ptr, int* x, int* y) {
    struct point pt;
    struct transfer tr = KeCreateTransferReadingFromUser((const void*) user_ptr, sizeof(struct point), 0);
    int res = KePerformTransfer(&pt, &tr, sizeof(struct point));
    if (res == 0) {
        *x = pt.x;
        *y = pt.y;
    }
    return res;
}

/*
 * One call for all of the DC's coordinate mapping, with `op` choosing what to do:
 *
 *      SET_*   `a` and `b` are x and y. EINVAL if they are out of range (see CdSetWindowOrg() and friends).
 *      GET_*   `a` is a pointer to a struct point to write the answer to.
 *      LOGICAL_TO_DEVICE, DEVICE_TO_LOGICAL
 *              `a` is a pointer to a struct point, which is read, converted, and written back over itself.
 *
 * Returns 0 or an errno (also set as the last error).
 */
indirect pageable size_t SysDcMapping(size_t dc_handle, size_t op, size_t a, size_t b) {
    if (op > OP_DEVICE_TO_LOGICAL) {
        KeSetLastUserError(EINVAL);
        return EINVAL;
    }
    struct dc* dc = KeValidateUserObjectAndAtomicallyRef((void*) dc_handle, OBJ_DC);
    if (dc == NULL) {
        KeSetLastUserError(EINVAL);
        return EINVAL;
    }

    int res = 0;
    int x = 0;
    int y = 0;
    switch (op) {
    case OP_SET_WINDOW_ORG:
        res = CdSetWindowOrg(dc, (int) a, (int) b);
        break;
    case OP_SET_WINDOW_EXT:
        res = CdSetWindowExt(dc, (int) a, (int) b);
        break;
    case OP_SET_VIEWPORT_ORG:
        res = CdSetViewportOrg(dc, (int) a, (int) b);
        break;
    case OP_SET_VIEWPORT_EXT:
        res = CdSetViewportExt(dc, (int) a, (int) b);
        break;
    case OP_GET_WINDOW_ORG:
        CdGetWindowOrg(dc, &x, &y);
        res = CdSysWritePoint(a, x, y);
        break;
    case OP_GET_WINDOW_EXT:
        CdGetWindowExt(dc, &x, &y);
        res = CdSysWritePoint(a, x, y);
        break;
    case OP_GET_VIEWPORT_ORG:
        CdGetViewportOrg(dc, &x, &y);
        res = CdSysWritePoint(a, x, y);
        break;
    case OP_GET_VIEWPORT_EXT:
        CdGetViewportExt(dc, &x, &y);
        res = CdSysWritePoint(a, x, y);
        break;
    case OP_LOGICAL_TO_DEVICE:
    case OP_DEVICE_TO_LOGICAL:
        res = CdSysReadPoint(a, &x, &y);
        if (res == 0) {
            if (op == OP_LOGICAL_TO_DEVICE) {
                CdLogicalToDevice(dc, &x, &y);
            } else {
                CdDeviceToLogical(dc, &x, &y);
            }
            res = CdSysWritePoint(a, x, y);
        }
        break;
    }

    KeDerefObject(dc);
    if (res != 0) {
        KeSetLastUserError(res);
    }
    return res;
}

static int CdUserSetMapping(dc_t dc, int op, int x, int y) {
    return (int) SystemCall(SYS_DcMapping, (size_t) dc, (size_t) op, (size_t) x, (size_t) y);
}

static int CdUserGetMapping(dc_t dc, int op, struct point* out) {
    return (int) SystemCall(SYS_DcMapping, (size_t) dc, (size_t) op, (size_t) out, 0);
}

export pageableuserexec int SetWindowOrigin(dc_t dc, int x, int y) {
    return CdUserSetMapping(dc, OP_SET_WINDOW_ORG, x, y);
}

export pageableuserexec int SetWindowExtent(dc_t dc, int x, int y) {
    return CdUserSetMapping(dc, OP_SET_WINDOW_EXT, x, y);
}

export pageableuserexec int SetViewportOrigin(dc_t dc, int x, int y) {
    return CdUserSetMapping(dc, OP_SET_VIEWPORT_ORG, x, y);
}

export pageableuserexec int SetViewportExtent(dc_t dc, int x, int y) {
    return CdUserSetMapping(dc, OP_SET_VIEWPORT_EXT, x, y);
}

export pageableuserexec int GetWindowOrigin(dc_t dc, struct point* out) {
    return CdUserGetMapping(dc, OP_GET_WINDOW_ORG, out);
}

export pageableuserexec int GetWindowExtent(dc_t dc, struct point* out) {
    return CdUserGetMapping(dc, OP_GET_WINDOW_EXT, out);
}

export pageableuserexec int GetViewportOrigin(dc_t dc, struct point* out) {
    return CdUserGetMapping(dc, OP_GET_VIEWPORT_ORG, out);
}

export pageableuserexec int GetViewportExtent(dc_t dc, struct point* out) {
    return CdUserGetMapping(dc, OP_GET_VIEWPORT_EXT, out);
}

export pageableuserexec int LogicalToDevicePoint(dc_t dc, struct point* pt) {
    return CdUserGetMapping(dc, OP_LOGICAL_TO_DEVICE, pt);
}

export pageableuserexec int DeviceToLogicalPoint(dc_t dc, struct point* pt) {
    return CdUserGetMapping(dc, OP_DEVICE_TO_LOGICAL, pt);
}
