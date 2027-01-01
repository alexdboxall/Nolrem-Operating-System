#include <obj.h>
#include <log.h>
#include <kgfx.h>
#include <errno.h>
#include <_WINMGR/winmgr_internal.h>

export pageable no_inline void WmDrawBorder(struct dc* dc, int w, int h) {
    int border_width = BORDER_WIDTH;
    int shadow = SHADOW_CUT_IN;
    if (w < border_width + shadow || h < border_width + shadow) {
        return;
    }
    CdPaintRectWithBrush(dc, 
        0,
        0,
        w - shadow,
        border_width,
        CdGetStockBrush(STOCK_BRUSH_SYSTEM)
    );
    CdPaintRectWithBrush(dc, 
        0,
        h - border_width - shadow,
        w - shadow,
        border_width,
        CdGetStockBrush(STOCK_BRUSH_SYSTEM)
    );
    CdPaintRectWithBrush(dc, 
        0,
        h - shadow,
        w,
        border_width,
        CdGetStockBrush(STOCK_BRUSH_BLACK)
    );
    CdPaintRectWithBrush(dc, 
        0,
        0,
        border_width,
        h - shadow - border_width,
        CdGetStockBrush(STOCK_BRUSH_SYSTEM)
    );    
    CdPaintRectWithBrush(dc, 
        w - shadow - border_width,
        0,
        border_width,
        h - shadow,
        CdGetStockBrush(STOCK_BRUSH_SYSTEM)
    );
    CdPaintRectWithBrush(dc, 
        w - shadow,
        0,
        border_width,
        h,
        CdGetStockBrush(STOCK_BRUSH_BLACK)
    );
}