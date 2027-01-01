
#include <common.h>
#include <heap.h>
#include <errno.h>
#include <string.h>
#include <_WINMGR/winmgr_internal.h>
#include <CLIPDRAW/font/font_structures.h>
#include "edit_internal.h"

/* 
 * Gives the line `index` (from 0), or NULL if there is no such line. 
 * It is only good until the paragraph is next changed. 
 */
static pageable struct visline_info* EditGetVisline(struct paragraph* para, int index) {
    if (para == NULL || index < 0 || index >= para->vislines_used) {
        return NULL;
    }
    if (index < EDIT_INLINE_VISLINES) {
        return &para->vislines[index];
    }
    return &para->more_vislines[index - EDIT_INLINE_VISLINES];
}

/* How many bytes of text the line has in it (0 if there is no such line). */
static pageable size_t EditGetVislineLength(struct paragraph* para, int index) {
    struct visline_info* line = EditGetVisline(para, index);
    if (line == NULL) {
        return 0;
    }
    struct visline_info* next = EditGetVisline(para, index + 1);
    size_t end = next != NULL ? next->start_index_rel_para : para->text_len;
    return end - line->start_index_rel_para;
}

/* Frees what the paragraph owns, and leaves it empty (it can be freed again, and is as if it had no text). */
static pageable void EditFreeParagraph(struct paragraph* para) {
    if (para == NULL) {
        return;
    }
    if (para->text != NULL) {
        FreeHeap(para->text);
    }
    if (para->more_vislines != NULL) {
        FreeHeap(para->more_vislines);
    }
    memset(para, 0, sizeof(*para));
    para->num_vislines_allocated = EDIT_INLINE_VISLINES;
}

/* Adds a line to the end. This is where `more_vislines` is made, and grown (to twice the room it had). */
pageable static int EditAddVisline(struct paragraph* para, size_t start, int width_px) {
    if (para->vislines_used == para->num_vislines_allocated) {
        int old_more = para->num_vislines_allocated - EDIT_INLINE_VISLINES;
        int new_more = old_more == 0 ? 16 : old_more * 2;
        if (new_more <= old_more || (size_t) new_more > SIZE_MAX / sizeof(struct visline_info)) {
            return ENOMEM;
        }
        struct visline_info* grown = AllocHeap((size_t) new_more * sizeof(struct visline_info));
        if (grown == NULL) {
            return ENOMEM;
        }
        if (old_more != 0) {
            memcpy(grown, para->more_vislines, (size_t) old_more * sizeof(struct visline_info));
            FreeHeap(para->more_vislines);
        }
        para->more_vislines = grown;
        para->num_vislines_allocated = EDIT_INLINE_VISLINES + new_more;
    }

    int index = para->vislines_used++;
    struct visline_info* line = index < EDIT_INLINE_VISLINES
        ? &para->vislines[index]
        : &para->more_vislines[index - EDIT_INLINE_VISLINES];
    line->start_index_rel_para = (uint32_t) start;
    line->bounding_width_px = (uint16_t) (width_px < 0 ? 0 : width_px > UINT16_MAX ? UINT16_MAX : width_px);
    return 0;
}

/* Bytes in the first `chars` characters of `str`. */
static pageable int EditBytesInChars(const char* str, int chars, int* bytes_out) {
    int bytes = 0;
    for (int i = 0; i < chars; ++i) {
        uint32_t c;
        int err = CdDecodeCharacter(&bytes, &c, str, true);
        if (err != 0) {
            return err;
        }
    }
    *bytes_out = bytes;
    return 0;
}

/* How wide the text before `end` is (the text is the paragraph's own, so this puts a zero in it for a moment). */
static pageable int EditMeasureUpTo(struct font* font, char* str, size_t end, int flags, int* width_out) {
    char saved = str[end];
    struct rect bounds;
    int chars;
    str[end] = 0;
    int err = CdGetTextLineBounds(font, str, (struct point) {0, 0}, -1, &bounds, flags, &chars, 0);
    str[end] = saved;
    if (err != 0) {
        return err;
    }
    *width_out = bounds.w < 0 ? INT16_MAX : bounds.w;      /* too wide for the rectangle: it wrapped round */
    return 0;
}

export pageable int EditComputeParagraphFromText(char* text, struct font* font, struct paragraph* out, int page_width_px, int wrapmode) {
    if (text == NULL || font == NULL || out == NULL) {
        return EINVAL;
    }
    int stop_mode;
    switch (wrapmode) {
    case EDIT_WRAP_NONE:    stop_mode = TEXTLINEOUT_CLIP; break;
    case EDIT_WRAP_WORD:    stop_mode = TEXTLINEOUT_STOP_BEFORE_CLIP_WORD; break;
    case EDIT_WRAP_CHAR:    stop_mode = TEXTLINEOUT_STOP_BEFORE_CLIP_CHAR; break;
    default:                return EINVAL;
    }
    if (page_width_px < 0) {
        page_width_px = 0;
    } else if (page_width_px > MAX_PAGE_WIDTH) {
        page_width_px = MAX_PAGE_WIDTH;
    }
    int max_width = wrapmode == EDIT_WRAP_NONE ? -1 : page_width_px;    /* a negative width is no limit */
    int flags = EDIT_LAYOUT_FLAGS | stop_mode;

    /* The paragraph is up to and including the first newline. */
    size_t len = 0;
    while (text[len] != 0 && text[len] != '\n') {
        ++len;
    }
    if (text[len] == '\n') {
        ++len;
    }
    if (len > UINT32_MAX - 1) {
        return EINVAL;
    }

    memset(out, 0, sizeof(*out));
    out->num_vislines_allocated = EDIT_INLINE_VISLINES;
    out->text = AllocHeap(len + 1);
    if (out->text == NULL) {
        EditFreeParagraph(out);
        return ENOMEM;
    }
    memcpy(out->text, text, len);
    out->text[len] = 0;
    out->text_len = len;
    out->text_allocated = len + 1;

    size_t pos = 0;
    while (true) {
        char* line = out->text + pos;
        struct rect bounds;
        int chars;
        int err = CdGetTextLineBounds(font, line, (struct point) {0, 0}, max_width, &bounds, flags, &chars, 0);
        int bytes = 0;
        if (err == 0) {
            err = EditBytesInChars(line, chars, &bytes);
        }
        if (err != 0) {
            EditFreeParagraph(out);
            return err;
        }
        int width = bounds.w < 0 ? INT16_MAX : bounds.w;
        size_t end = pos + (size_t) bytes;

        if (out->text[end] != 0 && out->text[end] != '\n') {
            /* It stopped because the next character didn't fit, and the line is wrapped. */
            if (bytes == 0) {
                /* Not even one character did. A line has to have one in it, or this would never get anywhere. */
                int one = 0;
                uint32_t c;
                err = CdDecodeCharacter(&one, &c, line, true);
                if (err == 0) {
                    err = EditMeasureUpTo(font, line, (size_t) one, flags & ~3, &width);
                }
                if (err != 0) {
                    EditFreeParagraph(out);
                    return err;
                }
                end = pos + (size_t) one;
            }
            if (wrapmode == EDIT_WRAP_WORD) {
                /* The spaces after the last word are left on this line, not put at the start of the next. */
                while (out->text[end] == ' ') {
                    ++end;
                }
            }
        }
        if (out->text[end] == '\n') {
            ++end;      /* (the newline that ends the paragraph is the end of its last line) */
        }

        err = EditAddVisline(out, pos, width);
        if (err != 0) {
            EditFreeParagraph(out);
            return err;
        }
        if (end >= len) {
            break;
        }
        pos = end;
    }
    return 0;
}


void EditGetVisibleParagraphs(struct edit_data* ed, int lineheight, int vis_y_start, int vis_y_end, int* start_para, int* end_para) {
    int sum = 0;
    for (int i = 0; i < ed->num_paragraphs; ++i) {
        int lines = ed->paragraphs[i].vislines_used;
    
    }
}

export pageable void EditPaint(struct window* win) {
    struct dc* dc = WmBeginPaint(win);
    /* WM_ERASEBKGND already happened. So we can focus on actually rendering. */

    struct edit_data* ed = ...;

    int start_para_idx, end_para_idx;
    EditGetVisibleParagraphs(ed, ed->lineheight, ed->visible_start_y, ed->visible_end_y, &start_para_idx, &end_para_idx);
    
    // TODO: render each of the paragraphs

    WmEndPaint(dc);
} 

indirect export int WmEditWinProc(struct window* win, struct msg msg) {
    switch (msg.type) {
    case WM_PAINT:
        EditPaint(win);
        return 0;

    case WM_SETCURSOR:
        CdSetStandardCursor(CURSOR_TEXT);
        return 0;

    case WM_SETWINTEXT:
        // construct the paragraphs from the data

    case WM_GETWINTEXT:
        // condense all the paragraphs in return buffer

    case WM_GETWINTEXTLEN:
        // all para lengths combined + any newlines needed

    case WM_CREATE:
        /* TODO: set up the `edit_data`, attach to the window somehow */
        return 0;

    default:
        return WmDefaultWindowProcedure(win, msg);
    }
}

