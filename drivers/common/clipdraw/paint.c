#include <log.h>
#include <CLIPDRAW/api.h>
#include <dc.h>
#include <obj.h>
#include <kgfx.h>
#include <errno.h>
#include <CLIPDRAW/clipdraw_internal.h>

struct context {
    struct dc* dc;
    union {
        struct brush* brush;
        struct pen* pen;
    };
};


indirect static int CdPaintRectCallbackPreTransformed(struct rect r, void* _ctxt, int rv, bool* cancel) {
    struct context* ctxt = _ctxt;
    int x1 = r.x;
    int y1 = r.y;
    int x2 = r.x + r.w;
    int y2 = r.y + r.h;
    CdActualPaintRectWithBrush(ctxt->dc, x1, y1, x2, y2, ctxt->brush);
    *cancel = false;
    return rv;
}

indirect static pageable int CdInvertRectCallback(struct rect r, void* _ctxt, int rv, bool* cancel) {
    struct dc* dc = _ctxt;
    int x1 = r.x;
    int y1 = r.y;
    int x2 = r.x + r.w;
    int y2 = r.y + r.h;
    CdActualInvertRect(dc, x1, y1, x2, y2, false);
    *cancel = false;
    return rv;
}

static int CdPaintRegionWithBrushPreTransformed(struct dc* dc, struct region rgn, struct brush* brush) {
    struct context ctxt;
    ctxt.dc = dc;
    ctxt.brush = brush;
    return CdIterateRegion(
        rgn, 
        CdPaintRectCallbackPreTransformed,
        &ctxt,
        0
    );
}

export pageable int CdPaintRegionWithBrush(struct dc* dc, struct region rgn, struct brush* brush) {
    struct context ctxt;
    ctxt.dc = dc;
    ctxt.brush = brush;
    struct region clipped = CdIntersectWithClipRegion(dc, rgn);
    if (CdIsRegionBad(clipped)) {
        return ENOMEM;
    }
    int retv = CdIterateRegion(
        clipped, 
        CdPaintRectCallbackPreTransformed,
        &ctxt,
        0
    );
    CdFreeRegion(clipped);
    return retv;
}

/* `rgn` must already be clipped to the DC, and be in device coordinates. */
static pageable int CdInvertRegionPreTransformed(struct dc* dc, struct region rgn) {
    return CdIterateRegion(
        rgn, 
        CdInvertRectCallback,
        dc,
        0
    );
}

export pageable int CdInvertRegion(struct dc* dc, struct region rgn) {
    struct region clipped = CdIntersectWithClipRegion(dc, rgn);
    if (CdIsRegionBad(clipped)) {
        return ENOMEM;
    }
    int retv = CdInvertRegionPreTransformed(dc, clipped);
    CdFreeRegion(clipped);
    return retv;
}

export pageable int CdPaintRegion(struct dc* dc, struct region rgn) {
    struct brush* brush = CdGetGraphicsObject(dc, OBJ_BRUSH);
    int retv = CdPaintRegionWithBrush(dc, rgn, brush);
    KeDerefObject(brush);
    return retv;
}

export pageable int CdPaintRect(struct dc* dc, int x, int y, int width, int height) {
    struct brush* brush = CdGetGraphicsObject(dc, OBJ_BRUSH);
    int retv = CdPaintRectWithBrush(dc, x, y, width, height, brush);
    KeDerefObject(brush);
    return retv;
}

export pageable int CdPaintGradientRectHz(struct dc* dc, int x, int y, int width, int height, colour_t c1, colour_t c2) {
    /* Prevent division by zero or dodgy negative stuff. */
    if (width <= 0 || height <= 0) {
        return EINVAL;
    }

    int32_t r1 = GetRed(c1);
    int32_t g1 = GetGreen(c1);
    int32_t b1 = GetBlue(c1);
    int32_t a1 = GetAlpha(c1);
    int32_t r2 = GetRed(c2);
    int32_t g2 = GetGreen(c2);
    int32_t b2 = GetBlue(c2);
    int32_t a2 = GetAlpha(c2);

    r1 <<= 16;
    g1 <<= 16;
    b1 <<= 16;
    a1 <<= 16;
    r2 <<= 16;
    g2 <<= 16;
    b2 <<= 16;
    a2 <<= 16;

    int32_t adj_r = (r2 - r1) / width;
    int32_t adj_g = (g2 - g1) / width;
    int32_t adj_b = (b2 - b1) / width;
    int32_t adj_a = (a2 - a1) / width;

    colour_t prev_col = 0;
    int num_prev = 0;
    struct brush* grad_brush = CdCreateSolidBrush(c1);
    for (int i = 0; i < width; ++i) {
        uint32_t new_r = CLAMP(r1, 0, 255 * 65536) >> 16;
        uint32_t new_g = CLAMP(g1, 0, 255 * 65536) >> 16;
        uint32_t new_b = CLAMP(b1, 0, 255 * 65536) >> 16;
        uint32_t new_a = CLAMP(a1, 0, 255 * 65536) >> 16;
        colour_t new_col = (new_a << 24) | (new_r << 16) | (new_g << 8) | new_b;
        if (new_col != prev_col) {
            CdSetBrushColour(grad_brush, new_col);
            CdPaintRectWithBrush(dc, x + i - num_prev, y, num_prev, height, grad_brush);
            prev_col = new_col;
            num_prev = 1;           /* this `new_col`, which is now `prev_col` */
        } else {
            num_prev++;
        }
        r1 += adj_r;
        g1 += adj_g;
        b1 += adj_b;
        a1 += adj_a;
    }
    CdSetBrushColour(grad_brush, prev_col);
    CdPaintRectWithBrush(dc, x + width - num_prev, y, num_prev, height, grad_brush);
    KeDerefObject(grad_brush);
    return 0;
}

export pageable int CdInvertRect(struct dc* dc, int x, int y, int width, int height) {
    struct region rr = CdCreateRectRegion(x, y, width, height);
    struct region rgn = CdIntersectWithClipRegion(dc, rr);
    CdFreeRegion(rr);
    if (CdIsRegionBad(rgn)) {
        return ENOMEM;
    }
    int retv = CdInvertRegionPreTransformed(dc, rgn);
    CdFreeRegion(rgn);
    return retv;
}

export int CdPaintRectWithBrush(struct dc* dc, int x, int y, int width, int height, 
    struct brush* brush) {
    struct region rr = CdCreateRectRegion(x, y, width, height);
    struct region rgn = CdIntersectWithClipRegion(dc, rr);
    CdFreeRegion(rr);
    if (CdIsRegionBad(rgn)) {
        return ENOMEM;
    }
    int retv = CdPaintRegionWithBrushPreTransformed(dc, rgn, brush);
    CdFreeRegion(rgn);
    return retv;
}


/*
struct dc* PaintBitmap(struct dc* dc, struct dc* bitmap, int x, int y);
int PaintTextWithFont(struct dc* dc, const char* text, int x, int y, struct font* font);
int PaintText(struct dc* dc, const char* text, int x, int y);
int GreyText(struct dc* dc, const char* text, int x, int y);
int PaintLineWithPen(struct dc* dc, int x1, int y1, int x2, int y2, struct pen* pen);
int PaintLine(struct dc* dc, int x1, int y1, int x2, int y2);
int FloodFill(struct dc* dc, int x, int y, colour_t col, int mode);
int FrameRectWithPen(struct dc* dc, int x, int y, int w, int h, struct pen* pen);
int FrameRect(struct dc* dc, int x, int y, int w, int h);
int FrameRegionWithPen(struct dc* dc, struct region rgn, struct pen* pen);
int FrameRegion(struct dc* dc, struct region rgn);*/