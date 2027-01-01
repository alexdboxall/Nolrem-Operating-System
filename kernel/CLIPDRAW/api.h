#pragma once

#include <stddef.h>
#include <stdint.h>
#include <common.h>

#include <keycodes.h>

#include <uobj.h>

struct region {
    void* data;
    size_t used_length;     
    size_t allocated_length;
};

struct compat_bitmap {
    int width;
    int height;
    size_t len;
    uint8_t* data;
};

/*
 * What CdGetGlyphUnderlyingData() says about a glyph. `width_px`, `height_px` and `advance` are at the size the font
 * was opened at, which is also the shape of what CdCopyOutGlyphRows() gives. If the typeface doesn't have that size
 * and the font is stretching a bitmap of another size (see `scale_to` in struct font), the bitmap in the file is
 * `src_width_px` by `src_height_px`; otherwise those are the same as `width_px` and `height_px`.
 */
struct glyph_data {
    uint16_t width_px;
    uint16_t height_px;
    uint16_t advance;
    uint32_t absolute_offset_to_bitmap;
    bool error;
    uint16_t src_width_px;
    uint16_t src_height_px;
    uint32_t code_point;
};

struct font_metrics {
    uint16_t lineheight_px;
    uint16_t ascend_px;
};

/*
 * What usermode holds for each kind of object: a handle (see uobj.h), which is not a pointer to the object. The
 * types are only distinct so that a brush can't be passed where a DC is wanted. They are never defined, and
 * nothing can look through one. Inside the kernel the objects are `struct brush`, `struct dc` and so on.
 */
struct region_handle;
struct dc_handle;
struct pen_handle;
struct brush_handle;
struct font_handle;

typedef struct region_handle* region_t;
typedef struct dc_handle* dc_t;
typedef struct pen_handle* pen_t;
typedef struct brush_handle* brush_t;
typedef struct font_handle* font_t;

/* The objects themselves, for the kernel's side of this. */
struct uregion;
struct dc;
struct pen;
struct brush;
struct font;

/* Helper Functions */
int CdIntegerSqrt(int x);


/* Region Functions */

#define REGION_COMBINE_INTERSECT    0
#define REGION_COMBINE_UNION        1
#define REGION_COMBINE_DIFFERENCE   2
#define REGION_COMBINE_XOR          3

// all functions returning a region require you to free them manually
// INCLUDING EmptyRegion and EverythingRegion

#define POLYGON_ALTERNATE           0
#define POLYGON_WINDING             1

region_t CreateRectRegion(int x, int y, int width, int height);
region_t CreateRoundedRectRegion(int x, int y, int width, int height, 
    int radius);
region_t CreateEllipseRegion(int x, int y, int width, int height);
region_t CreatePolygonRegion(int* x, int* y, int points, int mode);
region_t CreatePolyPolygonRegion(int* x, int* y, int* counts, int polygons, int mode);

region_t EmptyRegion(void);
region_t EverythingRegion(void);

region_t GetRegionCombination(int mode, region_t a, region_t b);
void GetRegionCombinationInPlace(int mode, region_t* a, region_t b);

// helpers
#define IntersectRegion(a, b)   GetRegionCombination(REGION_COMBINE_INTERSECT, a, b)
#define UnionRegion(a, b)       GetRegionCombination(REGION_COMBINE_UNION, a, b)
#define SubtractRegion(a, b)    GetRegionCombination(REGION_COMBINE_DIFFERENCE, a, b)
#define XorRegion(a, b)         GetRegionCombination(REGION_COMBINE_XOR, a, b)

#define IntersectRegionInPlace(a, b)   GetRegionCombinationInPlace(REGION_COMBINE_INTERSECT, a, b)
#define UnionRegionInPlace(a, b)       GetRegionCombinationInPlace(REGION_COMBINE_UNION, a, b)
#define SubtractRegionInPlace(a, b)    GetRegionCombinationInPlace(REGION_COMBINE_DIFFERENCE, a, b)
#define XorRegionInPlace(a, b)         GetRegionCombinationInPlace(REGION_COMBINE_XOR, a, b)

int TranslateRegion(region_t rgn, int offx, int offy);

region_t CopyRegion(region_t rgn);

bool IsRegionEqual(region_t a, region_t b);
bool IsRegionEmpty(region_t rgn);
struct rect GetRegionBounds(region_t rgn);

bool IsPointInRegion(region_t rgn, int x, int y);
bool IsSubRegion(region_t super, region_t sub);
bool IsOverlappingRegion(region_t a, region_t b);


/* Colour Functions */

typedef uint32_t colour_t;

static inline colour_t CreateAlphaColour(uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha) {
    uint32_t col = alpha;
    col <<= 8;
    col |= red; 
    col <<= 8;
    col |= green;
    col <<= 8;
    col |= blue;
    return col;
}

static inline colour_t CreateColour(uint8_t red, uint8_t green, uint8_t blue) {
    return CreateAlphaColour(red, green, blue, 0xFF);
}

static inline  uint8_t GetRed(colour_t argb) {
    return (argb >> 16) & 0xFF;
}

static inline  uint8_t GetGreen(colour_t argb) {
    return (argb >> 8) & 0xFF;
}

static inline  uint8_t GetBlue(colour_t argb) {
    return (argb >> 0) & 0xFF;
}

static inline  uint8_t GetAlpha(colour_t argb) {
    return (argb >> 24) & 0xFF;
}

static inline colour_t TransparentColour(void) {
    return 0;
}

static inline bool IsOpaqueColour(colour_t argb) {
    return GetAlpha(argb) == 0xFF;
}

#define BlackColour() ((colour_t) 0xFF000000)
#define WhiteColour() ((colour_t) 0xFFFFFFFF)
colour_t TransparentColour(void);
colour_t SystemColour(void);

bool IsOpaqueColour(colour_t argb);



/* Coordinate mapping and clipping of a DC */

/*
 * Painting is done in logical coordinates, which are turned into device coordinates (those of the window, then moved
 * to where it is on the screen) by the DC's mapping: a point x in the window (logical) rectangle goes to the same
 * place in the viewport (device) rectangle, so with equal extents it is only moved (by viewport origin - window origin),
 * and with other extents it is stretched too. It starts as the identity.
 *
 * The origins have to be from -32768 to 32767, and the extents (which can be negative, to flip, but not 0) from
 * -32767 to 32767. The setters return 0, or EINVAL for anything outside of that; the getters and converters return 0
 * or an error (EINVAL for a bad DC, or what a bad pointer gives).
 */
int SetWindowOrigin(dc_t dc, int x, int y);
int SetWindowExtent(dc_t dc, int x, int y);
int SetViewportOrigin(dc_t dc, int x, int y);
int SetViewportExtent(dc_t dc, int x, int y);
int GetWindowOrigin(dc_t dc, struct point* out);
int GetWindowExtent(dc_t dc, struct point* out);
int GetViewportOrigin(dc_t dc, struct point* out);
int GetViewportExtent(dc_t dc, struct point* out);

/* Converts the point in place, one way or the other. Results that don't fit in 16 bits are limited to what does. */
int LogicalToDevicePoint(dc_t dc, struct point* pt);
int DeviceToLogicalPoint(dc_t dc, struct point* pt);

/*
 * The clip region of a DC is where it is allowed to draw, and it starts as the part of the window that can be seen.
 * It can only be made smaller, never larger, so that drawing can't get out of the window (so there is no call to set it).
 *
 * RestrictDcClipRegion() makes it what it has in common with `rgn`, which is in logical coordinates, like the painting
 * calls. Returns 0 or an error. GetDcClipRegion() returns a copy of the clip region (in device coordinates), or NULL
 * with the last error set.
 */
int RestrictDcClipRegion(dc_t dc, region_t rgn);
region_t GetDcClipRegion(dc_t dc);



/* Painting Functions */

// All of these return 0 on success, or an errno. Drawing is clipped to the DC's
// clip region, so it can't escape the window the DC belongs to.
//
// Shapes (and polygon points) must fit in 16-bit coordinates, as regions do:
// x and y from -32768 to 32767, width and height non-negative, and x + width
// and y + height no more than 32767. Anything else fails with EINVAL.
//
// The versions without 'WithBrush' use the brush currently selected into the DC.

#define FLOOD_FILL_SURFACE  0
#define FLOOD_FILL_BORDER   1

// both the bitmap DC's clip region and the real DC clipregion are used
dc_t PaintBitmap(dc_t dc, dc_t bitmap, int x, int y);

int PaintTextWithFont(dc_t dc, const char* text, int x, int y, font_t font);
int PaintText(dc_t dc, const char* text, int x, int y);
int GreyText(dc_t dc, const char* text, int x, int y);

int PaintLineWithPen(dc_t dc, int x1, int y1, int x2, int y2, pen_t pen);
int PaintLine(dc_t dc, int x1, int y1, int x2, int y2);

int PaintRectWithBrush(dc_t dc, int x, int y, int width, int height, 
    brush_t brush);
int PaintRect(dc_t dc, int x, int y, int width, int height);

int PaintRoundedRectWithBrush(dc_t dc, int x, int y, int width, int height, 
    int radius, brush_t brush);
int PaintRoundedRect(dc_t dc, int x, int y, int width, int height, 
    int radius);

int PaintEllipseWithBrush(dc_t dc, int x, int y, int width, int height, 
    brush_t brush);
int PaintEllipse(dc_t dc, int x, int y, int width, int height);

int PaintPolygonWithBrush(dc_t dc, int* x, int* y, int points, int mode, 
    brush_t brush);
int PaintPolygon(dc_t dc, int* x, int* y, int points, int mode);

    
int PaintRegionWithBrush(dc_t dc, region_t rgn, brush_t brush);
int PaintRegion(dc_t dc, region_t rgn);

int InvertRect(dc_t dc, int x, int y, int width, int height);
int InvertRegion(dc_t dc, region_t rgn);

int FloodFill(dc_t dc, int x, int y, colour_t col, int mode);

int FrameRectWithPen(dc_t dc, int x, int y, int w, int h, pen_t pen);
int FrameRect(dc_t dc, int x, int y, int w, int h);

int FrameRegionWithPen(dc_t dc, region_t rgn, pen_t pen);
int FrameRegion(dc_t dc, region_t rgn);





/* Brush Functions */
#define BRUSH_INVALID                   (-1)

#define BRUSH_PATTERN_SOLID             0
#define BRUSH_PATTERN_50_PERCENT        1
#define BRUSH_PATTERN_25_PERCENT        2
#define BRUSH_PATTERN_75_PERCENT        3
#define BRUSH_PATTERN_DIAG_FWD          4
#define BRUSH_PATTERN_DIAG_BACK         5
#define BRUSH_PATTERN_CROSS             6
#define BRUSH_PATTERN_DIAG_CROSS        7
#define BRUSH_PATTERN_HZ                8
#define BRUSH_PATTERN_VT                9
#define BRUSH_PATTERN_NONE              10
#define BRUSH_PATTERN_BIG_CROSS         11
#define BRUSH_PATTERN_BIG_DIAG_CROSS    12
#define BRUSH_PATTERN_HZ_THICK          13
#define BRUSH_PATTERN_VT_THICK          14
#define BRUSH_PATTERN_HZ_THIN           15
#define BRUSH_PATTERN_VT_THIN           16
#define BRUSH_PATTERN_HZ_DOUBLE         17
#define BRUSH_PATTERN_VT_DOUBLE         18
#define BRUSH_PATTERN_BIG_DIAG_FWD      19
#define BRUSH_PATTERN_BIG_DIAG_BACK     20
#define BRUSH_PATTERN_12_5_PERCENT      21
#define BRUSH_PATTERN_87_5_PERCENT      22
#define BRUSH_PATTERN_CUSTOM            23

brush_t CreateSolidBrush(colour_t argb);
brush_t CreatePatternedBrush(colour_t primary, colour_t secondary, int pattern);

// 8x8 dot pattern
brush_t CreateCustomBrush(colour_t primary, colour_t secondary, uint8_t* pattern);

// can't use on custom brush, also can't change to custom brush
int SetBrushPattern(brush_t br, int pattern);
int GetBrushPattern(brush_t br);

int SetBrushColour(brush_t br, colour_t argb);
colour_t GetBrushColour(brush_t br);

int SetBrushSecondaryColour(brush_t br, colour_t argb);
colour_t GetBrushSecondaryColour(brush_t br);

#define STOCK_BRUSH_BLACK           0
#define STOCK_BRUSH_WHITE           1
#define STOCK_BRUSH_TRANSPARENT     2
#define STOCK_BRUSH_SYSTEM          3

// you do *NOT* need to close this handle - the stock brushes always have a 
// handle open to them, so this func doesn't allocate you a new one, so no
// need to free it (and it is the same handle every time). the stock brushes are
// used *to* avoid allocating and freeing new ones often
brush_t GetStockBrush(int type);
// stock brushes are shared by everyone and are read-only: SetBrush*() on one
// fails with EACCES, so use CopyBrush() first if you want to change it

int SetBrushOrigin(brush_t br, int x, int y);
struct point GetBrushOrigin(brush_t br);

// unlike DuplicateHandle, makes a new brush object itself with duplicate data
// e.g. so you can take a stock brush and change its colour
brush_t CopyBrush(brush_t br);


/* DC Functions */
// Only brushes and pens can be selected into a DC. The DC keeps its own
// reference, so you can Deref() the object straight after selecting it.
int SetGraphicsObject(dc_t dc, void* obj);

// `type` is OBJ_BRUSH or OBJ_PEN. You get a new handle of your own, so Deref() it
// when you're done (stock brushes/pens excepted, as with GetStockBrush) - it is
// not the one you selected the object with, even if you did. That one can be
// closed already; the DC keeps the object alive.
any_t GetGraphicsObject(dc_t dc, int type);




/* Pen Functions */
#define PEN_INVALID                 (-1)
#define PEN_PATTERN_SOLID           0
#define PEN_PATTERN_DASH            1
#define PEN_PATTERN_DOT             2
#define PEN_PATTERN_DASH_DOT        3
#define PEN_PATTERN_DASH_DOT_DOT    4
#define PEN_PATTERN_NONE            5
#define PEN_PATTERN_SQUIGGLY        6
#define PEN_PATTERN_DOUBLE          7
#define _HIGHEST_USED_PEN_TYPE      (PEN_PATTERN_DOUBLE)

// valid thickness range is 1 to PEN_MAX_THICKNESS inclusive
#define PEN_MAX_THICKNESS           1024

pen_t CreateSolidPen(colour_t colour, int thickness);
pen_t CreatePatternedPen(colour_t colour, int thickness, int pattern);
pen_t CreateCustomPen(colour_t colour, int width, int height, // maxheight=8
    uint8_t* rows_bitmap); 

colour_t GetPenColour(pen_t pen);
int SetPenColour(pen_t pen, colour_t col);

int GetPenPattern(pen_t pen);
int SetPenPattern(pen_t pen, int pattern);
int GetPenThickness(pen_t pen);
int SetPenThickness(pen_t pen, int thickness);

#define STOCK_PEN_BLACK_1           0
#define STOCK_PEN_WHITE_1           1
#define STOCK_PEN_SYSTEM_1          2
#define STOCK_PEN_BLACK_2           3
#define STOCK_PEN_WHITE_2           4
#define STOCK_PEN_SYSTEM_2          5
#define STOCK_PEN_BLACK_3           6
#define STOCK_PEN_WHITE_3           7
#define STOCK_PEN_SYSTEM_3          8
#define STOCK_PEN_TRANSPARENT       9
#define STOCK_PEN_DOUBLE            10
#define STOCK_PEN_SQUIGGLY          11
#define _NUM_STOCK_PENS             12

// again, like brushes this doesn't increase the ref count, so no need to free
pen_t GetStockPen(int type);
// stock pens are read-only in the same way: use CopyPen() first to change one

// unlike DuplicateHandle, makes a new pen object itself with duplicate data
// e.g. so you can take a stock pen and change its colour
pen_t CopyPen(pen_t pen);

int SetPenOrigin(pen_t pen, int x, int y);
struct point GetPenOrigin(pen_t pen);




/* Window Functions */

#define WM_PAINT                1
#define WM_NCPAINT              2   
#define WM_MOUSEMOVE            3
#define WM_MOUSEDOWN            4
#define WM_MOUSEUP              5
#define WM_HITTEST              6  
#define WM_TOPLEVEL_MOUSEDOWN   7
#define WM_SETCURSOR            8
#define WM_KEYDOWN              9
#define WM_KEYUP                10
#define WM_ACTIVATE_APP         11
#define WM_ACTIVATE             12
#define WM_COMMAND              13
#define WM_CREATE               14
#define WM_SETWINTEXT           15
#define WM_GETWINTEXT           16
#define WM_GETWINTEXTLEN        17
#define WM_ERASEBKGND           21  /* retv 0 if it drew/erased, 1 if left it as it was */

#define WM_CLEARCLIPBOARD       18  /* Sent to previous clipboard owner when cleared */
#define WM_EVALUATECLIPBOARD    19  /* Evaluate a lazy-load clipboard format (i.e. it's requested )*/
#define WM_EVALUATECLIPBOARDALL 20  /* Evaluate all lazy-load clipboard formats (i.e. app terminating
                                       so we can't do lazy anymore, must all be put on real clipboard
                                     )*/

#define HIT_TOP_BORDER      (1 << 0)
#define HIT_LEFT_BORDER     (1 << 1)
#define HIT_BOTTOM_BORDER   (1 << 2)
#define HIT_RIGHT_BORDER    (1 << 3)
#define HIT_CLOSE           (1 << 4)
#define HIT_TITLEBAR        (1 << 5)
#define HIT_CLIENT          (1 << 6)
#define HIT_NONCLIENT       (1 << 7)

#define WA_DEACTIVATE       0
#define WA_ACTIVATE         1
#define WA_CLICKACTIVATE    2

#define CS_ALLCLIENT        (1 << 0)
#define CS_ALIGN8OUTER      (1 << 1)
#define CS_ALIGN8CLIENT     (1 << 2)
#define CS_NOHZRESIZE       (1 << 3)
#define CS_NOVTRESIZE       (1 << 4)

struct window;

typedef int (*winproc_t)(struct window* self, struct msg msg);

/* Bitmap functions. */
struct file;
struct compat_bitmap* CdCreateCompatibleBitmap(struct dc* dc, struct file* bmp);
struct compat_bitmap* CdCreateCompatibleBitmapStretched(struct dc* dc, struct file* bmp, int w, int h);
int CdPaintBitmap(struct dc* dc, struct compat_bitmap* bitmap, struct point dest);



/* Cursors */

#define CURSOR_NORMAL   0
#define CURSOR_TEXT     1
#define CURSOR_WAIT     2
#define CURSOR_TLDR     3
#define CURSOR_VERT     4
#define CURSOR_HORZ     5
#define CURSOR_HAND     6
#define CURSOR_TRDL     7

struct cursor* CdCreateCursor(void* file_data, size_t length);
int CdSetCursor(struct cursor* cur, size_t cursor_index);
int CdSetStandardCursor(int index);



/* Carets */

int CdClaimCaret(struct window* win, int width, int height);
void CdShowCaret(struct window* win);
void CdHideCaret(struct window* win);
void CdMoveCaret(struct window* win, int x, int y);
