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

struct region CdBadRegion(void) {
    return (struct region) {.data = NULL, .allocated_length = SIZE_MAX, .used_length = SIZE_MAX};
}

export bool CdIsRegionBad(struct region rgn) {
    return rgn.data == NULL && rgn.allocated_length == SIZE_MAX && rgn.used_length == SIZE_MAX;
}

export bool CdIsRegionEmpty(struct region rgn) {
    return rgn.data == NULL || ((struct region_data*) rgn.data)->num_bands == 0;
}

static int CdExpandToFit(struct region* rgn, int extra_bytes) {
    size_t new_used = rgn->used_length + extra_bytes;
    size_t new_alloc = rgn->allocated_length;

    while (new_used >= new_alloc) {
        bool power2 = ((new_alloc) & (new_alloc << 1)) == 0;
        if (new_alloc < 512) {
            new_alloc *= 2;
        } else if (power2) {
            new_alloc += new_alloc >> 1;
        } else {
            new_alloc /= 3;
            new_alloc *= 4;
        }
    }

    if (new_alloc != rgn->allocated_length) {
        void* new_data = ReallocHeap(rgn->data, new_alloc);
        if (new_data == NULL) {
            return ENOMEM;
        }
        rgn->data = new_data;
        rgn->allocated_length = new_alloc;
    }

    rgn->used_length = new_used;
    return 0;
}

int CdBuildNewRegion(struct region* rgn, int16_t y0, struct region_build_context* ctxt) {
    memset(ctxt, 0, sizeof(struct region_build_context));
    
    ctxt->prev_y1 = y0;
    ctxt->has_current = false;
    ctxt->current_points = ctxt->inline_points;
    ctxt->current_capacity = REGION_BUILD_INLINE_SPANS * 2;

    rgn->used_length = sizeof(struct region_data);
    rgn->allocated_length = 32;
    rgn->data = AllocHeap(rgn->allocated_length);
    if (rgn->data == NULL) {
        rgn->used_length = 0;
        rgn->allocated_length = 0;
        return ENOMEM;
    }
    
    struct region_data* data = rgn->data;
    data->num_bands = 0;
    data->trans_x = 0;
    data->trans_y = 0;
    data->bound_x0 = data->bound_y0 = data->bound_x1 = data->bound_y1 = 0;

    return 0;
}

/* Gives back the memory for a big waiting scanline, if it has any. The builder goes back to using its own room. */
static void CdReleasePendingPoints(struct region_build_context* ctxt) {
    if (ctxt->current_points != ctxt->inline_points) {
        FreeHeap(ctxt->current_points);
        ctxt->current_points = ctxt->inline_points;
        ctxt->current_capacity = REGION_BUILD_INLINE_SPANS * 2;
    }
}

/*
 * Makes the scanline that is waiting be this one. The old one has to have been written (or not wanted) by now.
 */
static int CdSetPendingScanline(struct region_build_context* ctxt, int num_spans, const int16_t* x_points) {
    int needed = num_spans * 2;
    if (needed > ctxt->current_capacity) {
        /* Bigger than the last, so a lot of scanlines like this one won't be asking again each time. */
        int new_capacity = needed > ctxt->current_capacity * 2 ? needed : ctxt->current_capacity * 2;
        int16_t* bigger = AllocHeap(new_capacity * sizeof(int16_t));
        if (bigger == NULL) {
            return ENOMEM;
        }
        CdReleasePendingPoints(ctxt);
        ctxt->current_points = bigger;
        ctxt->current_capacity = new_capacity;
    }
    memcpy(ctxt->current_points, x_points, needed * sizeof(int16_t));
    ctxt->current_spans = num_spans;
    ctxt->current_height = 1;
    ctxt->has_current = true;
    return 0;
}

/*
 * Throws away a half-built region: call this if CdAddScanline or CdFinishRegion
 * fails (or if you decide to give up on a build for any other reason). Frees
 * everything the builder owns and leaves `rgn` as NULL/0. Safe to call on a
 * builder whose CdBuildNewRegion failed.
 */
void CdAbortNewRegion(struct region* rgn, struct region_build_context* ctxt) {
    CdReleasePendingPoints(ctxt);
    ctxt->has_current = false;
    if (rgn->data != NULL) {
        FreeHeap(rgn->data);
        rgn->data = NULL;
    }
    rgn->allocated_length = 0;
    rgn->used_length = 0;
}

int CdFinishRegion(struct region* rgn, struct region_build_context* ctxt) {
    int err = CdAddScanline(rgn, ctxt, -1, NULL, false);
    CdReleasePendingPoints(ctxt);
    if (err != 0) {
        return err;
    }
    if (rgn->data == NULL) {
        rgn->allocated_length = 0;
        rgn->used_length = 0;
        return 0;
    }

    struct region_data* data = rgn->data;
    if (data->num_bands == 0) {
        FreeHeap(rgn->data);
        rgn->data = NULL;
        rgn->allocated_length = 0;
        rgn->used_length = 0;
        return 0;
    }

    data->bound_x0 = ctxt->bound_x0;
    data->bound_y0 = ctxt->bound_y0;
    data->bound_x1 = ctxt->bound_x1;
    data->bound_y1 = ctxt->bound_y1;

    /*
     * The buffer grows by large steps as bands are added, so there is some left over. Give it back: regions stay around
     * for a long time (clip regions, window shapes), and this is the one place where we know that they are done growing.
     * It can't fail in a way that matters (a shrinking block keeps its place), and if it doesn't change anything we have lost nothing.
     */
    if (rgn->allocated_length > rgn->used_length) {
        void* trimmed = ReallocHeap(rgn->data, rgn->used_length);
        if (trimmed != NULL) {
            rgn->data = trimmed;
            rgn->allocated_length = rgn->used_length;
        }
    }
    return 0;
}


/*
 * This should be the only function ever used to generate regions. We need
 * to ensure all the regions are canonical, i.e. there's only ever one
 * representation. This includes choosing the right encoding mode at all cases
 * (e.g. if you can use small/compact mode, you must!).
 */
int CdAddScanline(
    struct region* rgn,
    struct region_build_context* ctxt,
    int num_spans,
    int16_t* x_points,
    bool known_to_be_same_as_prev
                       // for optimisation when you call this in a loop on the 
                       // same data. will work 100% the same way if you just
                       // always set to false, but slightly slower.
                       // (skips a memcmp if set)
) {
    /*
     * A band stores its span count in 14 bits. Anything bigger (a huge polygon, or the union of two big regions)
     * would be written with a truncated count and then read back as garbage, so refuse to build it.
     */
    if (num_spans > 0x3FFF) {
        return EINVAL;
    }
    int new_span_bytes = sizeof(int16_t) * 2 * num_spans;

    /* 
     * Make sure the x spans are canonical. (i.e. merge any adjacent ones)
     */
    if (num_spans > 1) {
        /* TODO: ! do you want to allow out of order spans here or not ? */
        /* definitely check for adjacent spans and merge them though */
    }
    
    if (!ctxt->has_current) {
        /* 
         * This is the first time we're calling this on the region.
         */
        ctxt->current_ptr = 0;

        if (num_spans == -1) {
            /* You've made the empty region! */
            return 0;
        }

        if (num_spans == 0) {
            ctxt->prev_y1++;
            return 0;
        }

        ctxt->count0x7F = 0;
        return CdSetPendingScanline(ctxt, num_spans, x_points);
    }

    if (ctxt->current_spans == num_spans) {
        if (ctxt->current_spans == 0 
            || known_to_be_same_as_prev 
            || !memcmp(ctxt->current_points, x_points, new_span_bytes)) {
            /* 
             * This scanline is the same as the previous one!
             */
            if (ctxt->current_height < 32000) {
                ctxt->current_height++;
                return 0;
            } else {
                /* 
                 * Fall through and pretend it is different.
                 */
            }
        }
    }

    /* 
     * We've got a new scanline! We must save the old one first!
     */
    
    /* 
     * Check if we can use small mode!
     */
    if (ctxt->current_spans == ctxt->prev_spans 
        && ctxt->current_spans != 0     /* we add a gap on empty spans, breaking the prev_y1 + 1 restriction on small mode */
        && ctxt->current_height <= 8
        && ctxt->current_spans <= 15
        && ((struct region_data*) rgn->data)->num_bands > 0          /* can't use small mode on first band */
    ) {
        /* 
         * We've got the same number of spans as the previous time. So it's
         * possible that we can encode it in small mode.
         */
        bool possible = true;
        for (int i = 0; i < ctxt->current_spans; ++i) {
            int16_t old_start = ctxt->prev_x0[i];
            int16_t old_end   = ctxt->prev_x1[i];
            int16_t new_start = ctxt->current_points[i * 2 + 0];
            int16_t new_end   = ctxt->current_points[i * 2 + 1];

            int16_t diff_start = new_start - old_start;
            int16_t diff_end   = new_end - old_end;
            
            if (diff_start < -8 || diff_start > 7) {
                possible = false;
                break;
            }
            if (diff_end < -8 || diff_end > 7) {
                possible = false;
                break;
            }
        }

        if (possible) {
            /*
             * We can encode in `small` mode!
             */

            uint8_t small_output[16];
            int small_ptr = 0;

            uint8_t ctrl_byte = (uint8_t) (ctxt->current_spans | ((ctxt->current_height - 1) << 4));

            /* 
             * We use 0x7F as the special 'repeat previous' indicator, so don't
             * let that be encoded normally. (0x7F would be otherwise be 
             * generated from 15 spans and height of 8, which is hopefully 
             * quite rare).
             * 
             * Same for 0x7E. We use 0x7E to mean 'a run of 0x7F' (next byte
             * gives run count).
             */
            if (ctrl_byte == 0x7F || ctrl_byte == 0x7E) {
                goto regular_mode;
            }
            small_output[small_ptr++] = ctrl_byte;

            for (int i = 0; i < ctxt->current_spans; ++i) {
                int adj_start = ctxt->current_points[i * 2 + 0] - ctxt->prev_x0[i];
                int adj_end   = ctxt->current_points[i * 2 + 1] - ctxt->prev_x1[i];
        
                uint8_t start_part = (uint8_t) (adj_start + 8);
                uint8_t end_part = (uint8_t) (adj_end + 8);
                uint8_t adj_byte = (uint8_t) ((end_part << 4) | start_part);

                small_output[small_ptr++] = adj_byte;
            }

            if (small_ptr == ctxt->prev_small_output_len 
                && !memcmp(small_output, ctxt->prev_small_output, small_ptr)) {
                
                /* Same as the previous small output! */

                if (ctxt->count0x7F == 0) {
                    if (CdExpandToFit(rgn, 1) != 0) {
                        return ENOMEM;
                    }
                    ctxt->count0x7F = 1;

                    uint8_t* ptr = ((struct region_data*) rgn->data)->band_data;
                    ptr[ctxt->current_ptr++] = 0x7F;

                } else if (ctxt->count0x7F == 1) {
                    if (CdExpandToFit(rgn, 1) != 0) {
                        return ENOMEM;
                    }
                    ctxt->count0x7F++;

                    uint8_t* ptr = ((struct region_data*) rgn->data)->band_data;
                    ptr[ctxt->current_ptr - 1] = 0x7E;
                    ptr[ctxt->current_ptr++] = (uint8_t) (ctxt->count0x7F - 2);

                } else {
                    ctxt->count0x7F++;

                    uint8_t* ptr = ((struct region_data*) rgn->data)->band_data;
                    ptr[ctxt->current_ptr - 1] = (uint8_t) (ctxt->count0x7F - 2);
                    if (ctxt->count0x7F - 2 == 0xFF) {
                        ctxt->count0x7F = 0;
                    }
                }
            
            } else {
                if (CdExpandToFit(rgn, 1 + ctxt->current_spans) != 0) {
                    return ENOMEM;
                }
            
                uint8_t* ptr = ((struct region_data*) rgn->data)->band_data;
                memcpy(ptr + ctxt->current_ptr, small_output, small_ptr);
                memcpy(ctxt->prev_small_output, small_output, small_ptr);
                ctxt->prev_small_output_len = small_ptr;
                ctxt->current_ptr += small_ptr;

                ctxt->count0x7F = 0;
            }
            goto done_encoding;
        }
    }

regular_mode:
    /* 
     * Small mode didn't work, so go with regular mode.
     */

    ctxt->count0x7F = 0;

    if (ctxt->current_spans == 0) {
        /* Don't encode a gap! */

    } else {
        /* 
         * See if we can skip the high byte of current spans, and use implict
         * y1 = y0 + 1 to save a few bytes.
         */
        int num_bands = ((struct region_data*) rgn->data)->num_bands;

        /* Don't allow compact mode on first line, to make CreateRectRegion easier */
        bool compact = ctxt->current_spans <= 0x1F && ctxt->current_height == 1 && num_bands > 0;
        bool compact_spans = false;

        uint8_t* ptr;
        
        if (compact) {
            compact_spans = true;
            uint8_t first_span_top_byte = ((uint16_t) ctxt->current_points[0]) >> 8;
            for (int i = 0; i < ctxt->current_spans * 2; ++i) {
                uint8_t other_top_byte = ((uint16_t) ctxt->current_points[i]) >> 8;
                if (other_top_byte != first_span_top_byte) {
                    compact_spans = false;
                    break;
                }
            }

            if (CdExpandToFit(rgn, 3 + ctxt->current_spans * (compact_spans ? 2 : 4) + (compact_spans ? 1 : 0)) != 0) {
                return ENOMEM;
            }
            ptr = ((struct region_data*) rgn->data)->band_data;

            ptr[ctxt->current_ptr++] = 0x80 | (compact_spans ? 0x20 : 0) | (ctxt->current_spans & 0x1F);

            int16_t y0 = ctxt->prev_y1;
            memcpy(ptr + ctxt->current_ptr, &y0, 2);
            ctxt->current_ptr += 2;

        } else {
            /* Full regular mode */

            if (CdExpandToFit(rgn, 6 + ctxt->current_spans * 4) != 0) {
                return ENOMEM;
            }
            ptr = ((struct region_data*) rgn->data)->band_data;

            ptr[ctxt->current_ptr++] = 0x80 | 0x40 | (ctxt->current_spans & 0x3F);
            ptr[ctxt->current_ptr++] = (ctxt->current_spans >> 6) & 0xFF;

            int16_t y0 = ctxt->prev_y1;
            int16_t y1 = (int16_t) (y0 + ctxt->current_height);
            memcpy(ptr + ctxt->current_ptr, &y0, 2);
            ctxt->current_ptr += 2;
            memcpy(ptr + ctxt->current_ptr, &y1, 2);
            ctxt->current_ptr += 2;
        }
        
        if (compact_spans) {
            for (int i = 0; i < ctxt->current_spans; ++i) {
                if (i == 0) {
                    ptr[ctxt->current_ptr++] = ((uint16_t) ctxt->current_points[i * 2 + 0]) >> 8;
                    ptr[ctxt->current_ptr++] = ((uint16_t) ctxt->current_points[i * 2 + 0]) & 0xFF;
                } else {
                    ptr[ctxt->current_ptr++] = ((uint16_t) ctxt->current_points[i * 2 + 0]) & 0xFF;
                }
                
                ptr[ctxt->current_ptr++] = ((uint16_t) ctxt->current_points[i * 2 + 1]) & 0xFF;
            }
        } else {
            for (int i = 0; i < ctxt->current_spans; ++i) {
                memcpy(ptr + ctxt->current_ptr, ctxt->current_points + i * 2 + 0, 2);
                ctxt->current_ptr += 2;
                memcpy(ptr + ctxt->current_ptr, ctxt->current_points + i * 2 + 1, 2);
                ctxt->current_ptr += 2;
            }
        }
    }

done_encoding:
    /* 
     * If we got to here, we added a band. (or there's a gap to encode!)
     */
    if (ctxt->current_spans != 0) {
        ((struct region_data*) rgn->data)->num_bands++;

        /* The spans are in order, so the first and last of them are the furthest left and right this scanline reaches. */
        int16_t band_x0 = ctxt->current_points[0];
        int16_t band_x1 = ctxt->current_points[ctxt->current_spans * 2 - 1];
        int16_t band_y1 = (int16_t) (ctxt->prev_y1 + ctxt->current_height);
        if (!ctxt->has_bounds) {
            ctxt->has_bounds = true;
            ctxt->bound_x0 = band_x0;
            ctxt->bound_x1 = band_x1;
            ctxt->bound_y0 = ctxt->prev_y1;
        } else {
            if (band_x0 < ctxt->bound_x0) ctxt->bound_x0 = band_x0;
            if (band_x1 > ctxt->bound_x1) ctxt->bound_x1 = band_x1;
        }
        ctxt->bound_y1 = band_y1;

        /* 
         * Got to set prev_x0, prev_x1 and prev_y1. Doesn't need setting if 
         * current_spans == 0, as small mode can't follow a 0-span band.
         * 
         * Stop after 16, lest we overflow the array. But small mode only ever
         * reads up to 16, so we're fine!
         */
        for (int i = 0; i < MIN(16, ctxt->current_spans); ++i) {
            ctxt->prev_x0[i] = ctxt->current_points[i * 2 + 0];
            ctxt->prev_x1[i] = ctxt->current_points[i * 2 + 1];
        }
    }

    ctxt->prev_y1 += ctxt->current_height;
    ctxt->prev_spans = ctxt->current_spans; 

    /*
     * The scanline is written, so nothing is waiting any more. (If setting up the next one runs out of memory, that is
     * what the builder should say, rather than that there is still one that it hasn't written.)
     */
    ctxt->has_current = false;

    /* 
     * Used by CdFinishRegion to flush out the data.
     */
    if (num_spans == -1) {
        return 0;
    }

    /* 
     * Now we mark down the new scanline we're working on.
     */
    return CdSetPendingScanline(ctxt, num_spans, x_points);
}

struct iterate_region_thunk_context {
    void* user_context;
    int (*rect_callback)(struct rect r, void* context, int rv, bool* cancel);
};

indirect static bool CdIterateRegionThunk(int y0, int y1, int x0, int x1, int* retv, void* context) {
    struct iterate_region_thunk_context* thunk_context = (struct iterate_region_thunk_context*) context;
    struct rect r = (struct rect) {
        .x = (int) x0,
        .y = (int) y0,
        .w = (int) (x1 - x0),
        .h = (int) (y1 - y0)
    };
    bool cancel = false;
    *retv = thunk_context->rect_callback(r, thunk_context->user_context, *retv, &cancel);
    return cancel;
}

int CdIterateRegion(
    struct region rgn, 
    int (*rect_callback)(struct rect r, void* context, int rv, bool* cancel), 
    void* context,
    int init_rv
) {
    struct iterate_region_thunk_context thunk_context = (struct iterate_region_thunk_context) {
        .user_context = context,
        .rect_callback = rect_callback
    };

    /* 
     * This lives in our frame for the whole of the iteration, which is exactly
     * as stable as the context needs it to be. No allocation, so no failure.
     */
    uint8_t prev_small_mode[16];
    struct region_iteration_context ctxt = CdCreateIterationContext(&rgn, prev_small_mode);
    return CdIterateRegionCoroutine(rgn, init_rv, (void*)&thunk_context, &ctxt, NULL, CdIterateRegionThunk);
}

struct iterate_in_rect_context {
    int x0, y0, x1, y1;
    int (*callback)(struct rect r, void* context, int rv, bool* cancel);
    void* context;
};

indirect static bool CdIterateInRectBandCallback(int y0, int y1, int* retv, void* context) {
    (void) y1;
    (void) retv;
    struct iterate_in_rect_context* c = context;

    /* The bands go down the region, so once one is below the rectangle, the rest of them are as well. */
    return y0 >= c->y1;
}

indirect static bool CdIterateInRectRectCallback(int y0, int y1, int x0, int x1, int* retv, void* context) {
    struct iterate_in_rect_context* c = context;

    /* All in ints: a region can be a lot bigger than a struct rect can say (CdEverythingRegion), but the part that is in the rectangle can't be. */
    int top = y0 > c->y0 ? y0 : c->y0;
    int bottom = y1 < c->y1 ? y1 : c->y1;
    int left = x0 > c->x0 ? x0 : c->x0;
    int right = x1 < c->x1 ? x1 : c->x1;
    if (top >= bottom || left >= right) {
        return false;
    }

    struct rect r = {
        .x = (int16_t) left,
        .y = (int16_t) top,
        .w = (int16_t) (right - left),
        .h = (int16_t) (bottom - top)
    };
    bool cancel = false;
    *retv = c->callback(r, c->context, *retv, &cancel);
    return cancel;
}

int CdIterateRegionInRect(
    struct region rgn,
    int x0, int y0, int x1, int y1,
    int (*callback)(struct rect r, void* context, int rv, bool* cancel),
    void* context,
    int init_rv
) {
    if (x0 >= x1 || y0 >= y1) {
        return init_rv;
    }

    struct iterate_in_rect_context c = {
        .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1,
        .callback = callback,
        .context = context
    };
    uint8_t prev_small_mode[16];
    struct region_iteration_context ctxt = CdCreateIterationContext(&rgn, prev_small_mode);
    return CdIterateRegionCoroutine(rgn, init_rv, &c, &ctxt, CdIterateInRectBandCallback, CdIterateInRectRectCallback);
}

int CdIterateRegionCoroutine(
    struct region rgn,
    int retv,
    void* context,
    struct region_iteration_context* ctxt,
    bool (*band_callback)(int y0, int y1, int* retv, void* context),                        /* return TRUE to stop early */
    bool (*rect_callback)(int y0, int y1, int x0, int x1, int* retv, void* context)         /* as above */
) {
    if (ctxt->done) {
        return retv;
    }

    /* Canonical empty region (or a bad one): nothing to iterate, and no data to read. */
    if (CdIsRegionBad(rgn) || CdIsRegionEmpty(rgn)) {
        ctxt->done = true;
        return retv;
    }

    struct region_data* data = rgn.data;
    int trans_x = data->trans_x;
    int trans_y = data->trans_y;
    int num_bands = data->num_bands;

    /*
    Hmm I'm a bit concerned about how much dereferencing will be going on.
    Maybe best to copy the `ctxt` structure into the local frame and then when returning copy it back out
    */

    struct region_iteration_context cx = *ctxt;

    for (int i = cx.i; i < num_bands; ++i, cx.i++, cx.done_band_callback = false) {
        if (!cx.done_band_callback) {
            cx.start_ptr = cx.ptr;
            cx.ctrl_byte = *cx.ptr++;

            cx.compact_spans = false;
            cx.compact_spans_top_byte = 0;
            cx.in_repeat_mode = false;

            if (cx.num_repeats > 0) {
                --cx.num_repeats;
                cx.ptr = cx.prev_small_mode;
                cx.ctrl_byte = *cx.ptr++;
                cx.in_repeat_mode = true;

            } else if (cx.ctrl_byte == 0x7F || cx.ctrl_byte == 0x7E) {
                if (cx.ctrl_byte == 0x7E) {
                    cx.used0x7E = true;
                    cx.num_repeats = (*cx.ptr++) + 1; // because this time counts as one,
                                                // its +1, not +2
                }

                cx.ptr = cx.prev_small_mode;
                cx.ctrl_byte = *cx.ptr++;

                /* 
                * We need to know we're in repeat mode to get out of it at the 
                * end (i.e. to reset `ptr` back to normal). We overwrote ctrl_byte
                * just a momement ago, so need a new flag.
                */
                cx.in_repeat_mode = true;
            }

            if (cx.ctrl_byte & 0x80) {
                cx.num_spans = cx.ctrl_byte & 0x3F;
                
                if (cx.ctrl_byte & 0x40) {
                    cx.num_spans |= ((int) *cx.ptr++) << 6;
                    memcpy(&cx.y0, cx.ptr, 2);
                    memcpy(&cx.y1, cx.ptr + 2, 2);
                    cx.ptr += 4;

                } else {
                    if (cx.ctrl_byte & 0x20) {
                        cx.compact_spans = true;
                        cx.num_spans &= 0x1F;
                    }
                    memcpy(&cx.y0, cx.ptr, 2);
                    cx.y1 = cx.y0 + 1;
                    cx.ptr += 2;
                }

            } else {
                cx.num_spans = cx.ctrl_byte & 0xF;
                cx.y0 = cx.prev_y1;
                cx.y1 = cx.y0 + 1 + ((cx.ctrl_byte >> 4) & 7);
            }

            if (band_callback != NULL) {
                if (band_callback(cx.y0 + trans_y, cx.y1 + trans_y, &retv, context)) {
                    cx.done_band_callback = true;
                    *ctxt = cx;
                    return retv;
                }
            }

            cx.done_band_callback = true;
        }

        for (int j = cx.j; j < cx.num_spans; ++j) {
            int16_t x0;
            int16_t x1;

            if (cx.ctrl_byte & 0x80) {
                if (cx.compact_spans) {
                    if (j == 0) {
                        cx.compact_spans_top_byte = *cx.ptr++;
                    }

                    x0 = *cx.ptr++;
                    x0 |= ((uint16_t) cx.compact_spans_top_byte) << 8;

                    x1 = *cx.ptr++;
                    x1 |= ((uint16_t) cx.compact_spans_top_byte) << 8;
                    
                } else {
                    memcpy(&x0, cx.ptr, 2);
                    memcpy(&x1, cx.ptr + 2, 2);
                    cx.ptr += 4;
                }
                
            } else {
                uint8_t adj_byte = *cx.ptr++;
                int adj_0 = (adj_byte & 0xF) - 8;
                int adj_1 = ((adj_byte >> 4) & 0xF) - 8;

                x0 = (int16_t) (cx.prev_x0[j] + adj_0);
                x1 = (int16_t) (cx.prev_x1[j] + adj_1);
            }

            if (j < 16) {
                /* 
                 * These are read in small mode, and small mode can only read
                 * the first 16, so that's fine.
                 */
                cx.prev_x0[j] = x0;
                cx.prev_x1[j] = x1;
            }

            if (rect_callback != NULL) {
                if (rect_callback(cx.y0 + trans_y, cx.y1 + trans_y, x0 + trans_x, x1 + trans_x, &retv, context)) {
                    cx.j++;
                    *ctxt = cx;
                    return retv;
                }
            }
        }
        
        cx.j = 0;   /* Reset for next time */

        cx.prev_y1 = cx.y1;

        if (!(cx.ctrl_byte & 0x80) && !cx.in_repeat_mode) {
            cx.prev_small_mode_len = (int) (cx.ptr - cx.start_ptr);
            memcpy(cx.prev_small_mode, cx.start_ptr, cx.prev_small_mode_len);
        }
        if (cx.in_repeat_mode) {
            /* Get out of the prev_small_mode array and back to the real ptr */
            if (cx.num_repeats == 0) {
                if (cx.used0x7E) {
                    cx.ptr = cx.start_ptr + 2;
                    cx.used0x7E = false;
                } else {
                    cx.ptr = cx.start_ptr + 1;
                }
            } else {
                cx.ptr = cx.start_ptr;
            }
        }
    }

    cx.done = true;
    *ctxt = cx;

    return retv;
}

export struct region CdCopyRegion(struct region rgn) {
    /* Copying a bad region gives a bad region. */
    if (CdIsRegionBad(rgn)) {
        return CdBadRegion();
    }

    /* Copying an empty region (NULL data, 0 length) must not memcpy NULL. */
    if (CdIsRegionEmpty(rgn)) {
        return CdEmptyRegion();
    }

    /* Only what is used is copied (the original may have spare room at the end, which a copy has no use for). */
    struct region new_rgn = rgn;
    new_rgn.allocated_length = rgn.used_length;
    new_rgn.data = AllocHeap(new_rgn.allocated_length);
    if (new_rgn.data == NULL) {
        return CdBadRegion();
    }
    memcpy(new_rgn.data, rgn.data, rgn.used_length);
    return new_rgn;
}

export void CdFreeRegion(struct region rgn) {
    /* Bad regions own no storage. */
    if (CdIsRegionBad(rgn)) {
        return;
    }

    /* Empty regions own no storage. */
    if (rgn.data != NULL) {
        FreeHeap(rgn.data);
    }
}


indirect static bool CdRegionCombinationEdgeCallback(int y0, int y1, int* retv, void* context) {
    int16_t* y_edges = (int16_t*) context;

    y_edges[0] = (int16_t) y0;
    y_edges[1] = (int16_t) y1;

    *retv = 2;
    return true;                // Stop here!
}

indirect static bool CdNopCallback(int y0, int y1, int* retv, void* context) {
    (void) y0;
    (void) y1;
    (void) retv;
    (void) context;

    return true;
}

#include <log.h>

indirect static bool CdRectCallback(int y0, int y1, int x0, int x1, int* retv, void* context) {
    (void) y0;
    (void) y1;

    int16_t* arr = (int16_t*) context;
    arr[0] = (int16_t) x0;
    arr[1] = (int16_t) x1;
    *retv = 1;

    return true;
}

/*
 * The truth tables of the four ways of combining: bit (a * 2 + b) says what the result is when a and b are in or out.
 * Anything else gives 0, which is nothing.
 */
static inline bool CdCheckRegionCondition(int mode, bool a, bool b) {
    static const uint8_t truth[4] = {
        [REGION_COMBINE_INTERSECT]  = 0x8,      /* a && b   */
        [REGION_COMBINE_UNION]      = 0xE,      /* a || b   */
        [REGION_COMBINE_XOR]        = 0x6,      /* a ^ b    */
        [REGION_COMBINE_DIFFERENCE] = 0x4,      /* a && !b  */
    };
    if ((unsigned) mode >= sizeof(truth)) {
        return false;
    }
    return (truth[mode] >> (a * 2 + b)) & 1;
}

/* Whether the region's origin is anywhere but (0, 0), ie. it holds a translation that its bands don't include. */
static bool CdHasTranslation(struct region rgn) {
    if (CdIsRegionEmpty(rgn)) {
        return false;
    }
    struct region_data* data = rgn.data;
    return data->trans_x != 0 || data->trans_y != 0;
}

/*
 * A growing array of int16s, for the combination to work in. It starts with some room of its own, which is enough for
 * most regions, so that a combination of small regions never asks the heap for anything but the result.
 */
struct span_buffer {
    int16_t* data;
    int capacity;                       /* in int16s */
    int16_t inline_storage[32];
};

static void CdInitSpanBuffer(struct span_buffer* sb) {
    sb->data = sb->inline_storage;
    sb->capacity = (int) (sizeof(sb->inline_storage) / sizeof(int16_t));
}

static void CdFreeSpanBuffer(struct span_buffer* sb) {
    if (sb->data != sb->inline_storage) {
        FreeHeap(sb->data);
        sb->data = sb->inline_storage;
        sb->capacity = (int) (sizeof(sb->inline_storage) / sizeof(int16_t));
    }
}

/* Makes sure it can hold `count` int16s, keeping the first `keep` of what is in it now. False if there is no memory (and it is as it was). */
static bool CdReserveSpanBuffer(struct span_buffer* sb, int count, int keep) {
    if (count <= sb->capacity) {
        return true;
    }
    int new_capacity = count > sb->capacity * 2 ? count : sb->capacity * 2;
    int16_t* bigger = AllocHeap(new_capacity * sizeof(int16_t));
    if (bigger == NULL) {
        return false;
    }
    if (keep > 0) {
        memcpy(bigger, sb->data, keep * sizeof(int16_t));
    }
    if (sb->data != sb->inline_storage) {
        FreeHeap(sb->data);
    }
    sb->data = bigger;
    sb->capacity = new_capacity;
    return true;
}

/*
 * Where a region is, as a rectangle with its translation included (so, in the coordinates of what it is combined with).
 * Needs a region with something in it. Returns false if any of it is out of what 16 bits can hold, in which case
 * the answer it gives is no use. (A translation is only restricted to 16 bits of its own: with the bands' coordinates added it can be more.)
 */
static bool CdGetTranslatedBounds(struct region rgn, int* x0, int* y0, int* x1, int* y1) {
    struct region_data* data = rgn.data;
    *x0 = data->bound_x0 + data->trans_x;
    *y0 = data->bound_y0 + data->trans_y;
    *x1 = data->bound_x1 + data->trans_x;
    *y1 = data->bound_y1 + data->trans_y;
    return *x0 >= INT16_MIN && *y0 >= INT16_MIN && *x1 <= INT16_MAX && *y1 <= INT16_MAX;
}

/* Whether the whole of the region is one rectangle (one band, with one span), as CdCreateRectRegion makes. */
static bool CdIsSingleRect(struct region rgn) {
    struct region_data* data = rgn.data;
    return data->num_bands == 1 && data->band_data[0] == (0x80 | 0x40 | 1) && data->band_data[1] == 0;
}

export struct region CdGetRegionCombination(int mode, struct region a, struct region b) {
    /* A bad input poisons the output. */
    if (CdIsRegionBad(a) || CdIsRegionBad(b)) {
        return CdBadRegion();
    }

    bool a_empty = CdIsRegionEmpty(a);
    bool b_empty = CdIsRegionEmpty(b);

    /*
     * Empty regions have NULL data, so these may only be dereferenced when the
     * corresponding region is non-empty. Use these instead of a_data/b_data
     * wherever the region might be empty.
     */
    struct region_data* a_data = a_empty ? NULL : (struct region_data*) a.data;
    struct region_data* b_data = b_empty ? NULL : (struct region_data*) b.data;
    int a_num_bands = a_empty ? 0 : a_data->num_bands;
    int b_num_bands = b_empty ? 0 : b_data->num_bands;
    int a_trans_y   = a_empty ? 0 : a_data->trans_y;
    int b_trans_y   = b_empty ? 0 : b_data->trans_y;

    /*
     * The result of a combination always has its origin at (0, 0): the translation is baked into the bands.
     * (CdResetRegionOrigin relies on that, with a union with an empty region.) A copy keeps the translation of
     * what it copies, so these shortcuts that return a copy can only be taken when that is already (0, 0). If it
     * isn't, we go on to the general path below, which copes with the empty one and does the baking.
     */
    if (a_empty || b_empty) {
        switch (mode) {
        case REGION_COMBINE_INTERSECT:
            return CdEmptyRegion();

        case REGION_COMBINE_DIFFERENCE:
            /* a && !b : empty if a is empty, else b contributes nothing. */
            if (a_empty) {
                return CdEmptyRegion();
            }
            if (!CdHasTranslation(a)) {
                return CdCopyRegion(a);
            }
            break;

        case REGION_COMBINE_UNION:
        case REGION_COMBINE_XOR:
            if (b_empty) {
                if (!CdHasTranslation(a)) {
                    return CdCopyRegion(a);
                }
                break;
            }
            /* a is empty, so the answer is b, if it doesn't have a translation to bake in. */
            if (!CdHasTranslation(b)) {
                return CdCopyRegion(b);
            }
            break;

        default:
            return CdEmptyRegion();
        }
    }

    /*
     * Where the two regions are, now that we know both have something in them. Checking this costs nothing, and
     * it saves the whole of the work below in the most common cases: clipping something to a rectangle that
     * it is nowhere near, or to a window that is on top of it.
     */
    if (!a_empty && !b_empty && (mode == REGION_COMBINE_INTERSECT || mode == REGION_COMBINE_DIFFERENCE)) {
        int ax0, ay0, ax1, ay1, bx0, by0, bx1, by1;
        if (CdGetTranslatedBounds(a, &ax0, &ay0, &ax1, &ay1) && CdGetTranslatedBounds(b, &bx0, &by0, &bx1, &by1)) {
            bool apart = ax1 <= bx0 || bx1 <= ax0 || ay1 <= by0 || by1 <= ay0;

            if (apart) {
                if (mode == REGION_COMBINE_INTERSECT) {
                    return CdEmptyRegion();
                }
                if (!CdHasTranslation(a)) {
                    return CdCopyRegion(a);
                }

            } else if (mode == REGION_COMBINE_INTERSECT && CdIsSingleRect(a) && CdIsSingleRect(b)) {
                /* Two rectangles: what is common to them is one (and it needs no bands read to find it). */
                int x0 = MAX(ax0, bx0);
                int y0 = MAX(ay0, by0);
                int x1 = MIN(ax1, bx1);
                int y1 = MIN(ay1, by1);
                if (y1 - y0 <= 32000) {         /* any taller and the builder would have made it in more than one band */
                    return CdCreateRectRegion(x0, y0, x1 - x0, y1 - y0);
                }
            }
        }
    }

    /*
     * Everything that owns memory, or that the failure path needs, is declared
     * and set up front, so that `goto fail` is safe from anywhere below. (The
     * span buffers are put back to their own storage when they're freed, so
     * the failure path never double frees.)
     */
    struct span_buffer y_edge_buf;
    struct span_buffer a_span_buf;
    struct span_buffer b_span_buf;
    struct span_buffer out_span_buf;
    CdInitSpanBuffer(&y_edge_buf);
    CdInitSpanBuffer(&a_span_buf);
    CdInitSpanBuffer(&b_span_buf);
    CdInitSpanBuffer(&out_span_buf);
    struct region_build_context build_context = {0};
    struct region out_rgn = {0};

    /* Backing storage for the iteration contexts. See CdCreateIterationContext. */
    uint8_t a_small_mode[16];
    uint8_t b_small_mode[16];
    struct region_iteration_context a_ctxt;
    struct region_iteration_context b_ctxt;

    /* 
     * Get, in order, all the Y edges across both regions where something 
     * 'happens'. We do this by merging in the lowest values we see into 
     * the list.
     */
    int num_edges = 0;
    if (!CdReserveSpanBuffer(&y_edge_buf, a_num_bands + b_num_bands + 4, 0)) {
        goto fail;
    }

    a_ctxt = CdCreateIterationContext(&a, a_small_mode);
    b_ctxt = CdCreateIterationContext(&b, b_small_mode);

    int16_t a_edges_buffer[2];
    int16_t b_edges_buffer[2];
    int num_a_edges_buffer = 0;
    int num_b_edges_buffer = 0;

    int previous_written = INT16_MIN - 1;

    while (!a_ctxt.done || !b_ctxt.done) {
        if (num_edges + 2 >= y_edge_buf.capacity) {
            if (!CdReserveSpanBuffer(&y_edge_buf, y_edge_buf.capacity * 2, num_edges)) {
                goto fail;
            }
        }

        if (num_a_edges_buffer == 0 && !a_ctxt.done) {
            int16_t probe[2];
            int a_consumed = CdIterateRegionCoroutine(a, 0, probe, &a_ctxt, CdRegionCombinationEdgeCallback, NULL);
            if (a_consumed == 2) {
                num_a_edges_buffer = 2;
                memcpy(a_edges_buffer, probe, sizeof(a_edges_buffer));
            }
        }
        if (num_b_edges_buffer == 0 && !b_ctxt.done) {
            // here's the plan. (?)
            // if we detect that Y axis is negated, we'll basically swap 
            // out `CdRegionCombinationEdgeCallback` for another thunk callback
            // and we'll, before this loop even starts, go through all of `b`
            // using the 'normal' routine to copy it into an allocated buffer.
            // we'll then invert that buffer, and then the thunk routine can
            // just the buffer data instead of the data from the actual coroutine 
            
            int16_t probe[2];
            int b_consumed = CdIterateRegionCoroutine(b, 0, probe, &b_ctxt, CdRegionCombinationEdgeCallback, NULL);
            if (b_consumed == 2) {
                num_b_edges_buffer = 2;
                memcpy(b_edges_buffer, probe, sizeof(b_edges_buffer));
            }
        }

        if (num_a_edges_buffer == 0 && num_b_edges_buffer == 0) {
            break;
        }

        /*
         * Nothing that is in only one of them can be in an intersection, so once one is used up (all of its edges
         * are in the list, so the last one is where its last band ends) the other's edges, which can only be from
         * its bands that come after, aren't needed.
         */
        if (mode == REGION_COMBINE_INTERSECT
            && ((a_ctxt.done && num_a_edges_buffer == 0) || (b_ctxt.done && num_b_edges_buffer == 0))) {
            break;
        }

        bool choose_b;
        if      (num_a_edges_buffer == 0) choose_b = true;
        else if (num_b_edges_buffer == 0) choose_b = false;
        else {
            choose_b = b_edges_buffer[0] < a_edges_buffer[0];
        }

        if (choose_b) {
            num_b_edges_buffer--;
            if (b_edges_buffer[0] > previous_written) {
                y_edge_buf.data[num_edges++] = b_edges_buffer[0];
                previous_written = b_edges_buffer[0];
            }
            b_edges_buffer[0] = b_edges_buffer[1];
        } else {
            num_a_edges_buffer--;
            if (a_edges_buffer[0] > previous_written) {
                y_edge_buf.data[num_edges++] = a_edges_buffer[0];
                previous_written = a_edges_buffer[0];
            }
            a_edges_buffer[0] = a_edges_buffer[1];
        }
    }

    a_ctxt = CdCreateIterationContext(&a, a_small_mode);
    b_ctxt = CdCreateIterationContext(&b, b_small_mode);

    /* 
     * For each adjacent pair of Y edges, find the corresponding band in both
     * the A region and the B region, if present. Then we merge them and add
     * them to the output region.
     */

    int16_t* y_edges = y_edge_buf.data;
    if (CdBuildNewRegion(&out_rgn, y_edges[0], &build_context) != 0) {
        goto fail;
    }

    /* 
     * Clear off the initial band callbacks, we don't need them. The y0, y1
     * values from this are used though in the initial loading of x values.
     */
    CdIterateRegionCoroutine(a, 0, NULL, &a_ctxt, CdNopCallback, NULL);
    CdIterateRegionCoroutine(b, 0, NULL, &b_ctxt, CdNopCallback, NULL);

    /*
     * These represent the ranges in which the stored (x0, x1) data corresponds.
     */
    int a_y0 = INT16_MIN - 1;
    int a_y1 = INT16_MIN - 1;
    int b_y0 = INT16_MIN - 1;
    int b_y1 = INT16_MIN - 1;

    int num_a_x_spans = 0;
    int num_b_x_spans = 0;
    int16_t* a_x_points = a_span_buf.data;
    int16_t* b_x_points = b_span_buf.data;

    for (int j = 0; j < num_edges - 1; ++j) {
        int16_t y0 = y_edges[j];
        int16_t y1 = y_edges[j + 1];

        while (!a_ctxt.done && a_y1 <= y0) {
            /*
             * This is the y0,y1 of the rects we're reading in. It comes either
             * from the initial priming of the pump, or from the previous
             * loop iteration. 
             */
            a_y0 = a_ctxt.y0 + a_trans_y;
            a_y1 = a_ctxt.y1 + a_trans_y;
            num_a_x_spans = 0;
            if (!CdReserveSpanBuffer(&a_span_buf, a_ctxt.num_spans * 2, 0)) {
                goto fail;
            }
            a_x_points = a_span_buf.data;

            while (true) {
                /* 
                 * Read the rectangles for the current band into an array.
                 * Stop when we see the next band. The YieldCallback doesn't 
                 * modify the return value, but the CdRectCallback does.
                 */
                int16_t x[2];
                int retv = CdIterateRegionCoroutine(
                    a, 0, (void*) x, &a_ctxt, CdNopCallback, CdRectCallback
                );
                if (retv == 0) {
                    /* This was a new band being seen. */
                    break;
                } else {
                    a_x_points[num_a_x_spans * 2 + 0] = x[0];
                    a_x_points[num_a_x_spans * 2 + 1] = x[1];
                    num_a_x_spans++;
                }
            }
        }
        while (!b_ctxt.done && b_y1 <= y0) {
            b_y0 = b_ctxt.y0 + b_trans_y;
            b_y1 = b_ctxt.y1 + b_trans_y;
            num_b_x_spans = 0;
            if (!CdReserveSpanBuffer(&b_span_buf, b_ctxt.num_spans * 2, 0)) {
                goto fail;
            }
            b_x_points = b_span_buf.data;

            while (true) {
                int16_t x[2];
                int retv = CdIterateRegionCoroutine(
                    b, 0, (void*) x, &b_ctxt, CdNopCallback, CdRectCallback
                );
                if (retv == 0) {
                    break;
                } else {
                    b_x_points[num_b_x_spans * 2 + 0] = x[0];
                    b_x_points[num_b_x_spans * 2 + 1] = x[1];
                    num_b_x_spans++;
                }
            }
        }

        /* 
         * Check if there's actually data there in this (y0, y1).
         */
        bool a_has_data = y0 >= a_y0 && y0 < a_y1 && !(a_ctxt.i == 0 && a_ctxt.done);
        bool b_has_data = y0 >= b_y0 && y0 < b_y1 && !(b_ctxt.i == 0 && b_ctxt.done);

        /* 
         * We now have the information we need to figure out what the combined
         * spans are.
         */

        int a_idx = 0;
        int b_idx = 0;
        int a_limit = a_has_data ? num_a_x_spans * 2 : 0;
        int b_limit = b_has_data ? num_b_x_spans * 2 : 0;

        /*
         * The +1 matters: when neither region has data in this slice (a gap
         * between bands) a_limit + b_limit is 0, and AllocHeap(0) gives NULL,
         * which we'd now mistake for running out of memory.
         */
        if (!CdReserveSpanBuffer(&out_span_buf, a_limit + b_limit + 1, 0)) {
            goto fail;
        }
        int16_t* out_spans = out_span_buf.data;

        int out_count = 0;
        bool active_a = false;
        bool active_b = false;
        bool in_span = false;
        
        while (a_idx < a_limit || b_idx < b_limit) {
            int16_t cur_x;
            
            if (a_idx < a_limit && (b_idx >= b_limit || a_x_points[a_idx] < b_x_points[b_idx])) {
                cur_x = a_x_points[a_idx++];
                active_a = !active_a;

            } else if (b_idx < b_limit && (a_idx >= a_limit || b_x_points[b_idx] < a_x_points[a_idx])) {
                cur_x = b_x_points[b_idx++];
                active_b = !active_b;

            } else {
                cur_x = a_x_points[a_idx++];
                active_a = !active_a;
                cur_x = b_x_points[b_idx++]; 
                active_b = !active_b;
            }

            bool should_be_active = CdCheckRegionCondition(mode, active_a, active_b);

            if (should_be_active && !in_span) {
                out_spans[out_count++] = cur_x;
                in_span = true;

            } else if (!should_be_active && in_span) {
                if (out_spans[out_count - 1] == cur_x) {
                    out_count--;
                } else {
                    out_spans[out_count++] = cur_x;
                }
                in_span = false;
            }
        }

        for (int i = 0; i < (y1 - y0); ++i) {
            if (CdAddScanline(&out_rgn, &build_context, out_count / 2, out_spans, i != 0) != 0) {
                goto fail;
            }
        }

    }

    CdFreeSpanBuffer(&y_edge_buf);
    CdFreeSpanBuffer(&a_span_buf);
    CdFreeSpanBuffer(&b_span_buf);
    CdFreeSpanBuffer(&out_span_buf);

    if (CdFinishRegion(&out_rgn, &build_context) != 0) {
        goto fail;
    }

    return out_rgn;

fail:
    CdFreeSpanBuffer(&y_edge_buf);
    CdFreeSpanBuffer(&a_span_buf);
    CdFreeSpanBuffer(&b_span_buf);
    CdFreeSpanBuffer(&out_span_buf);
    CdAbortNewRegion(&out_rgn, &build_context);
    return CdBadRegion();
}

int CdIterateRegion(
    struct region rgn, 
    int (*rect_callback)(struct rect r, void* context, int rv, bool* cancel), 
    void* context,
    int init_rv
);

export pageable struct rect CdGetRegionBounds(struct region rgn) {
    /* Bad regions have no bounds, same as empty ones. */
    if (CdIsRegionBad(rgn) || CdIsRegionEmpty(rgn)) {
        struct rect empty = {0};
        return empty;
    }

    /* The builder worked these out as it went, so there is nothing to read. */
    struct region_data* data = rgn.data;
    struct rect r;
    r.x = data->bound_x0 + data->trans_x;
    r.y = data->bound_y0 + data->trans_y;
    r.w = data->bound_x1 - data->bound_x0;
    r.h = data->bound_y1 - data->bound_y0;
    return r;
}

struct region CdEmptyRegion(void) {
    /* The canonical empty region owns no storage at all. */
    struct region rgn;
    rgn.data = NULL;
    rgn.allocated_length = 0;
    rgn.used_length = 0;
    return rgn;
}

export pageable int CdTranslateRegion(struct region* rgn, int offx, int offy) {
    if (rgn == NULL) {
        return EINVAL;
    }

    /* Can't translate a bad region. */
    if (CdIsRegionBad(*rgn)) {
        return ENOMEM;
    }

    /* Translating an empty region is a no-op (and there's no data to write to). */
    if (rgn->data == NULL) {
        return 0;
    }

    /*
     * The translation is stored in 16 bits, so a sum that doesn't fit would silently wrap round and move the region
     * somewhere unrelated. The offsets are range checked first so the additions below can't overflow either.
     */
    if (offx < -65535 || offx > 65535 || offy < -65535 || offy > 65535) {
        return EINVAL;
    }
    struct region_data* data = rgn->data;
    int new_x = data->trans_x + offx;
    int new_y = data->trans_y + offy;
    if (new_x < INT16_MIN || new_x > INT16_MAX || new_y < INT16_MIN || new_y > INT16_MAX) {
        return EINVAL;
    }
    data->trans_x = (int16_t) new_x;
    data->trans_y = (int16_t) new_y;
    return 0;
}

export struct region CdCreateRectRegion(int x, int y, int width, int height) {
    /* 
     * This function will bypass CdAddScanline, just because this one needs to be 
     * fast! (And it's easy to write!).
     * 
     * Luckily, all regions must start with their first band in regular mode.
     * So it's not too bad. We also prohibit compact mode on the first line to 
     * make our lives here even easier.
     */

    if (width <= 0 || height <= 0) {
        return CdEmptyRegion();
    }

    struct region rgn;
    rgn.allocated_length = sizeof(struct region_data) + 10;
    rgn.data = AllocHeap(rgn.allocated_length);
    if (rgn.data == NULL) {
        return CdBadRegion();
    }
    rgn.used_length = rgn.allocated_length;

    struct region_data* data = rgn.data;
    data->trans_x = 0;
    data->trans_y = 0;
    data->num_bands = 1;

    data->band_data[0] = 0x80 | 0x40 | 1;      /* regular mode, 1 span */
    data->band_data[1] = 0;                    /* high byte of spans   */

    int16_t y0 = (int16_t) y;
    int16_t y1 = (int16_t) (y + height);
    memcpy(data->band_data + 2, &y0, 2);
    memcpy(data->band_data + 4, &y1, 2);

    int16_t x0 = (int16_t) x;
    int16_t x1 = (int16_t) (x + width);
    memcpy(data->band_data + 6, &x0, 2);
    memcpy(data->band_data + 8, &x1, 2);

    data->bound_x0 = x0;
    data->bound_y0 = y0;
    data->bound_x1 = x1;
    data->bound_y1 = y1;

    return rgn;
}

export struct region CdEverythingRegion(void) {
    return CdCreateRectRegion(INT16_MIN, INT16_MIN, 65535, 65535);
}

/*
 * Returns 0 on success. On failure (ENOMEM) `*a` is left untouched and still valid.
 */
export int CdGetRegionCombinationInPlace(int mode, struct region* a, struct region b) {
    struct region c = CdGetRegionCombination(mode, *a, b);
    if (CdIsRegionBad(c)) {
        return ENOMEM;
    }

    CdFreeRegion(*a);
    *a = c;
    return 0;
}
