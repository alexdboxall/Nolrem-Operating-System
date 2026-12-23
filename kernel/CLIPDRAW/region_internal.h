#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

struct region;

struct region_data {
    uint16_t num_bands;
    int16_t trans_x;
    int16_t trans_y;

    /*
     * The smallest rectangle that has all of the region in it, in the region's own coordinates (so the translation
     * is not included). The right and bottom are exclusive. Only meaningful if there is at least one band.
     * It is worked out as the region is built, so that asking for it, or checking that two regions can't touch,
     * doesn't need the bands to be read. (It isn't part of what makes two regions equal: it is made from the bands.)
     */
    int16_t bound_x0;
    int16_t bound_y0;
    int16_t bound_x1;
    int16_t bound_y1;

    uint8_t band_data[];
};

/* How many spans the builder can hold on the stack, before it has to ask the heap for more room. */
#define REGION_BUILD_INLINE_SPANS   16

struct region_build_context {
    int current_spans;
    bool has_current;               /* whether a scanline is waiting to be written (the first one isn't, until it is added) */
    int16_t* current_points;        /* the waiting scanline: inline_points, or on the heap if it is too big to fit there */
    int current_capacity;           /* how many int16s current_points has room for */
    int current_height;
    size_t current_ptr;

    /* Nothing is allocated for the scanline that is waiting, unless it has more spans than this. */
    int16_t inline_points[REGION_BUILD_INLINE_SPANS * 2];

    bool has_bounds;                /* the bounds are of what has been written so far */
    int16_t bound_x0;
    int16_t bound_y0;
    int16_t bound_x1;
    int16_t bound_y1;

    int16_t prev_x0[16];
    int16_t prev_x1[16];
    int16_t prev_y1;
    int prev_spans;

    uint8_t prev_small_output[16];
    int prev_small_output_len;

    int count0x7F;
};

int CdBuildNewRegion(struct region* rgn, int16_t y0, struct region_build_context* ctxt);

/*
 * The context points into itself (current_points), so it must not be copied once CdBuildNewRegion() has been called on it.
 *
 * Throws away a half-built region. Call it when CdAddScanline or CdFinishRegion fails (they run out of
 * memory), then return CdBadRegion(). Safe after a failed CdBuildNewRegion too.
 */
void CdAbortNewRegion(struct region* rgn, struct region_build_context* ctxt);
int CdAddScanline(
    struct region* rgn,
    struct region_build_context* ctxt,
    int num_spans,
    int16_t* x_points,
    bool known_to_be_same_as_prev
);

int CdFinishRegion(struct region* rgn, struct region_build_context* ctxt);