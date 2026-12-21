#include <common.h>
#include <obj.h>
#include <string.h>
#include <transfer.h>
#include <syscall.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>
#include <limits.h>

struct polypoly {
    int* x;
    int* y;
    int* counts;
};

#define MAX_POLYGONS    50
#define MAX_POINTS      CD_MAX_POLYGON_POINTS

indirect pageable size_t SysCreatePolyPolygonRegion(size_t ppp, size_t, size_t polygons, size_t mode) {
    if (KeIsOutOfMemory()) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }
    if (polygons < 1 || polygons > MAX_POLYGONS) {
        KeSetLastUserError(EINVAL);
        return 0;
    }
    if (mode != POLYGON_ALTERNATE && mode != POLYGON_WINDING) {
        KeSetLastUserError(EINVAL);
        return 0;
    }

    struct polypoly pp;
    struct transfer tr = KeCreateTransferReadingFromUser((const void*) ppp, sizeof(struct polypoly), 0);
    
    int res = KePerformTransfer(&pp, &tr, sizeof(struct polypoly));
    if (res != 0) {
        KeSetLastUserError(res);
        return 0;      /* this returns a handle, so an error code is not a valid return value */
    }

    if (polygons > SIZE_MAX / sizeof(int)) {
        KeSetLastUserError(EINVAL);
        return 0;
    }

    int* cc = AllocHeap(sizeof(int) * polygons);
    if (!cc) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }

    tr = KeCreateTransferReadingFromUser((const void*) pp.counts, sizeof(int) * polygons, 0);
    res = KePerformTransfer(cc, &tr, sizeof(int) * polygons);
    if (res != 0) {
        FreeHeap(cc);
        KeSetLastUserError(res);
        return 0;
    }

    int calculated_sum = 0;
    for (size_t i = 0; i < polygons; ++i) {
        /* A negative count would shrink the total below what the other polygons really use. */
        if (cc[i] < 0 || calculated_sum > MAX_POINTS - cc[i]) {
            KeSetLastUserError(EINVAL);
            FreeHeap(cc);
            return 0;
        }
        calculated_sum += cc[i];
    }
    if (calculated_sum == 0 || calculated_sum > MAX_POINTS) {
        FreeHeap(cc);
        KeSetLastUserError(EINVAL);
        return 0;
    }

    int* xx = AllocHeap(sizeof(int) * calculated_sum);
    int* yy = AllocHeap(sizeof(int) * calculated_sum);
    if (!xx || !yy) {
        if (xx) FreeHeap(xx);
        if (yy) FreeHeap(yy);
        FreeHeap(cc);
        KeSetLastUserError(ENOMEM);
        return 0;
    }

    tr = KeCreateTransferReadingFromUser((const void*) pp.x, sizeof(int) * calculated_sum, 0);
    if (KePerformTransfer(xx, &tr, sizeof(int) * calculated_sum) != 0) {
        goto cleanup;
    }

    tr = KeCreateTransferReadingFromUser((const void*) pp.y, sizeof(int) * calculated_sum, 0);
    if (KePerformTransfer(yy, &tr, sizeof(int) * calculated_sum) != 0) {
        goto cleanup;
    }

    /* Regions only hold 16-bit coordinates (the same check SysPaintPolygon makes). */
    int y_min = INT16_MAX;
    int y_max = INT16_MIN;
    for (int i = 0; i < calculated_sum; ++i) {
        if (xx[i] < INT16_MIN || xx[i] > INT16_MAX || yy[i] < INT16_MIN || yy[i] > INT16_MAX) {
            goto cleanup;
        }
        if (yy[i] < y_min) y_min = yy[i];
        if (yy[i] > y_max) y_max = yy[i];
    }
    if (!CdIsPolygonWorkInRange(y_min, y_max, calculated_sum)) {
        goto cleanup;
    }

    struct region rgn = CdCreatePolyPolygonRegion(xx, yy, cc, polygons, mode);

    FreeHeap(xx);
    FreeHeap(yy);
    FreeHeap(cc);
    return (size_t) CdRegionToUserHandle(rgn);

cleanup:
    FreeHeap(xx);
    FreeHeap(yy);
    FreeHeap(cc);
    KeSetLastUserError(EINVAL);
    return 0;
}


export pageableuserexec region_t CreatePolyPolygonRegion(int* x, int* y, int* counts, int polygons, int mode) {
    struct polypoly pp;
    pp.x = x;
    pp.y = y;
    pp.counts = counts;
    size_t ret = SystemCall(SYS_CreatePolyPolygonRegion, (size_t) &pp, 0, polygons, mode);
    return (region_t) ret;
}

export pageableuserexec region_t CreatePolygonRegion(int* px, int* py, int points, int mode) {
    int count = points;
    return CreatePolyPolygonRegion(px, py, &count, 1, mode);
}
