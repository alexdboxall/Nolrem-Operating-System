#include <CLIPDRAW/font/font_structures.h>
#include <errno.h>
#include <string.h>
#include <obj.h>
#include <log.h>
#include <thread.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>
#include <CLIPDRAW/gfx_driver.h>

/*
 * Drawing a line of text.
 *
 * Calling the driver once per glyph is slow (each call is a latch/mask dance for the VGA, a spinlock round trip
 * and a mouse-hide check for everything), and clipping to a complicated region a glyph at a time is worse. So the
 * line is rendered a *window* at a time into a small fixed buffer on the stack, with the clip region applied to
 * the buffer, and the window is handed to the driver's draw_glyph in one go.
 *
 * A window is a column-major 1bpp bitmap, in the format draw_glyph wants: strips of 8 columns, each strip being
 * `nb` bytes (one per row), leftmost pixel in bit 7. It is `nb` rows tall and `ns` strips wide with
 * ns * nb <= TEXT_BUF_BYTES. For a 14 row font and 256 bytes that's 18 strips, so 144 pixels per driver call.
 * Longer lines just use more windows, left to right.
 *
 * A very tall font doesn't get a window 1 strip wide (that would be the old glyph-at-a-time cost again, or worse),
 * nor does it need a heap allocation: the line is cut into horizontal bands of at most TEXT_MAX_BAND_ROWS rows,
 * and each band is drawn as above. Only the rows of each glyph a band needs are read from the font file. So the
 * buffer never grows and no band is ever narrower than TEXT_MIN_STRIPS * 8 pixels. (Short fonts, which are
 * nearly all of them, are one band.)
 *
 * The clip region is applied by building a second bitmap of the same shape, with a 1 for every pixel of the
 * window that is inside the region, and ANDing the two. That's only done if the region is more than one
 * rectangle: if it is one rectangle then the driver's `bound` does the job for free.
 *
 * Nothing here allocates, apart from whatever the region intersection at the start does.
 */

#define TEXT_BUF_BYTES      256
#define TEXT_MIN_STRIPS     4
#define TEXT_MAX_BAND_ROWS  (TEXT_BUF_BYTES / TEXT_MIN_STRIPS)

struct text_job {
    struct dc* dc;
    struct font* fn;
    struct region rgn;              /* what we may draw on: device coordinates, already within the DC's clip */
    bool single_rect;               /* `rgn` is exactly one rectangle, so `bound` is all the clipping needed */
    colour_t colour;

    /* The rectangle the text can appear in (device coordinates): `rgn`'s bounds, the line, and the glyph rows. */
    int cx0, cy0, cx1, cy1;

    /* The band being drawn: rows [band_y, band_y + nb). */
    int band_y;
    int nb;

    /* The window being filled: columns [wx, wx + ns * 8) of the band. */
    bool have_window;
    bool dirty;                     /* has any ink been put in the window */
    int wx;
    int ns;

    uint8_t buf[TEXT_BUF_BYTES];
    uint8_t mask[TEXT_BUF_BYTES];   /* only used if !single_rect */
};

static inline int CdMin(int a, int b) { return a < b ? a : b; }
static inline int CdMax(int a, int b) { return a > b ? a : b; }

indirect static pageable int CdCountRectsCallback(struct rect r, void* ctxt, int rv, bool* cancel) {
    (void) r;
    int* count = ctxt;
    *count += 1;
    *cancel = *count > 1;
    return rv;
}

/* Sets the bits of `mask` for the part of this rectangle that is in the current window. */
indirect static pageable int CdTextMaskCallback(struct rect r, void* ctxt, int rv, bool* cancel) {
    struct text_job* j = ctxt;
    int band_end = j->band_y + j->nb;

    /* Rectangles come out top to bottom, so once one is below the window, they all are. */
    *cancel = r.y >= band_end;
    if (*cancel) {
        return rv;
    }

    int x0 = CdMax(r.x, j->wx);
    int x1 = CdMin(r.x + r.w, CdMin(j->wx + j->ns * 8, j->cx1));
    int y0 = CdMax(r.y, j->band_y);
    int y1 = CdMin(r.y + r.h, band_end);
    if (x0 >= x1 || y0 >= y1) {
        return rv;
    }

    x0 -= j->wx;
    x1 -= j->wx;
    for (int s = x0 >> 3; s <= (x1 - 1) >> 3; ++s) {
        int lo = CdMax(x0, s * 8) - s * 8;          /* first and one-past-last pixel within this strip */
        int hi = CdMin(x1, s * 8 + 8) - s * 8;
        uint8_t bits = (uint8_t) ((0xFF >> lo) & (0xFF << (8 - hi)));
        uint8_t* strip = &j->mask[s * j->nb];
        for (int y = y0; y < y1; ++y) {
            strip[y - j->band_y] |= bits;
        }
    }
    return rv;
}

/* Sends the current window to the driver (if it has anything in it), and closes it. */
static pageable void CdTextFlushWindow(struct text_job* j) {
    if (!j->have_window) {
        return;
    }
    j->have_window = false;
    if (!j->dirty) {
        return;
    }

    int bytes = j->ns * j->nb;
    if (!j->single_rect) {
        memset(j->mask, 0, bytes);
        CdIterateRegion(j->rgn, CdTextMaskCallback, j, 0);
        uint8_t any = 0;
        for (int i = 0; i < bytes; ++i) {
            j->buf[i] &= j->mask[i];
            any |= j->buf[i];
        }
        if (!any) {
            return;
        }
    }

    /* The window is a whole number of strips, but the clip might end partway through the last one. */
    struct rect bound;
    bound.x = j->wx;
    bound.y = j->band_y;
    bound.w = CdMin(j->wx + j->ns * 8, j->cx1) - j->wx;
    bound.h = j->nb;
    CdActualDrawGlyph(j->dc, j->wx, j->band_y, bound, j->colour, j->ns * 8, j->nb, j->buf);
}

/* Opens a window whose left edge is at device column `x` (which must be inside the clip). */
static pageable void CdTextStartWindow(struct text_job* j, int x) {
    int ns = TEXT_BUF_BYTES / j->nb;
    int needed = (j->cx1 - x + 7) >> 3;         /* no point being wider than what's left to draw */
    if (ns > needed) {
        ns = needed;
    }
    j->wx = x;
    j->ns = ns;
    j->have_window = true;
    j->dirty = false;
    memset(j->buf, 0, ns * j->nb);
}

/*
 * ORs the part of a glyph that falls in the current window and band into it. `gx` is the glyph's left edge on the
 * screen and `first_row` is the row of the glyph that the band starts at.
 */
static pageable int CdTextBlitGlyph(struct text_job* j, const struct glyph_data* gd, int gx, int first_row) {
    uint8_t rows[TEXT_MAX_BAND_ROWS];
    int strips = (gd->width_px + 7) >> 3;
    int window_w = j->ns * 8;

    for (int s = 0; s < strips; ++s) {
        int x0 = gx + s * 8 - j->wx;            /* where this strip starts in the window; can be negative */
        if (x0 >= window_w) {
            break;
        }
        if (x0 <= -8) {
            continue;
        }

        int err = CdCopyOutGlyphRows(j->fn, gd, s, first_row, j->nb, rows);
        if (err != 0) {
            return err;
        }

        int q = x0 >> 3;                        /* the window strip that gets the left part of this one... */
        int shift = x0 & 7;                     /* ...shifted right by this much, with the rest in strip q + 1 */
        for (int r = 0; r < j->nb; ++r) {
            uint8_t b = rows[r];
            if (b == 0) {
                continue;
            }
            uint8_t hi = (uint8_t) (b >> shift);
            uint8_t lo = (uint8_t) (b << (8 - shift));
            if (q >= 0 && q < j->ns) {
                j->buf[q * j->nb + r] |= hi;
            }
            if (q + 1 >= 0 && q + 1 < j->ns) {
                j->buf[(q + 1) * j->nb + r] |= lo;
            }
            j->dirty = true;
        }
    }
    return 0;
}

/* Where we are in laying out the line, so that it can be picked up again from an earlier character. */
struct text_pos {
    int n;                      /* characters done */
    int i;                      /* byte index of the next one */
    int pen;                    /* where it would start, relative to the left of the line */
    uint32_t prev;              /* the last character, for kerning */
};

/*
 * Draws one band of the line. `(bx, by)` is the top left of the line on the screen, `taken` the number of
 * characters to draw (which is what CdGetTextLineBounds said fit).
 *
 * Windows go left to right, each sent to the driver once it is full. Glyphs can be wider than their advance
 * though, so the one that runs over the end of a window (and the ones after it, which may well start before it
 * finishes) have to be drawn again at the start of the next window. `carry` is where to pick the layout back up
 * for that: just before the first glyph to go over the end of the window.
 */
static pageable int CdTextDrawBand(struct text_job* j, const char* str, int bx, int by, int taken, int flags, 
    int spacing) {

    bool use_utf8 = !(flags & TEXTLINEOUT_LATIN1);
    bool use_kern = !!(flags & TEXTLINEOUT_USEKERN);
    int first_row = j->band_y - by;

    struct text_pos pos = { 0, 0, 0, 0 };
    struct text_pos carry = pos;
    bool have_carry = false;
    j->have_window = false;

    while (true) {
        bool more = pos.n < taken;
        int gx = 0;
        struct glyph_data gd;
        struct text_pos before = pos;

        if (more) {
            uint32_t c;
            int err = CdDecodeCharacter(&pos.i, &c, str, use_utf8);
            if (err != 0) {
                return err;
            }
            gd = CdGetGlyphUnderlyingData(j->fn, c);
            if (gd.error) {
                return EBFONT;
            }

            /* This has to lay the line out exactly as CdGetTextLineBounds did. */
            int gap = 0;
            if (pos.n > 0) {
                gap = spacing;
                if (use_kern) {
                    gap += CdGetKern(j->fn, pos.prev, c);
                }
            }
            gx = bx + pos.pen + gap;
            pos.pen += gap + (int) gd.advance;
            pos.prev = c;
            pos.n++;

            if (gx >= j->cx1) {
                more = false;                   /* and so is everything after it */
            }
        }

        if (more) {
            if (gd.width_px == 0 || gx + (int) gd.width_px <= j->cx0) {
                continue;                       /* nothing to see, or all to the left of the clip */
            }
            if (!j->have_window) {
                CdTextStartWindow(j, CdMax(gx, j->cx0));
            } else if (gx >= j->wx + j->ns * 8) {
                /* The glyph begins past the window. Send it; the next one starts at the carried glyph if there
                 * was one (it'll come round again), and at this glyph if not. */
                CdTextFlushWindow(j);
                if (have_carry) {
                    int next_wx = j->wx + j->ns * 8;
                    pos = carry;
                    have_carry = false;
                    CdTextStartWindow(j, next_wx);
                    continue;
                }
                CdTextStartWindow(j, gx);
            }

            int err = CdTextBlitGlyph(j, &gd, gx, first_row);
            if (err != 0) {
                return err;
            }
            if (!have_carry && gx + (int) gd.width_px > j->wx + j->ns * 8 && j->wx + j->ns * 8 < j->cx1) {
                have_carry = true;
                carry = before;
            }
            continue;
        }

        /* Out of characters (or off the right of the clip). Finish the window, and the carried glyphs if any. */
        if (!j->have_window) {
            return 0;
        }
        int next_wx = j->wx + j->ns * 8;
        CdTextFlushWindow(j);
        if (!have_carry) {
            return 0;
        }
        pos = carry;
        have_carry = false;
        CdTextStartWindow(j, next_wx);
    }
}

/* TEXTLINEOUT_PAINTBG: `area` (logical coordinates) is painted with the DC's brush first. */
static pageable int CdPaintTextBackground(struct dc* dc, struct region area) {
    struct brush* brush = CdGetGraphicsObject(dc, OBJ_BRUSH);
    int retv = CdPaintRegionWithBrush(dc, area, brush);
    KeDerefObject(brush);
    return retv;
}

/*
 * Draws a line of text in a solid colour. This takes the same arguments as CdGetTextLineBounds (`pt`, `max_width`,
 * `flags`, `chars_drawn` and `interchar_spacing_addon` mean what they do there, and `*chars_drawn` is set even if
 * nothing ends up visible), and lays the line out the same way, by asking it.
 *
 * `clip` is a region, in the same (logical) coordinates as `pt`, that the text is restricted to; it is intersected
 * with the DC's clip region, like for CdPaintRegion. Use CdEverythingRegion() for no extra clipping (it is safe
 * to, unlike with CdPaintRegion on a DC with an origin, because it is cut down to the line first). It is not
 * consumed.
 *
 * `text_colour` is an ARGB colour. Glyph pixels are drawn in it and everything else is left as it was, except
 * with TEXTLINEOUT_PAINTBG, where the line's box is first painted with the brush selected into the DC.
 *
 * Glyph bitmaps start at the top of the line's box (the same place `bounds_out->y` is).
 */
export pageable int CdDrawTextLine(struct dc* dc, struct font* fn, const char* str, struct point pt, int max_width,
    struct region clip, colour_t text_colour, int flags, int* chars_drawn, int interchar_spacing_addon) {

    if (dc == NULL || fn == NULL) {
        return EINVAL;
    }
    int res = KeEnsureKernelStack(2048);
    if (res != 0) {
        return res;
    }

    int dummy;
    if (chars_drawn == NULL) {
        chars_drawn = &dummy;
    }

    struct rect bounds;
    int err = CdGetTextLineBounds(fn, str, pt, max_width, &bounds, flags, chars_drawn, interchar_spacing_addon);
    if (err != 0) {
        return err;
    }
    int taken = *chars_drawn;
    if (str == NULL || taken <= 0 || bounds.w <= 0 || bounds.h <= 0) {
        return 0;
    }

    /*
     * Cut `clip` down to the line's box before doing anything else with it. The box is small, so the translation
     * to the screen below can't overflow the 16 bit coordinates regions use (CdEverythingRegion() reaches both
     * ends of that range, and a DC whose origin isn't 0,0 would push it off the end), and every later step has
     * less to chew on.
     */
    struct region box = CdCreateRectRegionIndirect(bounds);
    struct region limited = CdIntersectRegion(box, clip);
    CdFreeRegion(box);
    if (CdIsRegionBad(limited)) {
        return ENOMEM;
    }
    if (CdIsRegionEmpty(limited)) {
        CdFreeRegion(limited);
        return 0;
    }

    if (flags & TEXTLINEOUT_PAINTBG) {
        err = CdPaintTextBackground(dc, limited);
        if (err != 0) {
            CdFreeRegion(limited);
            return err;
        }
    }
    if ((text_colour >> 24) == 0) {
        CdFreeRegion(limited);
        return 0;
    }

    struct region rgn = CdIntersectWithClipRegion(dc, limited);
    CdFreeRegion(limited);
    if (CdIsRegionBad(rgn)) {
        return ENOMEM;
    }
    if (CdIsRegionEmpty(rgn)) {
        CdFreeRegion(rgn);
        return 0;
    }

    /*
     * The box the text can possibly touch, on the screen. The text is put at the mapped corner, but is at its own
     * size, as the DC's scale (and flips) aren't applied to glyphs (yet); only the clipping is mapped. So with a
     * scale that isn't 1, the box used here (unscaled) and the region (scaled) disagree, and the text is cut to
     * whichever is smaller.
     */
    int bx = bounds.x;
    int by = bounds.y;
    CdLogicalToDevice(dc, &bx, &by);
    struct rect rb = CdGetRegionBounds(rgn);

    struct text_job job;
    job.dc = dc;
    job.fn = fn;
    job.rgn = rgn;
    job.colour = text_colour;
    job.cx0 = CdMax(rb.x, bx);
    job.cy0 = CdMax(rb.y, by);
    job.cx1 = CdMin(rb.x + rb.w, bx + bounds.w);
    job.cy1 = CdMin(CdMin(rb.y + rb.h, by + bounds.h), by + (int) fn->height_px);
    job.have_window = false;
    job.dirty = false;
    job.wx = 0;
    job.ns = 0;
    job.nb = 0;
    job.band_y = 0;

    if (job.cx0 >= job.cx1 || job.cy0 >= job.cy1) {
        CdFreeRegion(rgn);
        return 0;
    }

    int rect_count = 0;
    CdIterateRegion(rgn, CdCountRectsCallback, &rect_count, 0);
    job.single_rect = rect_count == 1;
    for (int y = job.cy0; y < job.cy1 && err == 0; y += job.nb) {
        job.band_y = y;
        job.nb = CdMin(job.cy1 - y, TEXT_MAX_BAND_ROWS);
        err = CdTextDrawBand(&job, str, bx, by, taken, flags, interchar_spacing_addon);
    }

    CdFreeRegion(rgn);
    return err;
}
