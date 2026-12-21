#include "vesa.h"
#include <CLIPDRAW/api.h>
#include <arch.h>
#include <prof.h>
#include <vmm.h>
#include <vfs.h>
#include <errno.h>
#include <CLIPDRAW/bitmap_generic/bmp.h>

/*
 * Compatible bitmaps are the .bmp files that ClipDraw wants to put on the screen, turned into pixels in the format
 * the screen has (so that drawing one is a copy), and scaled to the size that is wanted.
 *
 * The converted pixels are not kept in memory for good. They are a file backed region of the VMM, with
 * VesaBitmapReload() as what fills in a page of it, so a page is made when it is first touched, and again if it has
 * been thrown out since (which is what happens when memory runs short: 640x480 in 32 bits is more than a megabyte).
 * The source .bmp is mapped the same way and can go too, so nothing in here is memory that can't be given back,
 * except the small index that makes redoing a page of an RLE image cheap.
 *
 * The pixels are rows one after another, with nothing between them, each `width * bytes_pp` bytes, the top row first.
 */

struct vesa_reload_index {
    int num_checkpoints;                // one per PAGE_SIZE of pixels
    bmp_row_checkpoint_t* state;        // [num_checkpoints]
};

struct vesa_bitmap {
    struct vesa_reload_index* reload;   // NULL for a source that isn't RLE (or if it couldn't be allocated)
    uint8_t* pixels;                    // the region that is made a page at a time
    uint8_t* src;                       // the whole .bmp
    size_t src_size;
    int width;                          // after scaling
    int height;
    size_t stride;                      // bytes in a row
    size_t total_len;                   // bytes of pixels
};

/* Freeing the pixels comes first, as the loader still looks at this structure while they go. */
static void VesaFreeBitmapStorage(struct vesa_bitmap* st) {
    if (st == NULL) return;
    if (st->pixels) KeFreeMemory(st->pixels, st->total_len);
    if (st->src)    KeFreeMemory(st->src, st->src_size);
    if (st->reload) {
        if (st->reload->state) FreeHeap(st->reload->state);
        FreeHeap(st->reload);
    }
    FreeHeap(st);
}

/*
 * Nearest neighbour: the source column or row that an output one is taken from. Both sizes are at most
 * MAX_BITMAP_SIDE (checked when the bitmap is made), so this can't overflow, and needs no 64 bit maths.
 */
#define MAX_BITMAP_SIDE     16384

static int VesaSourceCoord(int out_coord, int src_size, int dst_size) {
    return (out_coord * src_size) / dst_size;
}

/*
 * The output rows that come from one source row (so possibly none, when making it smaller, or many, when making it
 * bigger): the inverse of the above, which is what lets a source that can only be read forwards (RLE) be walked
 * one row at a time and still be scaled.
 */
static void VesaOutputRowRange(int logical_row, int src_height, int dst_height, int* lo, int* hi) {
    int l = (logical_row * dst_height + src_height - 1) / src_height;
    int h = ((logical_row + 1) * dst_height + src_height - 1) / src_height - 1;
    if (l < 0) l = 0;
    if (h > dst_height - 1) h = dst_height - 1;
    *lo = l;
    *hi = h;
}

/*
 * RLE is always stored bottom up, so native row N is the one N from the bottom. Given the output rows that are
 * wanted, these are the native rows that make them (and note that the lowest output row needs the highest one).
 */
static void VesaRleNativeRows(int out_lo, int out_hi, int src_height, int dst_height, int* native_lo, int* native_hi) {
    int logical_lo = VesaSourceCoord(out_lo, src_height, dst_height);
    int logical_hi = VesaSourceCoord(out_hi, src_height, dst_height);
    *native_lo = src_height - 1 - logical_hi;
    *native_hi = src_height - 1 - logical_lo;
}

/* The output rows that the pixel bytes [start, end) are in. */
static void VesaRowsOfBytes(const struct vesa_bitmap* st, size_t start, size_t end, int* row_lo, int* row_hi) {
    *row_lo = (int) (start / st->stride);
    *row_hi = (int) ((end - 1) / st->stride);
    if (*row_hi > st->height - 1) *row_hi = st->height - 1;
}

/*
 * Makes the bytes of output row `out_row` that are in [lo, hi) (which are in that row, and counted from the start of
 * all the pixels) from the source row `row_ptr`, and puts them where they belong in `out`, which starts at `base`.
 */
static void VesaBuildRow(const bmp_info_t* info, const uint8_t* row_ptr, const struct vesa_bitmap* st,
                         int out_row, size_t lo, size_t hi, size_t base, uint8_t* out) {
    size_t row_start = (size_t) out_row * st->stride;
    size_t bpp = (size_t) vesa.bytes_pp;

    int cached_col = -1;
    uint32_t cached_raw = 0;

    size_t b = lo;
    while (b < hi) {
        size_t in_row = b - row_start;
        int col = (int) (in_row / bpp);
        size_t byte_in_pixel = in_row % bpp;

        int src_col = VesaSourceCoord(col, info->width, st->width);
        if (src_col != cached_col) {
            uint32_t argb = BmpDecodePixel(row_ptr, src_col, info->bpp, info->palette,
                                           info->r_mask, info->g_mask, info->b_mask);
            cached_raw = VesaPack(argb);
            cached_col = src_col;
        }
        for (; byte_in_pixel < bpp && b < hi; ++byte_in_pixel, ++b) {
            out[b - base] = (uint8_t) (cached_raw >> (8 * byte_in_pixel));
        }
    }
}

/* Same range as VesaBuildRow, for what comes from native source row (that is, in the file's own order). */
static void VesaBuildRowsFromSource(const bmp_info_t* info, const uint8_t* row_ptr, const struct vesa_bitmap* st,
                                    int out_lo, int out_hi, size_t start, size_t end, uint8_t* out) {
    for (int out_row = out_lo; out_row <= out_hi; ++out_row) {
        size_t row_start = (size_t) out_row * st->stride;
        size_t row_end = row_start + st->stride;
        size_t lo = start > row_start ? start : row_start;
        size_t hi = end < row_end ? end : row_end;
        if (lo < hi) {
            VesaBuildRow(info, row_ptr, st, out_row, lo, hi, start, out);
        }
    }
}

/*
 * One pass over the RLE stream, which decodes the rows and nothing else, noting for each page of pixels where in
 * the stream the first row that it needs is. Redoing a page then starts there, and not at the start of the image
 * (which, as RLE is bottom up, is what the top of the picture would need otherwise). Not having one only makes that slower.
 */
static void VesaBuildReloadIndex(struct vesa_bitmap* st, const bmp_info_t* info) {
    int num_pages = (int) ((st->total_len + PAGE_SIZE - 1) / PAGE_SIZE);
    if (num_pages <= 0) return;

    struct vesa_reload_index* reload = AllocHeap(sizeof(*reload));
    if (reload == NULL) return;
    reload->state = AllocHeap(sizeof(bmp_row_checkpoint_t) * (size_t) num_pages);
    if (reload->state == NULL) {
        FreeHeap(reload);
        return;
    }
    /* All zeroes is the very start, which is right for a page that never gets a checkpoint. */
    memset(reload->state, 0, sizeof(bmp_row_checkpoint_t) * (size_t) num_pages);
    reload->num_checkpoints = num_pages;

    int* page_native_lo = AllocHeap(sizeof(int) * (size_t) num_pages);
    if (page_native_lo == NULL) {
        FreeHeap(reload->state);
        FreeHeap(reload);
        return;
    }
    for (int i = 0; i < num_pages; ++i) {
        size_t start = (size_t) i * PAGE_SIZE;
        size_t end = start + PAGE_SIZE;
        if (end > st->total_len) end = st->total_len;
        int row_lo, row_hi, native_lo, native_hi;
        VesaRowsOfBytes(st, start, end, &row_lo, &row_hi);
        VesaRleNativeRows(row_lo, row_hi, info->height, st->height, &native_lo, &native_hi);
        page_native_lo[i] = native_lo;
    }

    bmp_row_cursor_t cursor;
    if (BmpRowCursorInit(info, &cursor) != 0) {
        FreeHeap(page_native_lo);
        FreeHeap(reload->state);
        FreeHeap(reload);
        return;
    }
    for (int native_row = 0; native_row < info->height; ++native_row) {
        /* Before the row is decoded: a checkpoint is the state that the row is about to be read from. */
        for (int i = 0; i < num_pages; ++i) {
            if (page_native_lo[i] == native_row) {
                BmpRowCursorSaveCheckpoint(&cursor, &reload->state[i]);
            }
        }
        if (BmpRowCursorNext(&cursor) == NULL) break;
    }
    BmpRowCursorFree(&cursor);
    FreeHeap(page_native_lo);
    st->reload = reload;
}

/*
 * Fills `out` with bytes [offset, offset + size) of the pixels, from the .bmp at `file_data`. What is past the end of
 * the pixels is zero. It reads the structure and the source, and nothing else that is shared, so pages of one
 * bitmap can be made at the same time.
 */
static void VesaRegenerate(uint8_t* file_data, const struct vesa_bitmap* st, size_t offset, size_t size, uint8_t* out) {
    memset(out, 0, size);
    if (file_data == NULL || size == 0 || offset >= st->total_len) {
        return;
    }
    size_t end = offset + size;
    if (end > st->total_len) end = st->total_len;

    bmp_info_t info;
    if (BmpParse(file_data, &info) != 0) {
        return;
    }
    int out_lo, out_hi;
    VesaRowsOfBytes(st, offset, end, &out_lo, &out_hi);

    bool is_rle = info.compression == BMP_COMPRESSION_RLE8 || info.compression == BMP_COMPRESSION_RLE4;
    if (!is_rle) {
        /* Anything can be read directly, so each output row picks its own source row. */
        for (int out_row = out_lo; out_row <= out_hi; ++out_row) {
            int logical = VesaSourceCoord(out_row, info.height, st->height);
            int native = info.top_down ? logical : (info.height - 1 - logical);
            const uint8_t* row_ptr = info.pixels + (size_t) native * (size_t) info.row_stride;
            VesaBuildRowsFromSource(&info, row_ptr, st, out_row, out_row, offset, end, out);
        }
        return;
    }

    /* RLE: forwards from the nearest checkpoint that isn't past what is needed. */
    int native_lo, native_hi;
    VesaRleNativeRows(out_lo, out_hi, info.height, st->height, &native_lo, &native_hi);

    const bmp_row_checkpoint_t* best = NULL;
    if (st->reload != NULL) {
        for (int i = 0; i < st->reload->num_checkpoints; ++i) {
            const bmp_row_checkpoint_t* c = &st->reload->state[i];
            if (c->next_row <= native_lo && (best == NULL || c->next_row > best->next_row)) {
                best = c;
            }
        }
    }

    bmp_row_cursor_t cursor;
    int start_row = 0;
    if (best != NULL) {
        if (BmpRowCursorResume(&info, best, &cursor) != 0) return;
        start_row = best->next_row;
    } else {
        if (BmpRowCursorInit(&info, &cursor) != 0) return;
    }

    for (int native_row = start_row; native_row <= native_hi; ++native_row) {
        const uint8_t* row_ptr = BmpRowCursorNext(&cursor);
        if (row_ptr == NULL) break;
        if (native_row < native_lo) continue;       /* only read to get the stream to where it needs to be */

        int logical_row = info.height - 1 - native_row;
        int row_min, row_max;
        VesaOutputRowRange(logical_row, info.height, st->height, &row_min, &row_max);
        if (row_min < out_lo) row_min = out_lo;
        if (row_max > out_hi) row_max = out_hi;
        if (row_min <= row_max) {
            VesaBuildRowsFromSource(&info, row_ptr, st, row_min, row_max, offset, end, out);
        }
    }
    BmpRowCursorFree(&cursor);
}

/*
 * The VMM's way of filling a page of the pixels, when it is touched for the first time or after it was discarded.
 * It may block, and may fault itself (reading the source does). `frame` has whatever was in it, so all of the page is
 * written. Which page it is comes from the VMM: the region has file offset 0, so it is the offset into the pixels.
 */
indirect static int VesaBitmapReload(size_t frame, struct virt_loader* vr, struct page_origin* po) {
    struct vesa_bitmap* st = vr->context_p;
    if (st == NULL || !po->is_file) {
        return EINVAL;
    }
    PROF(vgabmp_b, po->file_offset, 0);

    size_t offset = po->file_offset;
    size_t size = 0;
    if (offset < st->total_len) {
        size = st->total_len - offset;
        if (size > PAGE_SIZE) size = PAGE_SIZE;
    }

    uint8_t* out = VmmMapFrame(frame);
    if (out == NULL) {
        return ENOMEM;
    }
    memset(out, 0, PAGE_SIZE);
    VesaRegenerate(st->src, st, offset, size, out);
    VmmUnmapFrame(out);

    PROF(vgabmp_e, offset, 0);
    return 0;
}

/*
 * Sets a bitmap up, but makes none of its pixels: that is all done when they are wanted. `file` is the open .bmp (the
 * VMM keeps hold of it for as long as it is needed). A target size of -1 is the .bmp's own, in that direction.
 */
indirect struct compat_bitmap* VesaCreateCompatibleBitmap(struct graphics_driver*, struct file* file, int target_w, int target_h) {
    if (file == NULL || file->node->stat.st_size <= 0) {
        return NULL;
    }
    size_t src_size = (size_t) file->node->stat.st_size;

    uint8_t* src = KeAllocFileMemory(file, 0, src_size, 0, NULL);
    if (src == NULL) {
        return NULL;
    }
    bmp_info_t info;
    if (BmpParse(src, &info) != 0) {
        KeFreeMemory(src, src_size);
        return NULL;
    }

    int width = target_w == -1 ? info.width : target_w;
    int height = target_h == -1 ? info.height : target_h;
    if (width <= 0 || height <= 0 || width > MAX_BITMAP_SIDE || height > MAX_BITMAP_SIDE
        || info.width > MAX_BITMAP_SIDE || info.height > MAX_BITMAP_SIDE) {
        KeFreeMemory(src, src_size);
        return NULL;
    }

    struct compat_bitmap* bmp = AllocHeap(sizeof(*bmp));
    if (bmp == NULL) {
        KeFreeMemory(src, src_size);
        return NULL;
    }
    struct vesa_bitmap* st = AllocHeap(sizeof(*st));
    if (st == NULL) {
        FreeHeap(bmp);
        KeFreeMemory(src, src_size);
        return NULL;
    }
    st->reload = NULL;
    st->pixels = NULL;
    st->src = src;                  /* the structure owns it from here */
    st->src_size = src_size;
    st->width = width;
    st->height = height;
    st->stride = (size_t) width * (size_t) vesa.bytes_pp;
    st->total_len = st->stride * (size_t) height;

    if (info.compression == BMP_COMPRESSION_RLE8 || info.compression == BMP_COMPRESSION_RLE4) {
        VesaBuildReloadIndex(st, &info);
    }

    struct virt_loader loader;
    loader.reload_func = VesaBitmapReload;
    loader.unmap_func = NULL;
    loader.context_s = sizeof(*st);
    loader.context_p = st;

    st->pixels = KeAllocFileMemory(file, 0, st->total_len, 0, &loader);
    if (st->pixels == NULL) {
        VesaFreeBitmapStorage(st);
        FreeHeap(bmp);
        return NULL;
    }

    bmp->width = width;
    bmp->height = height;
    bmp->len = st->total_len;
    bmp->data = (uint8_t*) st;
    return bmp;
}

/*
 * How much of a bitmap is made resident, and held there, at a time while drawing it. While it is, the video lock is
 * held and interrupts are off, so this is also how long they are for. Wired pages can't be discarded, so on a small
 * machine this has to be a small part of the whole.
 */
#define VESA_BLIT_BAND_BYTES    (16 * PAGE_SIZE)

indirect void VesaBitmapBlit(struct graphics_driver*, struct compat_bitmap* bmp, struct rect src, struct point dest) {
    if (bmp == NULL || bmp->data == NULL) return;
    struct vesa_bitmap* st = (void*) bmp->data;     /* (CreateCompatibleBitmap put it there) */
    if (st->pixels == NULL) return;

    int src_x = src.x, src_y = src.y, w = src.w, h = src.h;
    int dest_x = dest.x, dest_y = dest.y;
    if (w <= 0 || h <= 0) return;

    /* The bitmap's own edges, then the screen's. */
    if (src_x < 0) { w += src_x; dest_x -= src_x; src_x = 0; }
    if (src_y < 0) { h += src_y; dest_y -= src_y; src_y = 0; }
    if (src_x + w > bmp->width)  w = bmp->width - src_x;
    if (src_y + h > bmp->height) h = bmp->height - src_y;
    if (dest_x < 0) { w += dest_x; src_x -= dest_x; dest_x = 0; }
    if (dest_y < 0) { h += dest_y; src_y -= dest_y; dest_y = 0; }
    if (dest_x + w > vesa.width)  w = vesa.width - dest_x;
    if (dest_y + h > vesa.height) h = vesa.height - dest_y;
    if (w <= 0 || h <= 0) return;

    size_t bpp = (size_t) vesa.bytes_pp;
    size_t row_bytes = (size_t) w * bpp;
    int band_rows = (int) (VESA_BLIT_BAND_BYTES / st->stride);
    if (band_rows < 1) band_rows = 1;

    for (int done = 0; done < h; done += band_rows) {
        int rows = h - done < band_rows ? h - done : band_rows;
        int sy = src_y + done;
        int dy = dest_y + done;

        /* In memory, and kept there, before the video lock and the screen are touched: making a page can run any
         * amount of other code. From the start of the first row to the end of the last. */
        uint8_t* first = st->pixels + (size_t) sy * st->stride + (size_t) src_x * bpp;
        size_t span = (size_t) (rows - 1) * st->stride + row_bytes;
        if (KeWireVirt(first, span) != 0) {
            return;             /* could not make the pixels resident: nothing more is drawn */
        }

        CdStartVideoUpdate(dest_x, dy, dest_x + w, dy + rows);
        const uint8_t* from = first;
        volatile uint8_t* to = VesaPixelAddress(dest_x, dy);
        for (int r = 0; r < rows; ++r) {
            VesaCopyBytes(to, from, row_bytes);
            from += st->stride;
            to += vesa.pitch;
        }
        CdEndVideoUpdate(dest_x, dy, dest_x + w, dy + rows);

        KeUnwireVirt(first, span);
    }
}
