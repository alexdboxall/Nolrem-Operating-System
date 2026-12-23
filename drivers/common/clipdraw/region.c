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
    ctxt->current_points = NULL;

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

    return 0;
}

/*
 * Throws away a half-built region: call this if CdAddScanline or CdFinishRegion
 * fails (or if you decide to give up on a build for any other reason). Frees
 * everything the builder owns and leaves `rgn` as NULL/0. Safe to call on a
 * builder whose CdBuildNewRegion failed.
 */
void CdAbortNewRegion(struct region* rgn, struct region_build_context* ctxt) {
    if (ctxt->current_points != NULL) {
        FreeHeap(ctxt->current_points);
        ctxt->current_points = NULL;
    }
    if (rgn->data != NULL) {
        FreeHeap(rgn->data);
        rgn->data = NULL;
    }
    rgn->allocated_length = 0;
    rgn->used_length = 0;
}

int CdFinishRegion(struct region* rgn, struct region_build_context* ctxt) {
    int err = CdAddScanline(rgn, ctxt, -1, NULL, false);
    if (err != 0) {
        return err;
    }
    if (rgn->data == NULL) {
        rgn->allocated_length = 0;
        rgn->used_length = 0;
        return 0;
    }
    if (((struct region_data*) rgn->data)->num_bands == 0) {
        FreeHeap(rgn->data);
        rgn->data = NULL;
        rgn->allocated_length = 0;
        rgn->used_length = 0;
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
    
    if (ctxt->current_points == NULL) {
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

        int16_t* new_points = AllocHeap(new_span_bytes);
        if (new_points == NULL) {
            return ENOMEM;
        }

        ctxt->count0x7F = 0;
        ctxt->current_spans = num_spans;
        ctxt->current_points = new_points;
        ctxt->current_height = 1;
        memcpy(ctxt->current_points, x_points, new_span_bytes);
        return 0;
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
     * NULL it straight away, so that if the allocation below fails the builder
     * doesn't hold a dangling pointer (CdAbortNewRegion would double free it).
     */
    FreeHeap(ctxt->current_points);
    ctxt->current_points = NULL;

    /* 
     * Used by CdFinishRegion to flush out the data.
     */
    if (num_spans == -1) {
        return 0;
    }

    /* 
     * Now we mark down the new scanline we're working on.
     */
    // don't allow allocheap(0) - that gives NULL!! and then we go back to
    // 'this is the first scanline'! (which is also why +1: NULL now means OOM)
    int16_t* new_points = AllocHeap(new_span_bytes + 1);
    if (new_points == NULL) {
        return ENOMEM;
    }

    ctxt->current_spans = num_spans;
    ctxt->current_points = new_points;
    ctxt->current_height = 1;
    memcpy(ctxt->current_points, x_points, new_span_bytes);
    return 0;
}

struct region_iteration_context {
    uint8_t* ptr;
    int prev_small_mode_len;
    int16_t prev_y1;

     /* 
     * In small mode, you need to know the values of each of the spans on the 
     * previous scanline. We must store them all here! Luckily there's a limit
     * of 16 spans in small mode!
     */
    int16_t prev_x0[16];
    int16_t prev_x1[16];

    int num_repeats;        // = 0  
    bool used0x7E;          // = false
    int i;                  // = 0
    uint8_t* start_ptr;     
    uint8_t ctrl_byte;
    int num_spans;
    int16_t y0;             // safe to read post- band callback
    int16_t y1;             // safe to read post- band callback
                            // ^^ not translated by the region's own translation (the callbacks are)
    bool compact_spans;
    uint8_t compact_spans_top_byte;
    bool in_repeat_mode;
    int j;
    bool done_band_callback;
    bool done;
    uint8_t* prev_small_mode;       // caller must provide as must be stable memory address across calls
                                    // (we have cx.ptr pointing to within it, so can't be on a local frame
                                    //  to CdIterateRegionCoroutine like it would be if we kept it in cx)
                                    // must be 16 bytes long of memory behind it, and must outlive the
                                    // context. A local array in whoever owns the context is perfect:
                                    // that way creating a context can't fail.
};

static struct region_iteration_context CdCreateIterationContext(struct region* rgn, uint8_t* prev_small_mode_buffer) {
    struct region_iteration_context ctxt;
    ctxt.num_repeats = 0;
    ctxt.used0x7E = false;
    ctxt.i = 0;
    ctxt.j = 0;
    ctxt.done = false;
    ctxt.done_band_callback = false;
    ctxt.prev_small_mode = prev_small_mode_buffer;
    /* Empty regions have NULL data; the coroutine marks those as done straight away. */
    ctxt.ptr = rgn->data != NULL ? ((struct region_data*) rgn->data)->band_data : NULL;
    return ctxt;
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

    struct region new_rgn = rgn;
    new_rgn.data = AllocHeap(rgn.allocated_length);
    if (new_rgn.data == NULL) {
        return CdBadRegion();
    }
    memcpy(new_rgn.data, rgn.data, rgn.allocated_length);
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

static bool CdCheckRegionCondition(int mode, bool a, bool b) {
    switch (mode) {
        case REGION_COMBINE_INTERSECT:  return a && b;
        case REGION_COMBINE_UNION:      return a || b;
        case REGION_COMBINE_XOR:        return a ^ b;
        case REGION_COMBINE_DIFFERENCE: return a && !b;
        default: return false;
    }
}

/* Whether the region's origin is anywhere but (0, 0), ie. it holds a translation that its bands don't include. */
static bool CdHasTranslation(struct region rgn) {
    if (CdIsRegionEmpty(rgn)) {
        return false;
    }
    struct region_data* data = rgn.data;
    return data->trans_x != 0 || data->trans_y != 0;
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
     * Everything that owns memory, or that the failure path needs, is declared
     * and NULL-initialised up front, so that `goto fail` is safe from anywhere
     * below. (Pointers are set back to NULL after being freed on the normal
     * path, so that the failure path never double frees.)
     */
    int16_t* y_edges = NULL;
    int16_t* a_x_points = NULL;
    int16_t* b_x_points = NULL;
    int16_t* out_spans = NULL;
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
    int allocated = MAX(a_num_bands, b_num_bands) + 8;
    int num_edges = 0;
    y_edges = AllocHeap(allocated * sizeof(int16_t));
    if (y_edges == NULL) {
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
        while (num_edges + 2 >= allocated) {
            int new_allocated = allocated * 2;
            int16_t* grown = ReallocHeap(y_edges, new_allocated * sizeof(int16_t));
            if (grown == NULL) {
                goto fail;      /* y_edges is still the old, valid block */
            }
            y_edges = grown;
            allocated = new_allocated;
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

        bool choose_b;
        if      (num_a_edges_buffer == 0) choose_b = true;
        else if (num_b_edges_buffer == 0) choose_b = false;
        else {
            choose_b = b_edges_buffer[0] < a_edges_buffer[0];
        }

        if (choose_b) {
            num_b_edges_buffer--;
            if (b_edges_buffer[0] > previous_written) {
                y_edges[num_edges++] = b_edges_buffer[0];
                previous_written = b_edges_buffer[0];
            }
            b_edges_buffer[0] = b_edges_buffer[1];
        } else {
            num_a_edges_buffer--;
            if (a_edges_buffer[0] > previous_written) {
                y_edges[num_edges++] = a_edges_buffer[0];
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
            if (a_x_points != NULL) {
                FreeHeap(a_x_points);
                a_x_points = NULL;
            }
            a_x_points = AllocHeap(a_ctxt.num_spans * 2 * sizeof(int16_t));
            if (a_x_points == NULL) {
                goto fail;
            }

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
            if (b_x_points != NULL) {
                FreeHeap(b_x_points);
                b_x_points = NULL;
            }
            b_x_points = AllocHeap(b_ctxt.num_spans * 2 * sizeof(int16_t));
            if (b_x_points == NULL) {
                goto fail;
            }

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
        out_spans = AllocHeap(sizeof(int16_t) * (a_limit + b_limit + 1));
        if (out_spans == NULL) {
            goto fail;
        }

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

        FreeHeap(out_spans);
        out_spans = NULL;
    }

    FreeHeap(y_edges);
    y_edges = NULL;

    if (a_x_points != NULL) {
        FreeHeap(a_x_points);
        a_x_points = NULL;
    }
    if (b_x_points != NULL) {
        FreeHeap(b_x_points);
        b_x_points = NULL;
    }

    if (CdFinishRegion(&out_rgn, &build_context) != 0) {
        goto fail;
    }

    return out_rgn;

fail:
    if (y_edges != NULL)    FreeHeap(y_edges);
    if (a_x_points != NULL) FreeHeap(a_x_points);
    if (b_x_points != NULL) FreeHeap(b_x_points);
    if (out_spans != NULL)  FreeHeap(out_spans);
    CdAbortNewRegion(&out_rgn, &build_context);
    return CdBadRegion();
}

int CdIterateRegion(
    struct region rgn, 
    int (*rect_callback)(struct rect r, void* context, int rv, bool* cancel), 
    void* context,
    int init_rv
);

indirect static pageable int CdGetRegionBoundsCallback(struct rect r, void* ctxt, int rv, bool* cancel) {
    // We treat `w` as x2 and `h` as y2.
    struct rect* bound_rect = ctxt;
    if (r.y < bound_rect->y) {
        bound_rect->y = r.y;
    }
    if (r.x < bound_rect->x) {
        bound_rect->x = r.x;
    }
    if (r.x + r.w > bound_rect->w) {
        bound_rect->w = r.x + r.w;
    }
    if (r.y + r.h > bound_rect->h) {
        bound_rect->h = r.y + r.h;
    }
    *cancel = false;
    return rv;
}

export pageable struct rect CdGetRegionBounds(struct region rgn) {
    /* Bad regions have no bounds, same as empty ones. */
    if (CdIsRegionBad(rgn) || CdIsRegionEmpty(rgn)) {
        struct rect empty = {0};
        return empty;
    }

    // We treat `w` as x2 and `h` as y2.
    struct rect r;
    r.x = INT16_MAX;
    r.y = INT16_MAX;
    r.w = INT16_MIN;
    r.h = INT16_MIN;
    CdIterateRegion(rgn, CdGetRegionBoundsCallback, &r, 0);

    // Correct the w/h from x2/y2
    r.w -= r.x;
    r.h -= r.y;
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
        if (done < count && bc->current_points != NULL) {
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
