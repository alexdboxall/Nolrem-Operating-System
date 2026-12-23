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

export bool CdIsRegionSingleRect(struct region rgn) {
    struct region_data* data = rgn.data;
    return data->num_bands == 1 && data->band_data[0] == (0x80 | 0x40 | 1) && data->band_data[1] == 0;
}
