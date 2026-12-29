#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <obj.h>
#include <vmm.h>
#include <omf.h>
#include <utf8.h>

typedef uint32_t font_style_id;
#define INVALID_FONT_STYLE ((font_style_id) 0)
#define BAD_GLYPH_CHAR     ((uint32_t) -1)

struct typeface {
    struct obj_header hdr;
    struct open_mapped_file omf;
    uint8_t num_fonts;
};

#define FNT_CODEPOINT_SIZE_8    2
#define FNT_CODEPOINT_SIZE_16   0
#define FNT_CODEPOINT_SIZE_32   1

/*
 * Font header layout (at `file_offset` within the typeface file, all
 * multi-byte values little endian):
 *
 *   +0   u32  min_char
 *   +4   u32  num_chars
 *   +8   u16  fixed_width
 *   +10  u16  avg_advance
 *   +12  u16  ascend_px
 *   +14  u16  height_px          height of the tallest *bitmap*
 *   +16  u16  lineheight_px      baseline-to-baseline distance
 *   +18  u8   is_large_font
 *   +19  u8   is_32bit_glyph_offsets
 *   +20  u32  gap_table_offset   relative to font start, 0 = none
 *   +24  u32  kern_table_offset  relative to font start, 0 = none
 *   +28  u32  glyph_table_offset relative to font start
 *
 * Kern table layout (at `file_offset + kern_table_offset`):
 *
 *   u32 num_pairs
 *   num_pairs entries, sorted ascending by (left, right):
 *       left    unsigned, codepoint_size wide   (glyph index, not code point)
 *       right   unsigned, codepoint_size wide   (glyph index, not code point)
 *       amount  signed,   codepoint_size wide   (pixels, added to the advance)
 *
 * `codepoint_size` is derived from num_chars (see CdOpenFont), so every field
 * in the table is the same width and is always wide enough for a glyph index.
 */
struct font {
    struct obj_header hdr;
    struct typeface* tf;
    font_style_id requested_style;
    font_style_id underlying_style;
    int index;
    uint8_t codepoint_size : 2;

    /*
     * A typeface only has bitmaps at some sizes. If the size that was asked for isn't one of them, the closest one is
     * used (`underlying_style`), and everything that this font reports (its metrics, the size of each glyph, the
     * kerning) and draws is that bitmap stretched to the size asked for (`requested_style`): see CdScaleGlyphData().
     * These are the two sizes, in 20ths of a point, so a length in the file is multiplied by `scale_to` and divided
     * by `scale_from` (rounding to the nearest). Both are 0 when the font is used just as it is in the file, which is
     * when the sizes are the same, or are too close to make a difference of a whole pixel.
     *
     * The fields below are always the file's own (unscaled) values: use CdGetTypefaceMetrics(), CdGetFontHeightPx(),
     * CdGetGlyphUnderlyingData() and CdGetKern() to find out what the font looks like to someone drawing with it.
     */
    uint16_t scale_to;
    uint16_t scale_from;

    /* Read from the typeface file data */
    uint32_t file_offset;
    uint32_t font_length;

    /* Read from the font file data */
    uint32_t min_char;
    uint32_t num_chars;
    uint16_t fixed_width;
    uint16_t avg_advance;
    uint16_t ascend_px;
    uint16_t height_px;       /* height of the tallest bitmap in the font */
    uint16_t lineheight_px;   /* distance from one baseline to the next */
    uint8_t is_large_font;
    uint8_t is_32bit_glyph_offsets;
    uint32_t gap_table_offset;
    uint32_t kern_table_offset;
    uint32_t glyph_table_offset;
};

font_style_id MakeFontStyle(int points, int points_20ths, bool bold, bool italic);
bool IsFontStyleBold(font_style_id id);
bool IsFontStyleItalic(font_style_id id);
int CdGetFontStylePointsIn20ths(font_style_id id);

struct typeface* CdOpenTypeface(const char* file);
font_style_id CdEnumerateTypefaceStyle(struct typeface* tf, int index);
bool CdCheckTypefaceForStyle(struct typeface* tf, font_style_id style);
font_style_id CdGetTypefaceClosestStyle(struct typeface* tf, font_style_id style, int* best_index_out);
int CdGetTypefaceName(struct typeface* tf, char* out_buffer, size_t buffer_len);

struct font* CdOpenFont(struct typeface* tf, font_style_id style);

/* Kerning adjustment in pixels (usually <= 0) to apply between two characters.
 * Takes code points. Returns 0 if the font has no kern table, either character
 * has no glyph, the pair isn't in the table, or the file is corrupt. It is at
 * the size that the font was opened at (so it is scaled with everything else). */
int CdGetKern(struct font* fn, uint32_t left, uint32_t right);

/* How tall the tallest glyph bitmap is, in pixels, at the size that the font was opened at. */
int CdGetFontHeightPx(struct font* fn);

/*
 * Stretches (or shrinks) a glyph bitmap: `glyph` is `old_w` x `old_h` and the result, which is from AllocHeap() and
 * which the caller frees, is `new_w` x `new_h`. Both are in strips of 8 columns, `h` bytes to a strip, leftmost pixel
 * in bit 7 (the layout that draw_glyph and CdCopyOutGlyphRows use). NULL if the size is invalid or there's no memory.
 */
uint8_t* CdScaleGlyphData(uint8_t* glyph, int old_w, int old_h, int new_w, int new_h);

/*
 * The cache of scaled glyphs (scale_glyph_cache.c), which saves doing the stretching each time a character is drawn.
 * Only for ASCII, and it only keeps a few. It's a hint, so anything in it can go whenever memory is short.
 *
 * CdGetCacheScaledGlyph() gives the bitmap, if it's there, and holds it in the cache until it is given back with
 * CdReleaseCachedScaledGlyph(*index_out); NULL if it isn't there. CdSuggestAddScaledGlyphToCache() copies `bitmap`
 * into the cache (or doesn't; the caller still owns `bitmap` either way). CdForgetScaledGlyphsForFont() has to be
 * called when a font is destroyed, as the cache goes by the font's address.
 */
uint8_t* CdGetCacheScaledGlyph(struct font* font, font_style_id style, uint32_t c, int* index_out);
void CdReleaseCachedScaledGlyph(int index);
void CdSuggestAddScaledGlyphToCache(struct font* font, font_style_id style, uint32_t c, uint8_t* bitmap, size_t size);
void CdForgetScaledGlyphsForFont(struct font* font);

/* Flags for CdGetTextLineBounds and CdDrawTextLine (see CdGetTextLineBounds, in typeface.c). */
#define TEXTLINEOUT_CLIP			        0
#define TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR	1
#define TEXTLINEOUT_STOP_BEFORE_CLIP_WORD	2

#define TEXTLINEOUT_BASELINE	    (0 << 2)
#define TEXTLINEOUT_TOP		        (1 << 2)
#define TEXTLINEOUT_BOTTOM	        (2 << 2)
#define TEXTLINEOUT_VCENTER	        (3 << 2)

#define TEXTLINEOUT_LEFT	        (0 << 4)
#define TEXTLINEOUT_RIGHT	        (1 << 4)
#define TEXTLINEOUT_HCENTER	        (2 << 4)

#define TEXTLINEOUT_EXCL_LEADING    (1 << 7)
#define TEXTLINEOUT_PAINTBG	        (1 << 8)
#define TEXTLINEOUT_USEKERN	        (1 << 9)

#define TEXTLINEOUT_STOP_ON_NEWLINE	(1 << 10)
#define TEXTLINEOUT_STOP_ON_TAB		(1 << 11)
#define TEXTLINEOUT_UTF8		    (0 << 12)
#define TEXTLINEOUT_LATIN1		    (1 << 12)

/* Reads the character that starts at `str[*index]` and moves `*index` past it. */
static inline int CdDecodeCharacter(int* index, uint32_t* out, const char* str, bool use_utf8) {
    if (use_utf8) {
        return DecodeUtf8(str, index, out);
    }
    /* Latin-1: every byte is its own code point (so no sign extension). */
    *out = (uint8_t) str[*index];
    *index += 1;
    return 0;
}
