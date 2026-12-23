#include <CLIPDRAW/api.h>

#include <common.h>
#include <errno.h>
#include <log.h>
#include <obj.h>
#include <kgfx.h>
#include <heap.h>
#include <dc.h>
#include <CLIPDRAW/clipdraw_internal.h>

struct dc {
    struct obj_header hdr;
    struct spinlock lock;
    struct graphics_driver* drv;
    struct brush* brush;
    struct pen* pen;
    struct region cliprgn;

    /*
     * How the coordinates that are drawn with become device coordinates (the ones that the clip region is in), see
     * clipdraw_internal.h. The translation is the one that is for subwindowing; it is added on after the scaling.
     */
    struct cd_mapping map;
};

export struct graphics_driver* CdGetOutputDriver(struct dc* dc) {
    return dc->drv;
}

static void CdSetIdentityMapping(struct cd_mapping* m) {
    m->wox = m->woy = m->vox = m->voy = 0;
    m->wex = m->wey = m->vex = m->vey = 1;
    m->tx = m->ty = 0;
}

void CdGetDcMapping(struct dc* dc, struct cd_mapping* m) {
    KeAcquireSpinlock(&dc->lock);
    *m = dc->map;
    KeReleaseSpinlock(&dc->lock);
}

/*
 * See CdMapCoordinate() for why these are limited: the mapping is done in 32 bits, which is only enough if the origins
 * are 16 bit coordinates and the extents are not much more than that.
 */
#define MAPPING_MAX_EXT 32767

static bool CdMappingOrgOkay(int v) {
    return v >= INT16_MIN && v <= INT16_MAX;
}

static bool CdMappingExtOkay(int v) {
    return v != 0 && v >= -MAPPING_MAX_EXT && v <= MAPPING_MAX_EXT;
}

export int CdSetWindowOrg(struct dc* dc, int x, int y) {
    if (!CdMappingOrgOkay(x) || !CdMappingOrgOkay(y)) {
        return EINVAL;
    }
    KeAcquireSpinlock(&dc->lock);
    dc->map.wox = x;
    dc->map.woy = y;
    KeReleaseSpinlock(&dc->lock);
    return 0;
}

export int CdSetViewportOrg(struct dc* dc, int x, int y) {
    if (!CdMappingOrgOkay(x) || !CdMappingOrgOkay(y)) {
        return EINVAL;
    }
    KeAcquireSpinlock(&dc->lock);
    dc->map.vox = x;
    dc->map.voy = y;
    KeReleaseSpinlock(&dc->lock);
    return 0;
}

export int CdSetWindowExt(struct dc* dc, int x, int y) {
    if (!CdMappingExtOkay(x) || !CdMappingExtOkay(y)) {
        return EINVAL;
    }
    KeAcquireSpinlock(&dc->lock);
    dc->map.wex = x;
    dc->map.wey = y;
    KeReleaseSpinlock(&dc->lock);
    return 0;
}

export int CdSetViewportExt(struct dc* dc, int x, int y) {
    if (!CdMappingExtOkay(x) || !CdMappingExtOkay(y)) {
        return EINVAL;
    }
    KeAcquireSpinlock(&dc->lock);
    dc->map.vex = x;
    dc->map.vey = y;
    KeReleaseSpinlock(&dc->lock);
    return 0;
}

export void CdGetWindowOrg(struct dc* dc, int* x, int* y) {
    struct cd_mapping m;
    CdGetDcMapping(dc, &m);
    *x = m.wox;
    *y = m.woy;
}

export void CdGetWindowExt(struct dc* dc, int* x, int* y) {
    struct cd_mapping m;
    CdGetDcMapping(dc, &m);
    *x = m.wex;
    *y = m.wey;
}

export void CdGetViewportOrg(struct dc* dc, int* x, int* y) {
    struct cd_mapping m;
    CdGetDcMapping(dc, &m);
    *x = m.vox;
    *y = m.voy;
}

export void CdGetViewportExt(struct dc* dc, int* x, int* y) {
    struct cd_mapping m;
    CdGetDcMapping(dc, &m);
    *x = m.vex;
    *y = m.vey;
}

export pageable void CdLogicalToDevice(struct dc* dc, int* x, int* y) {
    struct cd_mapping m;
    CdGetDcMapping(dc, &m);
    *x = CdMapCoordinate(*x, m.wox, m.wex, m.vox, m.vex, m.tx);
    *y = CdMapCoordinate(*y, m.woy, m.wey, m.voy, m.vey, m.ty);
}

/*
 * The mapping the other way, which is the same sum with the roles reversed (and the translation taken off first). It isn't
 * used for drawing, so it isn't as tight as CdMapCoordinate(). It also has to avoid a 64 bit divide, and the numerator can
 * be larger than the extent allows for a product, so the division is split: n * s / den = (n / den) * s + (n % den) * s / den.
 */
static int CdUnmapCoordinate(int d, int wo, int we, int vo, int ve, int t) {
    if (d < INT16_MIN) d = INT16_MIN;
    if (d > INT16_MAX) d = INT16_MAX;
    int n = d - t - vo;         /* within +-3 * 32768 */
    int s = we;
    int den = ve;
    if (den < 0) {
        den = -den;
        s = -s;
    }
    int q = n / den;
    int r = n % den;
    if (r < 0) {
        q--;
        r += den;
    }
    if (q > 65535 || q < -65535) {
        /* More than the 16 bits can hold whatever the origin, so no need to work it out. */
        return ((q < 0) == (s < 0)) ? INT16_MAX : INT16_MIN;
    }
    int rs = r * s;             /* below 32767 * 32767 */
    int frac = rs / den;
    if (rs % den < 0) {
        frac--;
    }
    int res = q * s + frac + wo;
    return res < INT16_MIN ? INT16_MIN : (res > INT16_MAX ? INT16_MAX : res);
}

export pageable void CdDeviceToLogical(struct dc* dc, int* x, int* y) {
    struct cd_mapping m;
    CdGetDcMapping(dc, &m);
    *x = CdUnmapCoordinate(*x, m.wox, m.wex, m.vox, m.vex, m.tx);
    *y = CdUnmapCoordinate(*y, m.woy, m.wey, m.voy, m.vey, m.ty);
}

export void CdSetTranslation(struct dc* dc, int x, int y) {
    /* Limited to 16 bits (as it always was, but by wrapping round); see CdMapCoordinate(). */
    x = x < INT16_MIN ? INT16_MIN : (x > INT16_MAX ? INT16_MAX : x);
    y = y < INT16_MIN ? INT16_MIN : (y > INT16_MAX ? INT16_MAX : y);
    KeAcquireSpinlock(&dc->lock);
    dc->map.tx = x;
    dc->map.ty = y;
    KeReleaseSpinlock(&dc->lock);
}

// Makes a COPY of the input region
export int CdSetClipRegion(struct dc* dc, struct region rgn) {
    KeAcquireSpinlock(&dc->lock);
    CdFreeRegion(dc->cliprgn);
    dc->cliprgn = CdCopyRegion(rgn);
    KeReleaseSpinlock(&dc->lock);
    return 0;
}

export int CdRestrictClipRegion(struct dc* dc, struct region rgn) {
    KeAcquireSpinlock(&dc->lock);
    CdIntersectRegionInPlace(&dc->cliprgn, rgn);
    KeReleaseSpinlock(&dc->lock);
    return 0;
}

export struct region CdGetCopyOfClipRegion(struct dc* dc) {
    KeAcquireSpinlock(&dc->lock);
    struct region retv = CdCopyRegion(dc->cliprgn);
    KeReleaseSpinlock(&dc->lock);
    return retv;
}

/*
 * `rgn` is in logical coordinates (the ones that the DC's mapping maps), and what is returned is it in device
 * coordinates, clipped to the DC. This is what everything that draws goes through. The clip region is read the way it
 * always was (without the lock; it is only changed by the thread that draws, or by whoever has stopped it).
 */
export struct region CdIntersectWithClipRegion(struct dc* dc, struct region rgn) {
    struct cd_mapping m;
    CdGetDcMapping(dc, &m);
    struct region device = CdMapRegionToDevice(&m, rgn);
    if (CdIsRegionBad(device)) {
        return device;
    }
    struct region retv = CdGetRegionCombination(REGION_COMBINE_INTERSECT, dc->cliprgn, device);
    CdFreeRegion(device);
    return retv;
}

/*
 * The rectangle x, y, w, h (logical) in device coordinates, as the rectangle from (*dx0, *dy0) to (*dx1, *dy1). False if it is empty.
 */
static bool CdMapRectToDevice(struct dc* dc, int x, int y, int w, int h, int* dx0, int* dy0, int* dx1, int* dy1) {
    if (w <= 0 || h <= 0) {
        return false;
    }
    struct cd_mapping m;
    CdGetDcMapping(dc, &m);

    /* (x + w is done wide, as w can be anything a caller gave; CdMapCoordinate() limits what it is given to 16 bits.) */
    int64_t x1 = (int64_t) x + w;
    int64_t y1 = (int64_t) y + h;
    int mx0 = CdMapCoordinate(x, m.wox, m.wex, m.vox, m.vex, m.tx);
    int mx1 = CdMapCoordinate(x1 > INT32_MAX ? INT32_MAX : (int) x1, m.wox, m.wex, m.vox, m.vex, m.tx);
    int my0 = CdMapCoordinate(y, m.woy, m.wey, m.voy, m.vey, m.ty);
    int my1 = CdMapCoordinate(y1 > INT32_MAX ? INT32_MAX : (int) y1, m.woy, m.wey, m.voy, m.vey, m.ty);
    if (mx1 < mx0) {
        int t = mx0; mx0 = mx1; mx1 = t;
    }
    if (my1 < my0) {
        int t = my0; my0 = my1; my1 = t;
    }
    if (mx0 == mx1 || my0 == my1) {
        return false;
    }
    *dx0 = mx0;
    *dy0 = my0;
    *dx1 = mx1;
    *dy1 = my1;
    return true;
}

export struct region CdIntersectRectWithClipRegion(struct dc* dc, int x, int y, int w, int h) {
    int mx0, my0, mx1, my1;
    if (!CdMapRectToDevice(dc, x, y, w, h, &mx0, &my0, &mx1, &my1)) {
        return CdEmptyRegion();
    }

    struct region device = CdCreateRectRegion(mx0, my0, mx1 - mx0, my1 - my0);
    if (CdIsRegionBad(device)) {
        return device;
    }
    struct region retv = CdGetRegionCombination(REGION_COMBINE_INTERSECT, dc->cliprgn, device);
    CdFreeRegion(device);
    return retv;
}

export int CdIterateClipInRect(struct dc* dc, int x, int y, int w, int h,
    int (*callback)(struct rect r, void* context, int rv, bool* cancel), void* context) {

    if (CdIsRegionBad(dc->cliprgn)) {
        return ENOMEM;
    }
    int mx0, my0, mx1, my1;
    if (!CdMapRectToDevice(dc, x, y, w, h, &mx0, &my0, &mx1, &my1)) {
        return 0;
    }
    return CdIterateRegionInRect(dc->cliprgn, mx0, my0, mx1, my1, callback, context, 0);
}

export int CdIterateClipInDeviceRect(struct dc* dc, int x, int y, int w, int h,
    int (*callback)(struct rect r, void* context, int rv, bool* cancel), void* context) {

    if (CdIsRegionBad(dc->cliprgn)) {
        return ENOMEM;
    }
    if (w <= 0 || h <= 0) {
        return 0;
    }
    return CdIterateRegionInRect(dc->cliprgn, x, y, x + w, y + h, callback, context, 0);
}

/* For a region that is already in device coordinates (what is drawn at a size that is not scaled). */
export struct region CdIntersectDeviceRegionWithClip(struct dc* dc, struct region rgn) {
    return CdGetRegionCombination(REGION_COMBINE_INTERSECT, dc->cliprgn, rgn);
}

export int CdSetGraphicsObject(struct dc* dc, void* obj) {
    KeAcquireSpinlock(&dc->lock);
    switch (KeGetObjectType(obj)) {
    case OBJ_BRUSH:
        KeRefObject(obj);
        KeDerefObject(dc->brush);
        dc->brush = obj;
        KeReleaseSpinlock(&dc->lock);
        return 0;
    case OBJ_PEN:
        KeRefObject(obj);
        KeDerefObject(dc->pen);
        dc->pen = obj;
        KeReleaseSpinlock(&dc->lock);
        return 0;
    default:
        KeReleaseSpinlock(&dc->lock);
        return EINVAL;
    }
}

export void* CdGetGraphicsObject(struct dc* dc, int type) {
    void* retv = NULL;
    KeAcquireSpinlock(&dc->lock);
    switch (type) {
    case OBJ_BRUSH:
        retv = dc->brush;
        break;
    case OBJ_PEN:
        retv = dc->pen;
        break;
    default:
        KeReleaseSpinlock(&dc->lock);
        return NULL;
    }
    KeRefObject(retv);
    KeReleaseSpinlock(&dc->lock);
    return retv;
}

indirect void CdCleanupDc(void* _dc) {
    struct dc* dc = _dc;
    if (dc == NULL) {
        return;
    }
    KeDerefObject(dc->brush);
    KeDerefObject(dc->pen);
    CdFreeRegion(dc->cliprgn);
    FreeHeap(dc);
}

pageable void CdInitDcSubsystem(void) {
    KeRegisterObjectType(OBJ_DC, CdCleanupDc);
}

export pageable struct dc* CdCreateDc(void) {
    struct dc* dc = AllocHeap(sizeof(struct dc));
    if (dc == NULL) {
        return NULL;
    }
    KeInitObject(dc, OBJ_DC);
    KeInitSpinlock(&dc->lock);
    dc->drv = KeGetKernelGraphicsDriver();    
    dc->brush = CdGetStockBrush(STOCK_BRUSH_SYSTEM);
    dc->pen = CdGetStockPen(STOCK_PEN_BLACK_1);
    // CdGetStockBrush doesn't add a ref, but on brush/pen change we deref,
    // so we need to ref here
    KeRefObject(dc->brush);
    KeRefObject(dc->pen);
    dc->cliprgn = CdEverythingRegion();
    if (CdIsRegionBad(dc->cliprgn)) {
        /* No memory for the clip region. Give back the references taken above. */
        KeDerefObject(dc->brush);
        KeDerefObject(dc->pen);
        FreeHeap(dc);
        return NULL;
    }
    CdSetIdentityMapping(&dc->map);
    CdAddGraphicsFallbacksWhereNeeded(dc->drv);
    return dc;
}

export void CdResetDC(struct dc* dc) {
    KeAcquireSpinlock(&dc->lock);
    
    CdFreeRegion(dc->cliprgn);
    dc->cliprgn = CdEverythingRegion();
    CdSetIdentityMapping(&dc->map);

    dc->drv = KeGetKernelGraphicsDriver();
    CdAddGraphicsFallbacksWhereNeeded(dc->drv);

    KeDerefObject(dc->brush);
    KeDerefObject(dc->pen);
    dc->brush = CdGetStockBrush(STOCK_BRUSH_SYSTEM);
    dc->pen = CdGetStockPen(STOCK_PEN_BLACK_1);
    KeRefObject(dc->brush);
    KeRefObject(dc->pen);

    KeReleaseSpinlock(&dc->lock);
}