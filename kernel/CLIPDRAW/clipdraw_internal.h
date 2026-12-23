#pragma once

#include "api.h"
#include <obj.h>

/* INTERNAL ONLY */

struct path {
    int num_points_total;       // includes both x,y, and array points

    // the most recently added point
    int x;
    int y;

    // all earlier points (does *NOT* include the one stored in the x,y vars)
    void* data;

    // polygon point counts
    void* count_data;  // completed polygon counts only
    int polygons;      // includes the one currently being worked on
    int count_total_so_far;     // of the ones in the count_data array

    int scale_x_16_16;
    int scale_y_16_16;
    int trans_x;
    int trans_y;
};

struct graphics_driver;
void CdAddGraphicsFallbacksWhereNeeded(struct graphics_driver* drv);

/*
 * The mapping of a DC (as in the Windows GDI): a point in the logical coordinates that everything is drawn in goes to
 *
 *      device = floor((logical - window_org) * viewport_ext / window_ext) + viewport_org + translation
 *
 * on each axis, where the two extents give the scale (a negative one, or a negative ratio of them, flips that axis; neither
 * can be 0), and the translation is the DC's offset (see CdSetTranslation(), which windows use to place their contents on
 * the screen) which is in device coordinates and unaffected by the scale. The default is that nothing maps (an extent of
 * 1 for each of the four, and an origin of 0 for each). The clip region is in device coordinates.
 *
 * It is the coordinates of the pixel's edges that are mapped, not of the pixels themselves, so a rectangle (or
 * anything built from them: all regions are) maps to the rectangle between the mapped edges, with the edges in the
 * order that makes sense for the flip. Two rectangles that touch map to two that touch, with no gap or overlap, for any
 * scale, which is what keeps a region drawn in pieces from showing seams.
 *
 * Only what is drawn from regions and rectangles (fills, inversion, anything with an ellipse or polygon) is mapped
 * and scaled. Bitmaps and text are put at the mapped origin, and are drawn at their own size.
 */
int CdSetWindowOrg(struct dc* dc, int x, int y);
int CdSetWindowExt(struct dc* dc, int x, int y);     /* EINVAL if either is 0 */
int CdSetViewportOrg(struct dc* dc, int x, int y);
int CdSetViewportExt(struct dc* dc, int x, int y);   /* EINVAL if either is 0 */
void CdGetWindowOrg(struct dc* dc, int* x, int* y);
void CdGetWindowExt(struct dc* dc, int* x, int* y);
void CdGetViewportOrg(struct dc* dc, int* x, int* y);
void CdGetViewportExt(struct dc* dc, int* x, int* y);

/* Of a point, or for the edges of a rectangle (see above). Results that don't fit in the 16 bits that regions have are limited to them. */
void CdLogicalToDevice(struct dc* dc, int* x, int* y);
/* The inverse, to within the scale: the logical point that is at a device point, for a scale that is not 1 it is one of those that map to it. */
void CdDeviceToLogical(struct dc* dc, int* x, int* y);

/*
 * A copy of the above, so that a drawing operation can work with one consistent mapping without holding the DC's lock
 * (the lock is a spinlock, and mapping a large region isn't something to do with it held).
 */
struct cd_mapping {
    int wox, woy, wex, wey;     /* window (logical) origin, extent */
    int vox, voy, vex, vey;     /* viewport (device) origin, extent */
    int tx, ty;                 /* translation */
};
void CdGetDcMapping(struct dc* dc, struct cd_mapping* m);

/*
 * The mapping of one coordinate, as in the formula above (`t` is the translation). It floors, and saturates to 16 bits.
 * It is all in 32 bit arithmetic (a 64 bit divide is a library call, and this is called for every edge that is drawn), which
 * is why the setters limit what they accept: the origins and translation have to fit in 16 bits, and the extents be
 * within +-32767, so that (c - wo) * ve is below 2^31. (Coordinates that are out of the range of 16 bits are limited to it first.)
 */
static inline int CdMapCoordinate(int c, int wo, int we, int vo, int ve, int t) {
    if (c < INT16_MIN) c = INT16_MIN;
    if (c > INT16_MAX) c = INT16_MAX;
    int num = (c - wo) * ve;
    int q;
    if (we == 1) {
        q = num;
    } else if (we == -1) {
        q = -num;
    } else {
        int den = we;
        if (den < 0) {
            num = -num;
            den = -den;
        }
        q = num / den;          /* (the one divide gives the remainder too) */
        if (num % den < 0) {
            q--;
        }
    }
    q += vo + t;
    return q < INT16_MIN ? INT16_MIN : (q > INT16_MAX ? INT16_MAX : q);
}

/* `rgn` is in logical coordinates: what it is in device coordinates, as a new region (which is bad if there is no memory). */
struct region CdMapRegionToDevice(const struct cd_mapping* m, struct region rgn);
/*
 * The same thing, done the slow way that is obviously right: every rectangle on its own, put together with unions
 * (so the result is sorted and merged by the same code as any other region). It is for checking the fast ways against.
 */
struct region CdMapRegionToDeviceReference(const struct cd_mapping* m, struct region rgn);
/* The same as CdIntersectWithClipRegion() for the rectangle x, y, w, h: it is what most things that are drawn are, so it
 * maps the four numbers and makes the device rectangle, and doesn't do anything to a region. */
struct region CdIntersectRectWithClipRegion(struct dc* dc, int x, int y, int w, int h);
/* For what has already been mapped (a device region): `rgn` clipped to the DC, as a new region. */
struct region CdIntersectDeviceRegionWithClip(struct dc* dc, struct region rgn);

/*
 * What CdIntersectRectWithClipRegion() and CdIntersectDeviceRegionWithClip() are for, without making the region that they
 * make: `callback` is called with each of the rectangles that the clip region has in the rectangle (logical, or device
 * coordinates), from the top down, left to right. This is what filling a rectangle is, and nothing needs to be allocated.
 * The rectangles are not merged the way an intersection would be (two bands of the clip that have the same spans in the
 * rectangle are two calls here), which makes no difference to anything that is drawn. Returns ENOMEM if the clip is bad.
 */
int CdIterateClipInRect(struct dc* dc, int x, int y, int w, int h,
    int (*callback)(struct rect r, void* context, int rv, bool* cancel), void* context);
int CdIterateClipInDeviceRect(struct dc* dc, int x, int y, int w, int h,
    int (*callback)(struct rect r, void* context, int rv, bool* cancel), void* context);
/* `rgn`, in the rectangle x0, y0 to x1, y1 (not including its right and bottom edges). The rectangle can be of any size. */
int CdIterateRegionInRect(struct region rgn, int x0, int y0, int x1, int y1,
    int (*callback)(struct rect r, void* context, int rv, bool* cancel), void* context, int init_rv);

struct region_iteration_context;

int CdIterateRegionCoroutine(
    struct region rgn,
    int retv,
    void* context,
    struct region_iteration_context* ctxt,
    bool (*band_callback)(int y0, int y1, int* retv, void* context),                        /* return TRUE to stop early */
    bool (*rect_callback)(int y0, int y1, int x0, int x1, int* retv, void* context)         /* as above */
);

int CdIterateRegion(
    struct region rgn, 
    int (*rect_callback)(struct rect r, void* context, int rv, bool* cancel), 
    void* context,
    int init_rv
);

struct graphics_driver* CdGetOutputDriver(struct dc*);

void CdInitBrushSubsystem(void);
void CdInitUserRegionSubsystem(void);
void CdInitPenSubsystem(void);
void CdInitDcSubsystem(void);
void CdInitMouseSubsystem(void);
void CdInitSyscalls(void);
void CdInitTypefaceSubsystem(void);

void CdPurgeScaledGlyphCacheIfNeeded(void);

void CdRemoveMouse();
void CdDrawMouse(int x, int y);
void CdStartVideoUpdate(int x1, int y1, int x2, int y2); 
void CdEndVideoUpdate(int x1, int y1, int x2, int y2);

struct uregion {
    struct obj_header hdr;
    struct region rgn;
};


struct uregion* CdRegionToUserRegion(struct region rgn);
struct user_obj_ref* CdRegionToUserHandle(struct region rgn);
struct region CdUserRegionToRegion(struct uregion* urgn);

colour_t CdGetTitlebarColour(void);

void CdSetTranslation(struct dc* dc, int x, int y);

struct region CdBadRegion(void);
bool CdIsRegionBad(struct region rgn);

/* Set in `flags` of the paint syscalls: ignore `brush` and paint with whichever
 * brush is currently selected into the DC. */
#define PAINT_USE_DC_BRUSH  1

/* Passed by pointer to the paint/invert syscalls that take more parameters than
 * will fit in registers. The user-side wrappers and the kernel side share it. */
struct user_shape_args {
    int x;
    int y;
    int w;
    int h;
    int radius;             /* PaintRoundedRect only */
    brush_t brush;          /* ignored with PAINT_USE_DC_BRUSH, and by the invert calls */
    int flags;
};

/* Regions only hold 16-bit coordinates, so shapes must fit in that range. This
 * is also the extent of CdEverythingRegion(). */
static inline bool CdIsShapeInRange(int x, int y, int w, int h) {
    /*
     * Compared as 'w <= INT16_MAX - x' rather than 'x + w <= INT16_MAX': w comes straight from the user, and x + w
     * overflows (so is free to come out negative) when w is near INT_MAX. x is in range first, so the subtraction
     * can't overflow.
     */
    return x >= INT16_MIN && x <= INT16_MAX
        && y >= INT16_MIN && y <= INT16_MAX
        && w >= 0 && h >= 0
        && w <= INT16_MAX - x && h <= INT16_MAX - y;
}

/*
 * Limits on the polygon syscalls, which are the only ones whose cost depends on more than a size in 16-bit space.
 *
 * Points: a scanline of a region holds at most 0x3FFF spans (the width of the field in the encoding), and every
 * span needs two edge crossings, so up to 0x7FFE points is the most that can never exceed that.
 *
 * Work: the rasteriser tests every edge against every scanline, so the cost is (points * height of the polygon).
 * 
 * We then divide the upper limit of ~32,000 (and 1<<25) by 4, just because otherwise it's very high!
 */
#define CD_MAX_POLYGON_POINTS   4000
#define CD_MAX_POLYGON_WORK     (1u << 23)

static inline bool CdIsPolygonWorkInRange(int y_min, int y_max, int points) {
    /* y_min and y_max have been checked to be within 16 bits, so the subtraction can't overflow. */
    return y_max <= y_min || (uint64_t) (y_max - y_min) * (uint64_t) points <= CD_MAX_POLYGON_WORK;
}

/* Helpers for the paint syscalls (syscall/paintcommon.c). All return 0 or an errno. */
int CdReadShapeArgs(size_t user_ptr, struct user_shape_args* out);
int CdAcquirePaintObjects(void* dc_handle, brush_t brush_handle, int flags, 
    struct dc** dc_out, struct brush** brush_out);
void CdReleasePaintObjects(struct dc* dc, struct brush* brush);

/* GCC can actually optimise some of the getter/setter functions if the 
 * same values are placed in the same spot. lol.
 */
struct brush {
    struct obj_header hdr;
    struct spinlock lock;
    uint8_t origin_x;
    uint8_t origin_y;
    uint8_t pattern_type;
    uint8_t pattern[8];
    colour_t primary;
    colour_t secondary;
};

struct pen {
    struct obj_header hdr;
    struct spinlock lock;
    uint8_t origin_x;
    uint8_t origin_y;
    uint8_t pattern_type;
    uint8_t pattern[8];
    colour_t col;
    uint8_t pat_width;
    uint8_t pat_height;
    bool is_custom;
    int thickness;
};



int CdActualPaintRectWithBrush(struct dc* dc, int x, int y, int x2, int y2, 
    struct brush* brush);
int CdActualInvertRect(struct dc* dc, int x, int y, int x2, int y2, bool half);
int CdActualDrawGlyph(struct dc* dc, int x, int y, struct rect bound, colour_t col, 
    int glyph_w_px, int glyph_h, uint8_t* glyph_col_maj_order);
int CdActualBitmapBlit(struct dc* dc, struct compat_bitmap* bitmap, struct rect src, struct point dest);

void CdResetDC(struct dc* dc);

/* INTERNAL, BUT HAS USER-WRAPPER*/
struct dc* CdCreateDc(void);

int CdSetGraphicsObject(struct dc* dc, void* obj);
void* CdGetGraphicsObject(struct dc* dc, int type);

int CdPaintRegionWithBrush(struct dc* dc, struct region rgn, struct brush* brush);
int CdPaintRegion(struct dc* dc, struct region rgn);
int CdPaintRectWithBrush(struct dc* dc, int x, int y, int width, int height, 
    struct brush* brush);
int CdPaintRect(struct dc* dc, int x, int y, int width, int height);
int CdInvertRect(struct dc* dc, int x, int y, int width, int height);
int CdInvertRegion(struct dc* dc, struct region rgn);

struct region CdEmptyRegion(void);
struct region CdCopyRegion(struct region rgn);
void CdFreeRegion(struct region rgn);
int CdTranslateRegion(struct region* rgn, int offx, int offy);
struct region CdCreateRectRegion(int x, int y, int width, int height);
struct region CdEverythingRegion(void);
struct region CdGetRegionCombination(int mode, struct region a, struct region b);
bool CdIsRegionEmpty(struct region rgn);

static inline struct region CdCreateRectRegionIndirect(struct rect r) {
    return CdCreateRectRegion(
        r.x, r.y, r.w, r.h
    );
}

bool CdIsRegionSingleRect(struct region rgn);

struct rect CdGetRegionBounds(struct region rgn);

/* Text. The flags (TEXTLINEOUT_*) are in font/font_structures.h. */
int CdGetTextLineBounds(struct font* fn, const char* str, struct point pt, int max_width, 
    struct rect* bounds_out, int flags, int* chars_drawn, int interchar_spacing_addon);
int CdDrawTextLine(struct dc* dc, struct font* fn, const char* str, struct point pt, int max_width, 
    struct region clip, colour_t text_colour, int flags, int* chars_drawn, int interchar_spacing_addon);
struct glyph_data CdGetGlyphUnderlyingData(struct font* fn, uint32_t c);
int CdCopyOutGlyphRows(struct font* fn, const struct glyph_data* data, int strip, int first_row, 
    int num_rows, uint8_t* out);

struct brush* CdCreatePatternedBrush(colour_t primary, colour_t secondary, int pattern);
struct brush* CdCreateSolidBrush(colour_t argb);
struct brush* CdCreateCustomBrush(colour_t primary, colour_t secondary, uint8_t* pattern);
int CdSetBrushPattern(struct brush* br, int pattern);
int CdGetBrushPattern(struct brush* br);

int CdSetBrushColour(struct brush* br, colour_t argb);
colour_t CdGetBrushColour(struct brush* br);

int CdSetBrushSecondaryColour(struct brush* br, colour_t argb);
colour_t CdGetBrushSecondaryColour(struct brush* br);

struct brush* CdGetStockBrush(int type);
bool CdIsStockBrush(struct brush* br);
/* The handles to the stock brushes: permanent, and the same one every time. */
struct user_obj_ref* CdGetStockBrushHandle(int type);
struct user_obj_ref* CdFindStockBrushHandle(struct brush* br);     /* NULL if `br` isn't a stock brush */

int CdSetBrushOrigin(struct brush* br, int x, int y);
struct point CdGetBrushOrigin(struct brush* br);

struct brush* CdCopyBrush(struct brush* br);

int CdPaintGradientRectHz(struct dc* dc, int x, int y, int width, int height, colour_t c1, colour_t c2);

int CdSetClipRegion(struct dc* dc, struct region rgn);
int CdRestrictClipRegion(struct dc* dc, struct region rgn);
struct region CdGetCopyOfClipRegion(struct dc* dc);
struct region CdIntersectWithClipRegion(struct dc* dc, struct region rgn);

#define CdIntersectRegion(a, b)   CdGetRegionCombination(REGION_COMBINE_INTERSECT, a, b)
#define CdUnionRegion(a, b)       CdGetRegionCombination(REGION_COMBINE_UNION, a, b)
#define CdSubtractRegion(a, b)    CdGetRegionCombination(REGION_COMBINE_DIFFERENCE, a, b)
#define CdXorRegion(a, b)         CdGetRegionCombination(REGION_COMBINE_XOR, a, b)

#define CdIntersectRegionInPlace(a, b)   CdGetRegionCombinationInPlace(REGION_COMBINE_INTERSECT, a, b)
#define CdUnionRegionInPlace(a, b)       CdGetRegionCombinationInPlace(REGION_COMBINE_UNION, a, b)
#define CdSubtractRegionInPlace(a, b)    CdGetRegionCombinationInPlace(REGION_COMBINE_DIFFERENCE, a, b)
#define CdXorRegionInPlace(a, b)         CdGetRegionCombinationInPlace(REGION_COMBINE_XOR, a, b)

struct pen* CdCreateSolidPen(colour_t colour, int thickness);
struct pen* CdCreatePatternedPen(colour_t colour, int thickness, int pattern);
struct pen* CdCreateCustomPen(colour_t colour, int width, int height, // maxheight=8
    uint8_t* rows_bitmap); 

colour_t CdGetPenColour(struct pen* pen);
int CdSetPenColour(struct pen* pen, colour_t col);
int CdGetPenPattern(struct pen* pen);
int CdSetPenPattern(struct pen* pen, int pattern);
int CdGetPenThickness(struct pen* pen);
int CdSetPenThickness(struct pen* pen, int thickness);
struct pen* CdGetStockPen(int type);
bool CdIsStockPen(struct pen* pen);
struct user_obj_ref* CdGetStockPenHandle(int type);
struct user_obj_ref* CdFindStockPenHandle(struct pen* pen);        /* NULL if `pen` isn't a stock pen */
struct pen* CdCopyPen(struct pen* pen);
int CdSetPenOrigin(struct pen* pen, int x, int y);
struct point CdGetPenOrigin(struct pen* pen);


/* PAGEABLE - CAN'T BE USED INTERNALLY BUT HAS WRAPPER */
bool CdIsOverlappingRegion(struct region a, struct region b);
bool CdIsSubRegion(struct region super, struct region sub);
bool CdIsRegionEqual(struct region a, struct region b);
bool CdIsPointInRegion(struct region rgn, int x, int y);
int CdGetRegionCombinationInPlace(int mode, struct region* a, struct region b);

struct region CdCreateEllipseRegion(int x, int y, int width, int height);
struct region CdCreatePolyPolygonRegion(int* px, int* py, int* counts, int polygons, int mode);

int CdPaintRoundedRectWithBrush(struct dc* dc, int x, int y, int width, int height, 
    int radius, struct brush* brush);
int CdPaintRoundedRect(struct dc* dc, int x, int y, int width, int height, 
    int radius);
int CdPaintEllipseWithBrush(struct dc* dc, int x, int y, int width, int height, 
    struct brush* brush);
int CdPaintEllipse(struct dc* dc, int x, int y, int width, int height);
int CdPaintPolygonWithBrush(struct dc* dc, int* x, int* y, int points, int mode, 
    struct brush* brush);
int CdPaintPolygon(struct dc* dc, int* x, int* y, int points, int mode);
struct region CdCreateRoundedRectRegion(int x, int y, int width, int height, int radius);


struct path CdCreatePath(int start_x, int start_y);
struct region CdClosePath(struct path p, int mode);

void CdSetPathTransform(
    struct path* p, 
    int scale_x_16_16, int scale_y_16_16, 
    int trans_x, int trans_y
);

struct path CdCopyPath(struct path p);

void CdDrawPath(struct path* p, int x, int y);
void CdDrawCubicBeizerPath(struct path* p, int x, int y, int c1x, int c1y, int c2x, int c2y);
void CdDrawQuadraticBezierPath(struct path* p, int x, int y, int cx, int cy);

void CdLiftPath(struct path* p, int start_x, int start_y);
