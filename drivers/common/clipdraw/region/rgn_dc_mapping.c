#include <common.h>
#include <string.h>
#include <limits.h>
#include <log.h>
#include <heap.h>
#include <errno.h>

#include <CLIPDRAW/dynamic_array.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/region_internal.h>
#include <CLIPDRAW/clipdraw_internal.h>

#include "iter_ctxt.h"

struct map_region_context {
    const struct cd_mapping* m;
    struct region out;
    bool failed;

    /* The extreme edges of the region, for seeing whether it is only a translation. */
    int min_x, min_y, max_x, max_y;
    bool any;
};

indirect static bool CdMapRegionBoundsCallback(int y0, int y1, int x0, int x1, int* retv, void* context) {
    (void) retv;
    struct map_region_context* c = context;
    if (!c->any) {
        c->min_x = x0; c->max_x = x1;
        c->min_y = y0; c->max_y = y1;
        c->any = true;
        return false;
    }
    if (x0 < c->min_x) c->min_x = x0;
    if (x1 > c->max_x) c->max_x = x1;
    if (y0 < c->min_y) c->min_y = y0;
    if (y1 > c->max_y) c->max_y = y1;
    return false;
}

indirect static bool CdMapRegionRectCallback(int y0, int y1, int x0, int x1, int* retv, void* context) {
    (void) retv;
    struct map_region_context* c = context;
    const struct cd_mapping* m = c->m;

    /* The edges are what is mapped (see clipdraw_internal.h), so that rects that touch still do. */
    int mx0 = CdMapCoordinate(x0, m->wox, m->wex, m->vox, m->vex, m->tx);
    int mx1 = CdMapCoordinate(x1, m->wox, m->wex, m->vox, m->vex, m->tx);
    int my0 = CdMapCoordinate(y0, m->woy, m->wey, m->voy, m->vey, m->ty);
    int my1 = CdMapCoordinate(y1, m->woy, m->wey, m->voy, m->vey, m->ty);
    if (mx1 < mx0) {
        int t = mx0; mx0 = mx1; mx1 = t;
    }
    if (my1 < my0) {
        int t = my0; my0 = my1; my1 = t;
    }
    if (mx0 == mx1 || my0 == my1) {
        return false;       /* scaled down to nothing */
    }

    struct region r = CdCreateRectRegion(mx0, my0, mx1 - mx0, my1 - my0);
    if (CdIsRegionBad(r)) {
        c->failed = true;
        return true;
    }
    if (CdIsRegionEmpty(c->out)) {
        c->out = r;
        return false;
    }
    if (CdUnionRegionInPlace(&c->out, r) != 0) {
        CdFreeRegion(r);
        c->failed = true;
        return true;
    }
    CdFreeRegion(r);
    return false;
}

export pageable struct region CdMapRegionToDeviceReference(const struct cd_mapping* m, struct region rgn) {
    if (CdIsRegionBad(rgn)) {
        return CdBadRegion();
    }
    if (CdIsRegionEmpty(rgn)) {
        return CdEmptyRegion();
    }

    struct map_region_context c = {0};
    c.m = m;

    uint8_t small_mode[16];
    struct region_iteration_context ctxt = CdCreateIterationContext(&rgn, small_mode);
    CdIterateRegionCoroutine(rgn, 0, &c, &ctxt, NULL, CdMapRegionRectCallback);
    if (c.failed) {
        CdFreeRegion(c.out);
        return CdBadRegion();
    }
    return c.out;
}

/*
 * Adds `count` identical scanlines to a region being built. This is CdAddScanline() called `count` times, without the
 * `count` calls: once the first of them is in, the rest only make the pending band taller (up to the height that one
 * band can have; past it, CdAddScanline() starts the next one, as it would have anyway).
 */
static int CdAddIdenticalScanlines(struct region* rgn, struct region_build_context* bc, int count, int num_spans, int16_t* x_points) {
    int done = 0;
    while (done < count) {
        int err = CdAddScanline(rgn, bc, num_spans, x_points, done != 0);
        if (err != 0) {
            return err;
        }
        done++;
        if (done < count && bc->has_current) {
            int room = 32000 - bc->current_height;
            int take = count - done < room ? count - done : room;
            if (take > 0) {
                bc->current_height += take;
                done += take;
            }
        }
    }
    return 0;
}

/*
 * Mapping a region whose bands stay in the same order (so any mapping except a flip in Y): the bands are visited once,
 * in order, and handed to the builder as they are mapped.
 *
 * What the mapping does to a band is only a matter of its own edges:
 *  - its Y edges map to the new ones. A band that has shrunk to nothing is dropped, and the space between this band
 *    and the last one (which is either a gap that was there, or one made by that) is added as empty scanlines;
 *  - its spans are mapped one by one. If X is flipped they come out backwards, so are reversed. If the scale is below 1
 *    spans can have shrunk to nothing (they are dropped) or now touch (they are merged), which the builder requires.
 *
 * Two bands that end up the same (say, after a shrink) are merged by the builder, which compares each scanline to the one
 * before.
 */
struct map_forward_context {
    const struct cd_mapping* m;
    bool x_flipped;

    /* the band being collected */
    bool have_band;
    int band_y0, band_y1;
    int16_t* spans;
    int num_spans;
    int spans_allocated;        /* in spans (each one is two int16s) */

    struct region out;
    struct region_build_context build;
    bool building;
    int next_y;                 /* where the next scanline goes */

    bool failed;                /* out of memory, or a result that the builder can't take */
    bool out_of_order;          /* a band came out above the last one: ask for the slow way */
};

static int CdMapForwardFlushBand(struct map_forward_context* c) {
    if (!c->have_band) {
        return 0;
    }
    c->have_band = false;
    if (c->band_y1 <= c->band_y0) {
        return 0;               /* shrunk away */
    }

    int n = c->num_spans;
    int16_t* sp = c->spans;
    if (c->x_flipped) {
        for (int i = 0, j = n - 1; i < j; i++, j--) {
            int16_t a0 = sp[i * 2], a1 = sp[i * 2 + 1];
            sp[i * 2] = sp[j * 2];
            sp[i * 2 + 1] = sp[j * 2 + 1];
            sp[j * 2] = a0;
            sp[j * 2 + 1] = a1;
        }
    }
    int w = 0;
    for (int i = 0; i < n; i++) {
        int16_t a = sp[i * 2];
        int16_t b = sp[i * 2 + 1];
        if (w > 0 && sp[w * 2 - 1] == a) {
            sp[w * 2 - 1] = b;
        } else {
            sp[w * 2] = a;
            sp[w * 2 + 1] = b;
            w++;
        }
    }

    if (!c->building) {
        if (CdBuildNewRegion(&c->out, (int16_t) c->band_y0, &c->build) != 0) {
            return ENOMEM;
        }
        c->building = true;
        c->next_y = c->band_y0;
    }
    int gap = c->band_y0 - c->next_y;
    if (gap < 0) {
        c->out_of_order = true;
        return EINVAL;
    }
    if (gap > 0) {
        int err = CdAddIdenticalScanlines(&c->out, &c->build, gap, 0, c->spans);
        if (err != 0) {
            return err;
        }
    }
    int err = CdAddIdenticalScanlines(&c->out, &c->build, c->band_y1 - c->band_y0, w, c->spans);
    c->next_y = c->band_y1;
    return err;
}

indirect static bool CdMapForwardBandCallback(int y0, int y1, int* retv, void* context) {
    (void) retv;
    struct map_forward_context* c = context;
    if (CdMapForwardFlushBand(c) != 0) {
        c->failed = true;
        return true;
    }
    const struct cd_mapping* m = c->m;
    c->band_y0 = CdMapCoordinate(y0, m->woy, m->wey, m->voy, m->vey, m->ty);
    c->band_y1 = CdMapCoordinate(y1, m->woy, m->wey, m->voy, m->vey, m->ty);
    c->have_band = true;
    c->num_spans = 0;
    return false;
}

indirect static bool CdMapForwardRectCallback(int y0, int y1, int x0, int x1, int* retv, void* context) {
    (void) retv;
    (void) y0;
    (void) y1;
    struct map_forward_context* c = context;
    const struct cd_mapping* m = c->m;
    int mx0 = CdMapCoordinate(x0, m->wox, m->wex, m->vox, m->vex, m->tx);
    int mx1 = CdMapCoordinate(x1, m->wox, m->wex, m->vox, m->vex, m->tx);
    if (mx1 < mx0) {
        int t = mx0; mx0 = mx1; mx1 = t;
    }
    if (mx0 == mx1) {
        return false;
    }
    if (c->num_spans == c->spans_allocated) {
        int new_alloc = c->spans_allocated == 0 ? 8 : c->spans_allocated * 2;
        int16_t* grown = ReallocHeap(c->spans, new_alloc * 2 * sizeof(int16_t));
        if (grown == NULL) {
            c->failed = true;
            return true;
        }
        c->spans = grown;
        c->spans_allocated = new_alloc;
    }
    c->spans[c->num_spans * 2] = (int16_t) mx0;
    c->spans[c->num_spans * 2 + 1] = (int16_t) mx1;
    c->num_spans++;
    return false;
}

static struct region CdMapRegionForwardOrder(const struct cd_mapping* m, struct region rgn, bool* fall_back) {
    struct map_forward_context c = {0};
    c.m = m;
    c.x_flipped = (m->wex < 0) != (m->vex < 0);

    /* One allocation up front, so that `spans` is never NULL when it is passed to the builder. */
    c.spans = AllocHeap(8 * 2 * sizeof(int16_t));
    if (c.spans == NULL) {
        return CdBadRegion();
    }
    c.spans_allocated = 8;

    uint8_t small_mode[16];
    struct region_iteration_context ctxt = CdCreateIterationContext(&rgn, small_mode);
    CdIterateRegionCoroutine(rgn, 0, &c, &ctxt, CdMapForwardBandCallback, CdMapForwardRectCallback);

    if (!c.failed && CdMapForwardFlushBand(&c) != 0) {
        c.failed = true;
    }
    if (!c.failed && c.building && CdFinishRegion(&c.out, &c.build) != 0) {
        c.failed = true;            /* (CdAbortNewRegion, below, is what is for a CdFinishRegion that failed) */
    }
    FreeHeap(c.spans);

    if (c.failed) {
        if (c.building) {
            CdAbortNewRegion(&c.out, &c.build);
        }
        if (c.out_of_order) {
            *fall_back = true;
            return CdEmptyRegion();
        }
        return CdBadRegion();
    }
    if (!c.building) {
        return CdEmptyRegion();
    }
    return c.out;
}

export pageable struct region CdMapRegionToDevice(const struct cd_mapping* m, struct region rgn) {
    if (CdIsRegionBad(rgn)) {
        return CdBadRegion();
    }
    if (CdIsRegionEmpty(rgn)) {
        return CdEmptyRegion();
    }

    struct map_region_context c = {0};
    c.m = m;

    /*
     * When each axis is only moved (the extents are the same, so the scale is 1) the result is the region moved,
     * which we can do without taking it apart. But only if it stays inside what the 16 bit coordinates can hold:
     * otherwise it needs the clamping that the general path does.
     */
    if (m->wex == m->vex && m->wey == m->vey) {
        uint8_t small_mode[16];
        struct region_iteration_context ctxt = CdCreateIterationContext(&rgn, small_mode);
        CdIterateRegionCoroutine(rgn, 0, &c, &ctxt, NULL, CdMapRegionBoundsCallback);

        int dx = m->vox - m->wox + m->tx;
        int dy = m->voy - m->woy + m->ty;
        if (c.any
            && dx >= -65535 && dx <= 65535 && dy >= -65535 && dy <= 65535
            && c.min_x + dx >= INT16_MIN && c.max_x + dx <= INT16_MAX
            && c.min_y + dy >= INT16_MIN && c.max_y + dy <= INT16_MAX) {
            struct region copy = CdCopyRegion(rgn);
            if (CdIsRegionBad(copy)) {
                return copy;
            }
            if (CdTranslateRegion(&copy, dx, dy) != 0) {
                CdFreeRegion(copy);
                return CdBadRegion();
            }
            return copy;
        }
    }

    /* A flip in Y needs the bands in the opposite order, which the builder can't be fed (yet): the slow way for now. */
    if ((m->wey < 0) != (m->vey < 0)) {
        return CdMapRegionToDeviceReference(m, rgn);
    }

    bool fall_back = false;
    struct region mapped = CdMapRegionForwardOrder(m, rgn, &fall_back);
    if (fall_back) {
        return CdMapRegionToDeviceReference(m, rgn);
    }
    return mapped;
}
