#include <CLIPDRAW/font/font_structures.h>
#include <heap.h>
#include <errno.h>
#include <string.h>
#include <omf.h>
#include <utf8.h>
#include <CLIPDRAW/api.h>
#include <CLIPDRAW/clipdraw_internal.h>

/*
 * A typeface's file is the same for everyone and never changes, so it can be read by any number of threads at once. What
 * isn't shared is where each is reading: every function here that reads the file makes its own cursor (an omf_cursor, on
 * its stack), and the static ones that it calls are given it. Nothing is locked. Positions that are given to callers (glyph_data.absolute_offset_to_bitmap) are
 * positions in the file, not a cursor, so whoever gets one can use it from its own cursor.
 */

export pageable struct typeface* CdOpenTypeface(const char* file) {
    struct typeface* tf = AllocHeap(sizeof(struct typeface));
    if (tf == NULL) {
        return NULL;
    }
    KeInitObject(tf, OBJ_TYPEFACE);

    int res = KeOpenAndMapFile(file, OMF_TRANSPARENT_DECOMPRESS, &tf->omf);
    if (res != 0) {
        FreeHeap(tf);
        return NULL;
    }

    struct omf_cursor cur;
    KeOmfInitCursor(&cur, &tf->omf);
    uint8_t sig1 = KeOmfRead8AndAdvance(&cur);
    uint8_t sig2 = KeOmfRead8AndAdvance(&cur);
    uint8_t sig3 = KeOmfRead8AndAdvance(&cur);
    uint8_t ver  = KeOmfRead8AndAdvance(&cur);
    if (sig1 != 'T' || sig2 != 'Y' || sig3 != 'P' || ver != 0x00) {
        goto fail_after_open;
    }

    tf->num_fonts = KeOmfRead8AndAdvance(&cur);
    if (cur.error || tf->num_fonts == 0) {
        goto fail_after_open;
    }

    return tf;

fail_after_open:
    /* CdCleanupTypeface closes the Omf and frees tf. */
    KeDerefObject(tf);
    return NULL;
}


/*
 * The tallest a font can be once it's been stretched to a size that the typeface doesn't have, in pixels. Any more
 * and a single glyph is a large part of the heap, so a request like that fails to open instead of failing at every draw.
 */
#define FNT_MAX_SCALED_PX   256

/* A length from the file, at the size that the font was asked for. (A font that isn't scaled has scale_to == 0.) */
static pageable uint32_t CdScaleLength(const struct font* fn, uint32_t v) {
    if (fn->scale_to == 0) {
        return v;
    }
    /* At most 0xFFFF * 0xFFFF + 0x7FFF, which fits. */
    return (v * fn->scale_to + fn->scale_from / 2) / fn->scale_from;
}

/* As above, but for a length that is only 0 if it was in the file: ink or an advance doesn't shrink away to nothing. */
static pageable uint16_t CdScaleLengthKeepingNonZero(const struct font* fn, uint32_t v) {
    uint32_t s = CdScaleLength(fn, v);
    if (s == 0 && v != 0) {
        s = 1;
    }
    return s > 0xFFFF ? 0xFFFF : (uint16_t) s;
}

static pageable int CdScaleSignedLength(const struct font* fn, int v) {
    if (fn->scale_to == 0) {
        return v;
    }
    if (v > 0x7FFF) {
        v = 0x7FFF;             /* a corrupt file; keeps the multiplication in range */
    } else if (v < -0x7FFF) {
        v = -0x7FFF;
    }
    return v < 0 ? -(int) CdScaleLength(fn, (uint32_t) -v) : (int) CdScaleLength(fn, (uint32_t) v);
}

/*
 * Sets up `scale_to` and `scale_from` from the size that was asked for and the size of the bitmaps that CdOpenFont got.
 * Returns false if the font can't be used at the size asked for (it would have no height, or be absurdly tall).
 */
static pageable bool CdWorkOutFontScale(struct font* fn) {
    fn->scale_to = 0;
    fn->scale_from = 0;

    uint32_t want = (uint32_t) CdGetFontStylePointsIn20ths(fn->requested_style);
    uint32_t have = (uint32_t) CdGetFontStylePointsIn20ths(fn->underlying_style);
    if (want == 0 || have == 0 || want == have || fn->height_px == 0) {
        return true;
    }

    fn->scale_to = (uint16_t) want;
    fn->scale_from = (uint16_t) have;
    uint32_t height = CdScaleLength(fn, fn->height_px);
    if (height == fn->height_px) {
        /* The sizes differ by less than a row of pixels, so stretching would cost something and change nothing. */
        fn->scale_to = 0;
        fn->scale_from = 0;
        return true;
    }
    return height != 0 && height <= FNT_MAX_SCALED_PX && CdScaleLength(fn, fn->lineheight_px) <= FNT_MAX_SCALED_PX;
}

export pageable int CdGetFontHeightPx(struct font* fn) {
    return (int) CdScaleLength(fn, fn->height_px);
}

export pageable struct font* CdOpenFont(struct typeface* tf, font_style_id style) {
    if (tf == NULL || style == INVALID_FONT_STYLE) {
        return NULL;
    }
    struct font* fn = AllocHeap(sizeof(struct font));
    if (fn == NULL) {
        return NULL;
    }
    KeInitObject(fn, OBJ_FONT);
    KeRefObject(tf);

    fn->tf = tf;
    fn->requested_style = style;
    fn->index = 0;
    fn->underlying_style = CdGetTypefaceClosestStyle(tf, style, &fn->index);

    struct omf_cursor cur;
    KeOmfInitCursor(&cur, &tf->omf);

    /* Both of these are absolute positions in the file, so they are jumps,
     * not advances from wherever the cursor happens to be. */
    KeOmfJump(&cur, 32 + fn->index * 12);
    font_style_id underlying_again = KeOmfRead32AndAdvanceLE(&cur);
    fn->file_offset = KeOmfRead32AndAdvanceLE(&cur);
    fn->font_length = KeOmfRead32AndAdvanceLE(&cur);

    KeOmfJump(&cur, fn->file_offset);
    fn->min_char = KeOmfRead32AndAdvanceLE(&cur);
    fn->num_chars = KeOmfRead32AndAdvanceLE(&cur);
    fn->fixed_width = KeOmfRead16AndAdvanceLE(&cur);
    fn->avg_advance = KeOmfRead16AndAdvanceLE(&cur);
    fn->ascend_px = KeOmfRead16AndAdvanceLE(&cur);
    fn->height_px = KeOmfRead16AndAdvanceLE(&cur);
    fn->lineheight_px = KeOmfRead16AndAdvanceLE(&cur);
    fn->is_large_font = KeOmfRead8AndAdvance(&cur);
    fn->is_32bit_glyph_offsets = KeOmfRead8AndAdvance(&cur);
    fn->gap_table_offset = KeOmfRead32AndAdvanceLE(&cur);
    fn->kern_table_offset = KeOmfRead32AndAdvanceLE(&cur);
    fn->glyph_table_offset = KeOmfRead32AndAdvanceLE(&cur);
    
    if (fn->num_chars > 0xFFFF) {
        fn->codepoint_size = FNT_CODEPOINT_SIZE_32;
    } else if (fn->num_chars > 0xFF) {
        fn->codepoint_size = FNT_CODEPOINT_SIZE_16;
    } else {
        fn->codepoint_size = FNT_CODEPOINT_SIZE_8;
    }

    bool scale_ok = CdWorkOutFontScale(fn);

    /* Now everything's set up, we can destroy if it's invalid (to ensure that
     * everything initialised for the cleanup hander instead of it seeing a
     * partially set up object.) */
    if (fn->underlying_style == INVALID_FONT_STYLE
        || !scale_ok
        || cur.error
        || underlying_again != fn->underlying_style
        || (fn->min_char > 0x10FFFF)    /* above UTF32 range - prevent overflow when adding*/
        || (fn->num_chars > 0x10FFFF)   /* above UTF32 range - prevent overflow when adding*/
    ) {
        KeDerefObject(fn);
        return NULL;
    }

    return fn;
}

/* For the functions below that read with a cursor named `cur`. */
#define ADV_OMF(off, failret)  KeOmfAdvance(&cur, off); if (cur.error) {return failret;} 
#define JUMP_OMF(pos, failret) KeOmfJump(&cur, pos); if (cur.error) {return failret;} 
#define FAIL_ERR(failret)      if (cur.error) {return failret;} 

export pageable int CdGetTypefaceName(struct typeface* tf, char* out_buffer, size_t buffer_len) {
    if (tf == NULL || out_buffer == NULL || buffer_len < 27) {
        return EINVAL;
    }
    struct omf_cursor cur;
    KeOmfInitCursor(&cur, &tf->omf);
    JUMP_OMF(5, EINVAL);
    for (int i = 0; i < 27; ++i) {
        uint8_t c = KeOmfRead8AndAdvance(&cur);
        FAIL_ERR(EINVAL);
        out_buffer[i] = c;
        if (i == 26 && c != 0) {
            /* Not null terminated! */
            return EINVAL;
        }
        if (c == 0) {
            break;
        }
    }
    return 0;
}

export pageable font_style_id CdEnumerateTypefaceStyle(struct typeface* tf, int index) {
    if (tf == NULL || index < 0 || index >= (int)tf->num_fonts) {
        return INVALID_FONT_STYLE;
    }
    struct omf_cursor cur;
    KeOmfInitCursor(&cur, &tf->omf);
    JUMP_OMF(32 + index * 12, INVALID_FONT_STYLE);
    font_style_id val = KeOmfRead32LE(&cur);
    FAIL_ERR(INVALID_FONT_STYLE);
    return val;
}

export pageable font_style_id CdGetTypefaceClosestStyle(struct typeface* tf, font_style_id style, int* best_index) {
    if (best_index != NULL) {
        *best_index = 0;
    }
    if (tf == NULL || tf->num_fonts == 0) {
        return INVALID_FONT_STYLE;
    }

    const int  want_size   = CdGetFontStylePointsIn20ths(style);
    const bool want_bold   = IsFontStyleBold(style);
    const bool want_italic = IsFontStyleItalic(style);

    font_style_id best = INVALID_FONT_STYLE;
    uint32_t best_penalty = UINT32_MAX;

    struct omf_cursor cur;
    KeOmfInitCursor(&cur, &tf->omf);
    JUMP_OMF(32, INVALID_FONT_STYLE);
    for (int i = 0; i < tf->num_fonts; ++i) {
        font_style_id val = KeOmfRead32LE(&cur);
        FAIL_ERR(INVALID_FONT_STYLE);
        /* Entries are 12 bytes (style, file_offset, font_length), so step 
         * over the other two fields to reach the next style. */
        ADV_OMF(12, INVALID_FONT_STYLE);

        /* Size dominates. Prefer larger over smaller, since shrinking
         * a bitmap loses less than stretching it. */
        int size = CdGetFontStylePointsIn20ths(val);
        uint32_t size_penalty = (size >= want_size)
            ? (uint32_t)(size - want_size)
            : (uint32_t)(want_size - size) * 2;

        /* Italic next (emulated italics often look shit), then bold. */
        uint32_t bold_penalty   = (IsFontStyleBold(val)   != want_bold)   ? 1 : 0;
        uint32_t italic_penalty = (IsFontStyleItalic(val) != want_italic) ? 1 : 0;
        uint32_t penalty = (size_penalty << 2) | (italic_penalty << 1) | bold_penalty;

        if (penalty < best_penalty) {
            best_penalty = penalty;
            best = val;
            if (best_index != NULL) {
                *best_index = i;
            }
            if (penalty == 0) {
                return best;
            }
        }
    }

    return best;
}

export pageable bool CdCheckTypefaceForStyle(struct typeface* tf, font_style_id style) {
    font_style_id closest = CdGetTypefaceClosestStyle(tf, style, NULL);
    return closest != INVALID_FONT_STYLE && closest == style;
}

static pageable uint32_t CdReadAndAdvanceCodePointSize(struct font* fn, struct omf_cursor* cur) {
    if (fn->codepoint_size == FNT_CODEPOINT_SIZE_8) {
        return KeOmfRead8AndAdvance(cur);
    } else if (fn->codepoint_size == FNT_CODEPOINT_SIZE_16) {
        return KeOmfRead16AndAdvanceLE(cur);
    } else {
        return KeOmfRead32AndAdvanceLE(cur);
    }
}

/* Same width as CdReadAndAdvanceCodePointSize, but sign-extended. */
static pageable int32_t CdReadAndAdvanceSignedCodePointSize(struct font* fn, struct omf_cursor* cur) {
    if (fn->codepoint_size == FNT_CODEPOINT_SIZE_8) {
        return (int8_t)KeOmfRead8AndAdvance(cur);
    } else if (fn->codepoint_size == FNT_CODEPOINT_SIZE_16) {
        return (int16_t)KeOmfRead16AndAdvanceLE(cur);
    } else {
        return (int32_t)KeOmfRead32AndAdvanceLE(cur);
    }
}

static pageable uint32_t CdGetCodePointSizeInBytes(struct font* fn) {
    if (fn->codepoint_size == FNT_CODEPOINT_SIZE_8) {
        return 1;
    } else if (fn->codepoint_size == FNT_CODEPOINT_SIZE_16) {
        return 2;
    } else {
        return 4;
    }
}

/* Maps a code point to an index into the glyph table, or BAD_GLYPH_CHAR if the
 * font has no glyph for it. */
static pageable uint32_t CdGetGlyphIndex(struct font* fn, struct omf_cursor* cur, uint32_t c) {
    if (c < fn->min_char) {
        return BAD_GLYPH_CHAR;
    }
    c -= fn->min_char;
    if (fn->gap_table_offset != 0) {
        KeOmfJump(cur, fn->file_offset + fn->gap_table_offset);
        uint32_t num_gaps = KeOmfRead32AndAdvanceLE(cur);
        if (cur->error) {
            return BAD_GLYPH_CHAR;
        }
        for (uint32_t i = 0; i < num_gaps; ++i) {
            uint32_t if_this = CdReadAndAdvanceCodePointSize(fn, cur);
            uint32_t then_sub = CdReadAndAdvanceCodePointSize(fn, cur);
            if (cur->error) {
                return BAD_GLYPH_CHAR;
            }
            if (then_sub > if_this) {
                /* Corrupt: the gap would start before the first code point. */
                return BAD_GLYPH_CHAR;
            }
            if (c >= if_this) {
                /* Past this gap: close up the space it leaves. */
                c -= then_sub;
            } else {
                /* Before this gap. If we're inside it, there's no glyph. The
                 * gap occupies [if_this - then_sub, if_this) in the running
                 * value. Entries are sorted, so either way we're done. */
                if (c >= if_this - then_sub) {
                    return BAD_GLYPH_CHAR;
                }
                break;
            }
        }
    }
    if (c >= fn->num_chars) {
        return BAD_GLYPH_CHAR;
    }
    return c;
}

static pageable bool CdAdvanceToGlyphData(struct font* fn, struct omf_cursor* cur, uint32_t c) {
    uint32_t index = CdGetGlyphIndex(fn, cur, c);
    if (index == BAD_GLYPH_CHAR) {
        return false;
    }
    uint32_t table_pos = fn->file_offset + fn->glyph_table_offset;
    KeOmfJump(cur, 
        table_pos + (fn->is_32bit_glyph_offsets ? 4 : 2) * index);

    /* Offsets in the glyph table are relative to the start of the table. */
    uint32_t pos = table_pos;
    if (fn->is_32bit_glyph_offsets) {
        pos += KeOmfRead32LE(cur);
    } else {
        pos += KeOmfRead16LE(cur);
    }
    if (cur->error) {
        return false;
    }
    KeOmfJump(cur, pos);
    return !cur->error;
}

export pageable uint8_t* CdScaleGlyphData(uint8_t* glyph, int old_w, int old_h, int new_w, int new_h) {
    int c, k, dy;

    if (new_w <= 0 || new_h <= 0) {
        return NULL;
    }

    int new_chunks = (new_w + 7) >> 3;
    uint8_t* new_glyph = AllocHeap(new_chunks * new_h);
    if (new_glyph == NULL) {
        return NULL;
    }
    uint8_t* out = new_glyph;

    if (glyph == NULL || old_w <= 0 || old_h <= 0) {
        for (k = new_chunks * new_h; k > 0; k--) *out++ = 0;
        return new_glyph;
    }

    int x_den = new_w << 1;
    int x_q   = (old_w << 1) / x_den;
    int x_r   = (old_w << 1) % x_den;
    int x_sx  = old_w / x_den;
    int x_rem = old_w % x_den;

    int y_den = new_h << 1;
    int y_q   = (old_h << 1) / y_den;
    int y_r   = (old_h << 1) % y_den;
    int y_sy0 = old_h / y_den; 
    int y_rem0 = old_h % y_den;

    for (c = 0; c < new_chunks; c++) {
        uint32_t xo[8];
        uint8_t xs[8]; 
        int n = new_w - (c << 3);
        if (n > 8) n = 8;

        for (k = 0; k < n; k++) {
            xo[k] = (uint32_t)(x_sx >> 3) * (uint32_t)old_h;
            xs[k] = (uint8_t)(7 - (x_sx & 7));
            x_sx  += x_q;
            x_rem += x_r;
            if (x_rem >= x_den) { x_rem -= x_den; x_sx++; }
        }

        int sy = y_sy0, rem = y_rem0, prev_sy = -1;
        uint32_t b = 0;

        for (dy = 0; dy < new_h; dy++) {
            if (sy != prev_sy) { 
                b = 0;
                for (k = 0; k < n; k++) {
                    b = (b << 1) | ((glyph[xo[k] + sy] >> xs[k]) & 1);
                }
                b <<= (8 - n); 
                prev_sy = sy;
            }
            *out++ = (uint8_t) b;

            sy  += y_q;
            rem += y_r;
            if (rem >= y_den) { rem -= y_den; sy++; }
        }
    }

    return new_glyph;
}

export pageable struct font_metrics CdGetTypefaceMetrics(struct font* fn) {
    struct font_metrics retv;
    retv.lineheight_px = CdScaleLengthKeepingNonZero(fn, fn->lineheight_px);
    retv.ascend_px = CdScaleLengthKeepingNonZero(fn, fn->ascend_px);
    return retv;
}

static pageable bool CdIsNeedingBoldEmulation(struct font* fn) {
    return IsFontStyleBold(fn->requested_style) && !IsFontStyleBold(fn->underlying_style);
}

static pageable bool CdIsNeedingItalicEmulation(struct font* fn) {
    return IsFontStyleItalic(fn->requested_style) && !IsFontStyleItalic(fn->underlying_style);
}

/* How far right row `row` (0 is the top of the bitmap) of a faked italic glyph is moved. */
static pageable int CdItalicShift(struct font* fn, int row) {
    return row < (int) fn->ascend_px ? ((int) fn->ascend_px - 1 - row) >> 2 : 0;
}

/* The most any row is moved: how many pixels wider a faked italic glyph is. */
static pageable int CdItalicExtraWidth(struct font* fn) {
    return CdItalicShift(fn, 0);
}

/* Reads rows of a strip exactly as the file has them. */
static pageable int CdReadGlyphRowsFromFile(struct omf_cursor* cur, const struct glyph_data* data, int strip, int first_row, 
    int num_rows, uint8_t* out) {
    /* Always a jump to an absolute position, so it doesn't matter where anything else was reading. */
    KeOmfJump(cur, data->absolute_offset_to_bitmap + (uint32_t) strip * data->height_px + first_row);
    if (cur->error) {
        return EBADF;
    }
    KeOmfCopyOut(cur, out, (size_t) num_rows);
    return cur->error ? EBADF : 0;
}

/*
 * Rows of one strip of the glyph as it looks with bold applied (if it's faked) but not italic. `width` is the
 * glyph's width at that stage: the width in the file, plus 1 if bold is faked. Strips outside the glyph read as
 * blank. Only for when bold and/or italic is faked, as it also hides whatever the file keeps past the right edge
 * of the glyph (italic would shear that into view).
 */
static pageable int CdReadStyledStripRows(struct font* fn, struct omf_cursor* cur, const struct glyph_data* data, int width, int strip, 
    int first_row, int num_rows, uint8_t* out) {

    bool bold = CdIsNeedingBoldEmulation(fn);
    int real_w = bold ? (width > 0 ? width - 1 : 0) : width;
    int real_strips = (real_w + 7) >> 3;
    int strips = (width + 7) >> 3;

    if (strip < 0 || strip >= strips) {
        memset(out, 0, (size_t) num_rows);
        return 0;
    }

    if (strip < real_strips) {
        int err = CdReadGlyphRowsFromFile(cur, data, strip, first_row, num_rows, out);
        if (err != 0) {
            return err;
        }
        uint8_t keep = 0xFF;
        if (strip == real_strips - 1 && (real_w & 7) != 0) {
            keep = (uint8_t) (0xFF << (8 - (real_w & 7)));
        }
        for (int i = 0; i < num_rows; ++i) {
            uint8_t b = out[i] & keep;
            out[i] = bold ? (uint8_t) (b | (b >> 1)) : b;
        }
    } else {
        /* The extra column of a bold glyph whose real width is a multiple of 8: a strip that isn't in the file. */
        memset(out, 0, (size_t) num_rows);
    }

    if (bold && strip > 0) {
        /* The previous strip is always a whole 8 pixels wide, so its bit 0 is the pixel beside this strip's bit 7. */
        uint8_t prev[32];
        for (int done = 0; done < num_rows; done += (int) sizeof(prev)) {
            int n = num_rows - done;
            if (n > (int) sizeof(prev)) {
                n = (int) sizeof(prev);
            }
            int err = CdReadGlyphRowsFromFile(cur, data, strip - 1, first_row + done, n, prev);
            if (err != 0) {
                return err;
            }
            for (int i = 0; i < n; ++i) {
                out[done + i] |= (uint8_t) ((prev[i] & 1) << 7);
            }
        }
    }
    return 0;
}

/*
 * CdCopyOutGlyphRows for the bitmap as it is in the file (with the bold and italic that is faked on top of it).
 * `data` has the file's size in `width_px` and `height_px`, which is the size that CdGetGlyphUnderlyingData gave if
 * the font isn't scaled, and `src_width_px` and `src_height_px` if it is.
 */
static pageable int CdCopyOutFileGlyphRows(struct font* fn, const struct glyph_data* data, int strip, int first_row, int num_rows, uint8_t* out) {
    if (fn == NULL || data == NULL || out == NULL) {
        return EINVAL;
    }
    if (strip < 0 || first_row < 0 || num_rows < 0
        || strip >= ((data->width_px + 7) >> 3)
        || first_row + num_rows > data->height_px) {
        return EINVAL;
    }
    if (num_rows == 0) {
        return 0;
    }

    struct omf_cursor cursor;
    KeOmfInitCursor(&cursor, &fn->tf->omf);
    struct omf_cursor* cur = &cursor;

    bool italic = CdIsNeedingItalicEmulation(fn);
    if (!italic && !CdIsNeedingBoldEmulation(fn)) {
        return CdReadGlyphRowsFromFile(cur, data, strip, first_row, num_rows, out);
    }

    int width = (int) data->width_px - (italic ? CdItalicExtraWidth(fn) : 0);      /* what it is before the shear */
    if (width < 0) {
        width = 0;
    }
    if (!italic) {
        return CdReadStyledStripRows(fn, cur, data, width, strip, first_row, num_rows, out);
    }

    /*
     * Shear. A row that is moved right by d pixels has, in this strip, the pixels that were in columns
     * 8 * strip - d ... 8 * strip + 7 - d: the high bits of the source strip (strip - d / 8) shifted down by d % 8,
     * under the low bits of the strip before that shifted up. d changes by 1 every 4 rows, so a chunk of 32 rows
     * only ever needs a few neighbouring source strips; they are read once per chunk.
     */
    for (int done = 0; done < num_rows; done += 32) {
        int n = num_rows - done;
        if (n > 32) {
            n = 32;
        }
        int row0 = first_row + done;
        int q_hi = CdItalicShift(fn, row0) >> 3;                    /* the top row moves furthest */
        int q_lo = CdItalicShift(fn, row0 + n - 1) >> 3;
        int first_src = strip - q_hi - 1;                           /* source strips first_src ... strip - q_lo */
        int count = q_hi - q_lo + 2;
        if (count > 4) {
            return EINVAL;                                          /* can't be: 32 rows move by at most 8 */
        }

        uint8_t src[4][32];
        for (int k = 0; k < count; ++k) {
            int err = CdReadStyledStripRows(fn, cur, data, width, first_src + k, row0, n, src[k]);
            if (err != 0) {
                return err;
            }
        }
        for (int i = 0; i < n; ++i) {
            int d = CdItalicShift(fn, row0 + i);
            int shift = d & 7;
            uint8_t hi = src[strip - (d >> 3) - first_src][i];
            uint8_t lo = src[strip - (d >> 3) - 1 - first_src][i];
            out[done + i] = shift != 0 ? (uint8_t) ((hi >> shift) | (lo << (8 - shift))) : hi;
        }
    }
    return 0;
}

/* Stretches the whole of a glyph from the file to the size that the font was opened at. The caller frees `*scaled_out`. */
static pageable int CdMakeScaledGlyph(struct font* fn, const struct glyph_data* data, uint8_t** scaled_out) {
    struct glyph_data file_glyph = *data;
    file_glyph.width_px = data->src_width_px;
    file_glyph.height_px = data->src_height_px;

    size_t strip_bytes = file_glyph.height_px;
    int strips = (file_glyph.width_px + 7) >> 3;
    size_t file_bytes = (size_t) strips * strip_bytes;
    if (file_bytes == 0) {
        return EINVAL;
    }

    /* On the heap, not the stack: a tall glyph is a lot more than the 2K that CdDrawTextLine asked KeEnsureKernelStack for. */
    uint8_t* file_bits = AllocHeap(file_bytes);
    if (file_bits == NULL) {
        return ENOMEM;
    }
    for (int s = 0; s < strips; ++s) {
        int err = CdCopyOutFileGlyphRows(fn, &file_glyph, s, 0, (int) strip_bytes, file_bits + (size_t) s * strip_bytes);
        if (err != 0) {
            FreeHeap(file_bits);
            return err;
        }
    }

    uint8_t* scaled = CdScaleGlyphData(file_bits, file_glyph.width_px, file_glyph.height_px, data->width_px, data->height_px);
    FreeHeap(file_bits);
    if (scaled == NULL) {
        return ENOMEM;
    }
    *scaled_out = scaled;
    return 0;
}

/*
 * CdCopyOutGlyphRows when the font is stretching a bitmap of another size. A stretched glyph is the same shape as an
 * unstretched one (strips of `height_px` bytes), so it's the same copy, from the cache if it's there and from a fresh
 * stretch if it isn't. (A character that can't be cached, or that wasn't, is stretched again for each strip of it that
 * is drawn, and for each band; it only costs time, and glyphs that are wide enough for that to matter are rare.)
 */
static pageable int CdCopyOutScaledGlyphRows(struct font* fn, const struct glyph_data* data, int strip, int first_row, int num_rows, uint8_t* out) {
    int cache_index = 0;
    uint8_t* bits = CdGetCacheScaledGlyph(fn, fn->requested_style, data->code_point, &cache_index);
    uint8_t* made = NULL;
    if (bits == NULL) {
        int err = CdMakeScaledGlyph(fn, data, &made);
        if (err != 0) {
            return err;
        }
        bits = made;
    }

    memcpy(out, bits + (size_t) strip * data->height_px + first_row, (size_t) num_rows);

    if (made != NULL) {
        /* The cache copies it (if it wants it), so what we made is ours to free either way. */
        size_t size = (size_t) ((data->width_px + 7) >> 3) * data->height_px;
        CdSuggestAddScaledGlyphToCache(fn, fn->requested_style, data->code_point, made, size);
        FreeHeap(made);
    } else {
        CdReleaseCachedScaledGlyph(cache_index);
    }
    return 0;
}

/*
 * Copies `num_rows` rows, starting at `first_row`, of one 8-pixel-wide column strip of a glyph's bitmap. A
 * glyph bitmap is stored as strips (left to right) of `height_px` bytes each, one byte per row, with the
 * leftmost pixel in bit 7. This lets a caller that only needs part of a (possibly tall) glyph read just that,
 * into a small buffer, rather than the whole bitmap.
 *
 * `data` must be what CdGetGlyphUnderlyingData gave for the glyph, as it says how wide the (maybe faked bold
 * and italic) glyph is. The rows are of the glyph at the size that `data` says, which is the size that the font was
 * opened at, even if the typeface doesn't have a bitmap of that size and the font has stretched another one.
 */
export pageable int CdCopyOutGlyphRows(struct font* fn, const struct glyph_data* data, int strip, int first_row, int num_rows, uint8_t* out) {
    if (fn == NULL || data == NULL || out == NULL) {
        return EINVAL;
    }
    if (fn->scale_to == 0) {
        return CdCopyOutFileGlyphRows(fn, data, strip, first_row, num_rows, out);
    }
    if (strip < 0 || first_row < 0 || num_rows < 0
        || strip >= ((data->width_px + 7) >> 3)
        || first_row + num_rows > data->height_px) {
        return EINVAL;
    }
    if (num_rows == 0) {
        return 0;
    }
    return CdCopyOutScaledGlyphRows(fn, data, strip, first_row, num_rows, out);
}

export pageable struct glyph_data CdGetGlyphUnderlyingData(struct font* fn, uint32_t c) {
    struct glyph_data data;
    data.width_px = 0;
    data.height_px = 0;
    data.advance = 0;
    data.absolute_offset_to_bitmap = 0;
    data.error = false;
    data.src_width_px = 0;
    data.src_height_px = 0;
    data.code_point = c;

    if (fn == NULL) {
        data.error = true;
        return data;
    }
    data.height_px = fn->height_px;
    
    struct omf_cursor cur;
    KeOmfInitCursor(&cur, &fn->tf->omf);
    bool ok = CdAdvanceToGlyphData(fn, &cur, c);
    if (!ok) {
        data.error = true;
        return data;
    }

    if (fn->fixed_width != 0) {
        data.width_px = fn->fixed_width;
        data.advance = fn->avg_advance;
    } else if (fn->is_large_font) {
        data.width_px = KeOmfRead16AndAdvanceLE(&cur);
        data.advance = KeOmfRead16AndAdvanceLE(&cur);
    } else {
        data.width_px = KeOmfRead8AndAdvance(&cur);
        data.advance = KeOmfRead8AndAdvance(&cur);
    }
    data.absolute_offset_to_bitmap = cur.cursor;
    if (cur.error) {
        data.error = true;
        return data;
    }
    if (CdIsNeedingBoldEmulation(fn)) {
        data.advance += 1;
        if (data.width_px != 0) {
            data.width_px += 1;
        }
    }
    if (CdIsNeedingItalicEmulation(fn)) {
        data.width_px += CdItalicExtraWidth(fn);
    }

    /* That's the glyph as the file has it (with the bold and italic that is faked). Now at the size that was asked for. */
    data.src_width_px = data.width_px;
    data.src_height_px = data.height_px;
    if (fn->scale_to != 0) {
        data.width_px = CdScaleLengthKeepingNonZero(fn, data.width_px);
        data.height_px = (uint16_t) CdScaleLength(fn, data.height_px);
        data.advance = CdScaleLengthKeepingNonZero(fn, data.advance);
    }
    return data;
}

/* Binary searches the kern table for a pair of glyph indices (not code
 * points). The table is: u32 num_pairs, then num_pairs sorted entries of
 * (left, right, amount), each field codepoint_size wide, amount signed.
 * Returns 0 for "no kerning", which is also what any file error gives. */
static pageable int32_t CdLookupKernByGlyphIndex(struct font* fn, struct omf_cursor* cur, uint32_t left, uint32_t right) {

    const uint64_t entry_size = (uint64_t)CdGetCodePointSizeInBytes(fn) * 3;
    const uint64_t table_pos  = (uint64_t)fn->file_offset + fn->kern_table_offset;
    if (table_pos > UINT32_MAX) {
        return 0;
    }

    KeOmfJump(cur, (uint32_t)table_pos);
    uint32_t num_pairs = KeOmfRead32AndAdvanceLE(cur);
    if (cur->error) {
        return 0;
    }

    uint32_t lo = 0;
    uint32_t hi = num_pairs;     /* search [lo, hi) */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        /* 64-bit: with 32-bit fields and billions of pairs this overflows. */
        uint64_t pos = table_pos + 4 + (uint64_t)mid * entry_size;
        if (pos > UINT32_MAX) {
            return 0;
        }
        KeOmfJump(cur, (uint32_t)pos);
        uint32_t entry_left  = CdReadAndAdvanceCodePointSize(fn, cur);
        uint32_t entry_right = CdReadAndAdvanceCodePointSize(fn, cur);
        int32_t  amount      = CdReadAndAdvanceSignedCodePointSize(fn, cur);
        if (cur->error) {
            return 0;
        }

        if (entry_left == left && entry_right == right) {
            return amount;
        }
        if (entry_left < left || (entry_left == left && entry_right < right)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return 0;
}

export pageable int CdGetKern(struct font* fn, uint32_t left, uint32_t right) {
    if (fn == NULL || fn->kern_table_offset == 0) {
        return 0;
    }

    /* The table is keyed by glyph index, so go through the gap table first. */
    struct omf_cursor cur;
    KeOmfInitCursor(&cur, &fn->tf->omf);
    uint32_t left_index  = CdGetGlyphIndex(fn, &cur, left);
    uint32_t right_index = CdGetGlyphIndex(fn, &cur, right);
    if (left_index == BAD_GLYPH_CHAR || right_index == BAD_GLYPH_CHAR) {
        return 0;
    }

    return CdScaleSignedLength(fn, (int) CdLookupKernByGlyphIndex(fn, &cur, left_index, right_index));
}

/*
 * Works out the rectangle that the line of text `str` would cover.
 *
 * `pt` is where the text is anchored: its horizontal alignment says whether `pt.x`
 * is the left, right or middle of the text, and its vertical alignment says whether 
 * `pt.y` is the baseline, top, bottom or middle of the line. A line is `lineheight_px`
 * tall, or just `height_px` (the tallest glyph) with TEXTLINEOUT_EXCL_LEADING.
 * 
 * `max_width` is the width available, or negative for no limit:
 *   - TEXTLINEOUT_CLIP:                   the whole string is measured, but the bounds 
 *                                         are cut off at `max_width`.
 *   - TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR:  stops before the first character that 
 *                                         would go past `max_width`.
 *   - TEXTLINEOUT_STOP_BEFORE_CLIP_WORD:  as above, but goes back to the start of the
 *                                         word that wouldn't fit (a word starts after
 *                                         a space). If it is the only word, as above.
 * It also stops at a newline or a tab, if the flags say so. 
 *
 * `interchar_spacing_addon` is added between each pair of characters.
 * 
 * `*chars_drawn` is the number of characters (not bytes) that fit.
 */
export pageable int CdGetTextLineBounds(struct font* fn, const char* str, struct point pt, int max_width, struct rect* bounds_out, int flags, int* chars_drawn, int interchar_spacing_addon) {
    if (fn == NULL) return EINVAL;
    if (bounds_out == NULL) return EINVAL;
    int dummy;
    if (chars_drawn == NULL) {
        chars_drawn = &dummy;
    }
    *chars_drawn = 0;
    if (str == NULL) {
        bounds_out->x = pt.x;
        bounds_out->y = pt.y;
        bounds_out->w = 0;
        bounds_out->h = 0;
        return 0;
    }

    bool use_utf8 = !(flags & TEXTLINEOUT_LATIN1);
    bool stop_newline = !!(flags & TEXTLINEOUT_STOP_ON_NEWLINE);
    bool stop_tab = !!(flags & TEXTLINEOUT_STOP_ON_TAB);
    bool use_kern = !!(flags & TEXTLINEOUT_USEKERN);
    int stopmode = flags & 3;
    bool use_leading = !(flags & TEXTLINEOUT_EXCL_LEADING);
    int vt_mode = flags & 0b001100;
    int hz_mode = flags & 0b110000;
    bool limited = max_width >= 0;

    struct font_metrics fm = CdGetTypefaceMetrics(fn);
    int ascend_px = fm.ascend_px;
    int line_height = use_leading ? fm.lineheight_px : CdGetFontHeightPx(fn);

    int i = 0;                  /* byte index of the next character */
    int taken = 0;              /* characters that fit so far */
    int pen = 0;                /* where the next character would start */
    int ink_right = 0;          /* furthest right any glyph's pixels reach */
    uint32_t prev = 0;

    /* Where we were just after the last space, for wrapping at word boundaries. */
    bool have_break = false;
    int break_taken = 0, break_pen = 0, break_ink = 0;

    while (str[i]) {
        int next_i = i;
        uint32_t c;
        int err = CdDecodeCharacter(&next_i, &c, str, use_utf8);
        if (err != 0) {
            return err;
        }

        if (c == '\t' && stop_tab) break;
        if (c == '\n' && stop_newline) break;

        struct glyph_data gd = CdGetGlyphUnderlyingData(fn, c);
        if (gd.error) {
            return EBFONT;
        }

        /* Space between this and the last character. Kerning can be negative,
         * and is only applied to a pair if we actually take both. */
        int gap = 0;
        if (taken > 0) {
            gap = interchar_spacing_addon;
            if (use_kern) {
                gap += CdGetKern(fn, prev, c);
            }
        }
        int new_pen = pen + gap + (int) gd.advance;

        if (limited && stopmode != TEXTLINEOUT_CLIP && new_pen > max_width) {
            if (stopmode == TEXTLINEOUT_STOP_BEFORE_CLIP_WORD && have_break && c != ' ') {
                taken = break_taken;
                pen = break_pen;
                ink_right = break_ink;
            }
            break;
        }

        int glyph_right = pen + gap + (int) gd.width_px;
        if (glyph_right > ink_right) {
            ink_right = glyph_right;
        }
        pen = new_pen;
        prev = c;
        i = next_i;
        taken++;

        if (c == ' ') {
            have_break = true;
            break_taken = taken;
            break_pen = pen;
            break_ink = ink_right;
        }
    }

    int w = pen > ink_right ? pen : ink_right;
    if (limited && w > max_width) {
        w = max_width;
    }

    int x = pt.x;
    if (hz_mode == TEXTLINEOUT_RIGHT) {
        x -= w;
    } else if (hz_mode == TEXTLINEOUT_HCENTER) {
        x -= w / 2;
    }

    int y = pt.y;
    if (vt_mode == TEXTLINEOUT_BASELINE) {
        y -= ascend_px;
    } else if (vt_mode == TEXTLINEOUT_BOTTOM) {
        y -= line_height;
    } else if (vt_mode == TEXTLINEOUT_VCENTER) {
        y -= line_height / 2;
    }

    bounds_out->x = (int16_t) x;
    bounds_out->y = (int16_t) y;
    bounds_out->w = (int16_t) w;
    bounds_out->h = (int16_t) line_height;
    *chars_drawn = taken;
    return 0;
}

indirect static void CdCleanupTypeface(void* _tf) {
    struct typeface* tf = _tf;
    if (tf == NULL) {
        return;
    }
    KeOmfClose(&tf->omf);
    FreeHeap(tf);
}

indirect static void CdCleanupFont(void* _fn) {
    struct font* fn = _fn;
    if (fn == NULL) {
        return;
    }
    CdForgetScaledGlyphsForFont(fn);        /* the cache goes by the address, which something else could get */
    KeDerefObject(fn->tf);
    FreeHeap(fn);
}

pageable void CdInitTypefaceSubsystem(void) {
    KeRegisterObjectType(OBJ_TYPEFACE, CdCleanupTypeface);
    KeRegisterObjectType(OBJ_FONT, CdCleanupFont);

    extern void CdInitScaledGlyphCache();
    CdInitScaledGlyphCache();
}