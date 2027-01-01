#pragma once

#include <stddef.h>
#include <stdint.h>
#include <CLIPDRAW/font/font_structures.h>

#include "edit_public.h"

#define MAX_PAGE_WIDTH  32767       /* what the text functions' rectangles can hold */

#define EDIT_LAYOUT_FLAGS   (TEXTLINEOUT_UTF8 | TEXTLINEOUT_STOP_ON_NEWLINE)
#define EDIT_INLINE_VISLINES    4
#define EDIT_MARGIN_PX          5       /* between the text and the edge of the window */

struct visline_info {
    uint32_t start_index_rel_para;
    uint16_t bounding_width_px;
};

struct paragraph {
    /* The paragraph's own copy of its text (the control owns it, and EditFreeParagraph frees it). It is always
       terminated with a zero, which is not in `text_len`. */
    char* text;
    size_t text_len;
    size_t text_allocated;

    int num_vislines_allocated;     /* how many `more_vislines` allocated */
    int vislines_used;              /* includes static and `more`*/
    struct visline_info vislines[EDIT_INLINE_VISLINES];
    struct visline_info* more_vislines;
};

struct edit_data {
    struct font* font;              /* the system font: not ours, and not counted */
    int num_paragraphs;
    int paragraphs_allocated;
    struct paragraph* paragraphs;

    int lineheight;
    int visible_width;              /* how wide the lines were made to fit */
    int visible_start_y;
    int visible_end_y;
    int wrapmode;
};

/* Lays out a paragraph (that has its text) again, at a new width. */
int EditLayoutParagraph(struct paragraph* para, struct font* font, int page_width_px, int wrapmode);

int EditComputeParagraphFromText(char* text, struct font* font, struct paragraph* out, int page_width_px, int wrapmode);

struct visline_info* EditGetVisline(struct paragraph* para, int index);

size_t EditGetVislineLength(struct paragraph* para, int index);

void EditFreeParagraph(struct paragraph* para);
