#pragma once

#include <CLIPDRAW/api.h>
#include <CLIPDRAW/region_internal.h>
#include <CLIPDRAW/clipdraw_internal.h>
#include <stdint.h>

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

static inline struct region_iteration_context CdCreateIterationContext(struct region* rgn, uint8_t* prev_small_mode_buffer) {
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
