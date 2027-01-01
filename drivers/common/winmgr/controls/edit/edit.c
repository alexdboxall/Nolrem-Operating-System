
#include <common.h>
#include <heap.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <_WINMGR/winmgr_internal.h>
#include <CLIPDRAW/font/font_structures.h>
#include "edit_internal.h"

/* 
 * Gives the line `index` (from 0), or NULL if there is no such line. 
 * It is only good until the paragraph is next changed. 
 */
pageable struct visline_info* EditGetVisline(struct paragraph* para, int index) {
    if (para == NULL || index < 0 || index >= para->vislines_used) {
        return NULL;
    }
    if (index < EDIT_INLINE_VISLINES) {
        return &para->vislines[index];
    }
    return &para->more_vislines[index - EDIT_INLINE_VISLINES];
}

/* How many bytes of text the line has in it (0 if there is no such line). */
pageable size_t EditGetVislineLength(struct paragraph* para, int index) {
    struct visline_info* line = EditGetVisline(para, index);
    if (line == NULL) {
        return 0;
    }
    struct visline_info* next = EditGetVisline(para, index + 1);
    size_t end = next != NULL ? next->start_index_rel_para : para->text_len;
    return end - line->start_index_rel_para;
}

/* Frees what the paragraph owns, and leaves it empty (it can be freed again, and is as if it had no text). */
pageable void EditFreeParagraph(struct paragraph* para) {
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

/*
 * Works out the lines of a paragraph that already has its text, for a page `page_width_px` wide (which replaces any it had, but
 * keeps the room it had for them). If this fails the lines are those that were done; every line has at least one character
 * in it and they are in order, so the paragraph can still be used, it just has less than it should on its last line.
 */
pageable int EditLayoutParagraph(struct paragraph* para, struct font* font, int page_width_px, int wrapmode) {
    if (para == NULL || font == NULL || para->text == NULL) {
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
    size_t len = para->text_len;

    para->vislines_used = 0;
    size_t pos = 0;
    while (true) {
        char* line = para->text + pos;
        struct rect bounds;
        int chars;
        int err = CdGetTextLineBounds(font, line, (struct point) {0, 0}, max_width, &bounds, flags, &chars, 0);
        int bytes = 0;
        if (err == 0) {
            err = EditBytesInChars(line, chars, &bytes);
        }
        if (err != 0) {
            return err;
        }
        int width = bounds.w < 0 ? INT16_MAX : bounds.w;
        size_t end = pos + (size_t) bytes;

        if (para->text[end] != 0 && para->text[end] != '\n') {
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
                    return err;
                }
                end = pos + (size_t) one;
            }
            if (wrapmode == EDIT_WRAP_WORD) {
                /* The spaces after the last word are left on this line, not put at the start of the next. */
                while (para->text[end] == ' ') {
                    ++end;
                }
            }
        }
        if (para->text[end] == '\n') {
            ++end;      /* (the newline that ends the paragraph is the end of its last line) */
        }

        err = EditAddVisline(para, pos, width);
        if (err != 0) {
            return err;
        }
        if (end >= len) {
            break;
        }
        pos = end;
    }
    return 0;
}

export pageable int EditComputeParagraphFromText(char* text, struct font* font, struct paragraph* out, int page_width_px, int wrapmode) {
    if (text == NULL || font == NULL || out == NULL) {
        return EINVAL;
    }
    if (wrapmode != EDIT_WRAP_NONE && wrapmode != EDIT_WRAP_WORD && wrapmode != EDIT_WRAP_CHAR) {
        return EINVAL;
    }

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

    int err = EditLayoutParagraph(out, font, page_width_px, wrapmode);
    if (err != 0) {
        EditFreeParagraph(out);
    }
    return err;
}

/* The window's own data: set up by WM_CREATE, which puts it in the window's one extra pointer. */
static struct edit_data* EditGetData(struct window* win) {
    return win->extra_ptrs[0];
}

/* How wide the lines can be, given how wide the window is. */
static int EditPageWidth(struct window* win) {
    int w = win->local_client_bound.w - 2 * EDIT_MARGIN_PX;
    return w < 0 ? 0 : w;
}

static pageable void EditFreeParagraphArray(struct paragraph* paras, int count) {
    if (paras == NULL) {
        return;
    }
    for (int i = 0; i < count; ++i) {
        EditFreeParagraph(&paras[i]);
    }
    FreeHeap(paras);
}

/*
 * Makes the paragraphs for some text. Each ends with a newline, except the last one, which is whatever is after the final
 * newline (so text that ends with one has an empty paragraph at the end, and there is always at least one paragraph). Nothing is
 * changed if this fails.
 */
static pageable int EditBuildParagraphs(const char* text, struct font* font, int page_width_px, int wrapmode,
    struct paragraph** paras_out, int* count_out) {

    int allocated = 8;
    int count = 0;
    struct paragraph* paras = AllocHeap((size_t) allocated * sizeof(struct paragraph));
    if (paras == NULL) {
        return ENOMEM;
    }

    const char* next = text;
    while (true) {
        if (count == allocated) {
            if (allocated > INT_MAX / 2 / (int) sizeof(struct paragraph)) {
                EditFreeParagraphArray(paras, count);
                return ENOMEM;
            }
            struct paragraph* grown = ReallocHeap(paras, (size_t) allocated * 2 * sizeof(struct paragraph));
            if (grown == NULL) {
                EditFreeParagraphArray(paras, count);
                return ENOMEM;
            }
            paras = grown;
            allocated *= 2;
        }
        int err = EditComputeParagraphFromText((char*) next, font, &paras[count], page_width_px, wrapmode);
        if (err != 0) {
            EditFreeParagraphArray(paras, count);
            return err;
        }
        struct paragraph* para = &paras[count++];
        next += para->text_len;
        if (para->text_len == 0 || para->text[para->text_len - 1] != '\n') {
            break;      /* that was the end of the text */
        }
    }
    *paras_out = paras;
    *count_out = count;
    return 0;
}

/* Lays all the paragraphs out again if the window has changed width since they were. */
static pageable void EditEnsureLayout(struct window* win, struct edit_data* ed) {
    int width = EditPageWidth(win);
    if (width == ed->visible_width) {
        return;
    }
    for (int i = 0; i < ed->num_paragraphs; ++i) {
        /* If it runs out of memory the paragraph is left with fewer lines, which is drawn as it is. */
        EditLayoutParagraph(&ed->paragraphs[i], ed->font, width, ed->wrapmode);
    }
    ed->visible_width = width;
}

/*
 * Finds which paragraphs have any of the rows of pixels from `vis_y_start` up to (not including) `vis_y_end` in them, when every
 * line is `lineheight` tall and they start at the top. The paragraphs are start_para up to but not including end_para (which
 * is the same if none are), and `start_para_y` is where the first one starts (which is never after vis_y_start).
 */
static pageable void EditGetVisibleParagraphs(struct edit_data* ed, int lineheight, int vis_y_start, int vis_y_end, 
    int* start_para, int* end_para, int* start_para_y) {

    int y = 0;
    int first = ed->num_paragraphs;
    int first_y = y;
    int i = 0;
    for (; i < ed->num_paragraphs; ++i) {
        int bottom = y + ed->paragraphs[i].vislines_used * lineheight;
        if (bottom > vis_y_start) {
            first = i;
            first_y = y;
            break;
        }
        y = bottom;
    }
    int last = first;
    for (i = first; i < ed->num_paragraphs && y < vis_y_end; ++i) {
        y += ed->paragraphs[i].vislines_used * lineheight;
        last = i + 1;
    }
    *start_para = first;
    *end_para = last;
    *start_para_y = first_y;
}

/* Draws one line, which is `len` bytes of the paragraph from `start`. */
static pageable void EditDrawLine(struct dc* dc, struct edit_data* ed, struct paragraph* para, size_t start, size_t len, int y) {
    /* The text is the paragraph's own, with the rest of it after this line, so it is ended here for a moment. */
    char saved = para->text[start + len];
    para->text[start + len] = 0;
    CdDrawTextLine(
        dc,
        ed->font,
        para->text + start,
        (struct point) {.x = EDIT_MARGIN_PX, .y = y},
        -1,
        CdEverythingRegion(),
        BlackColour(),
        EDIT_LAYOUT_FLAGS | TEXTLINEOUT_TOP | TEXTLINEOUT_LEFT,
        NULL,
        0
    );
    para->text[start + len] = saved;
}

export pageable void EditPaint(struct window* win) {
    struct dc* dc = WmBeginPaint(win);
    if (dc == NULL) {
        return;     /* out of memory; the window stays dirty */
    }
    /* WM_ERASEBKGND already happened (in WmBeginPaint). So we can focus on actually rendering. */

    WmDrawBorder(dc, win->local_win_bound.w, win->local_win_bound.h);

    struct edit_data* ed = EditGetData(win);
    if (ed != NULL && ed->font != NULL && ed->lineheight > 0) {
        EditEnsureLayout(win, ed);
        ed->visible_end_y = ed->visible_start_y + win->local_client_bound.h;

        /* Only the lines that can be seen are looked at, or drawn. */
        int start_para_idx, end_para_idx, y;
        EditGetVisibleParagraphs(ed, ed->lineheight, ed->visible_start_y - EDIT_MARGIN_PX, ed->visible_end_y, 
            &start_para_idx, &end_para_idx, &y);

        for (int p = start_para_idx; p < end_para_idx; ++p) {
            struct paragraph* para = &ed->paragraphs[p];
            for (int line = 0; line < para->vislines_used; ++line, y += ed->lineheight) {
                int screen_y = y - ed->visible_start_y + EDIT_MARGIN_PX;
                if (screen_y + ed->lineheight <= 0 || screen_y >= win->local_client_bound.h) {
                    continue;
                }
                struct visline_info* info = EditGetVisline(para, line);
                EditDrawLine(dc, ed, para, info->start_index_rel_para, EditGetVislineLength(para, line), screen_y);
            }
        }
    }

    WmEndPaint(win, dc);
} 

/* Replaces all of the text. */
static pageable int EditSetText(struct window* win, struct edit_data* ed, const char* text) {
    if (text == NULL) {
        return EINVAL;
    }
    int width = EditPageWidth(win);
    struct paragraph* paras;
    int count;
    int err = EditBuildParagraphs(text, ed->font, width, ed->wrapmode, &paras, &count);
    if (err != 0) {
        return err;     /* the old text is as it was */
    }
    EditFreeParagraphArray(ed->paragraphs, ed->num_paragraphs);
    ed->paragraphs = paras;
    ed->num_paragraphs = count;
    ed->paragraphs_allocated = count;
    ed->visible_width = width;
    ed->visible_start_y = 0;
    WmInvalidateWindow(win, true);
    return 0;
}

static pageable size_t EditTextLength(struct edit_data* ed) {
    size_t total = 0;
    for (int i = 0; i < ed->num_paragraphs; ++i) {
        total += ed->paragraphs[i].text_len;
    }
    return total;
}

/* Copies the text out, as much as fits (with its terminator) in `max` bytes. */
static pageable void EditGetText(struct edit_data* ed, char* out, size_t max) {
    size_t used = 0;
    for (int i = 0; i < ed->num_paragraphs && used + 1 < max; ++i) {
        size_t n = ed->paragraphs[i].text_len;
        if (n > max - 1 - used) {
            n = max - 1 - used;
        }
        memcpy(out + used, ed->paragraphs[i].text, n);
        used += n;
    }
    out[used] = 0;
}

static pageable void EditCreate(struct window* win) {
    struct edit_data* ed = AllocHeap(sizeof(struct edit_data));
    if (ed == NULL) {
        return;     /* the window has no data, and doesn't do anything */
    }
    memset(ed, 0, sizeof(*ed));
    ed->font = WmGetSystemFont();
    ed->wrapmode = EDIT_WRAP_WORD;
    if (ed->font == NULL || (ed->lineheight = CdGetFontHeightPx(ed->font)) <= 0) {
        FreeHeap(ed);
        return;
    }
    /* Starts off empty, which is one paragraph with nothing in it. */
    if (EditSetText(win, ed, "") != 0) {
        FreeHeap(ed);
        return;
    }
    win->extra_ptrs[0] = ed;
}

/* There is no way to destroy a window yet; when there is, its data (EditFreeParagraphArray, and FreeHeap of the data) goes then. */

indirect export int WmEditWinProc(struct window* win, struct msg msg) {
    struct edit_data* ed = EditGetData(win);
    switch (msg.type) {
    case WM_PAINT:
        EditPaint(win);
        return 0;

    case WM_SETCURSOR:
        CdSetStandardCursor(CURSOR_TEXT);
        return 0;

    case WM_SETWINTEXT:
        return ed == NULL ? ENOMEM : EditSetText(win, ed, msg.p_arg);

    case WM_GETWINTEXT:
        if (msg.p_arg == NULL || msg.i_arg <= 0) {
            return EINVAL;
        }
        if (ed == NULL) {
            ((char*) msg.p_arg)[0] = 0;
            return 0;
        }
        EditGetText(ed, msg.p_arg, (size_t) msg.i_arg);
        return 0;

    case WM_GETWINTEXTLEN:
        return ed == NULL ? 0 : (int) EditTextLength(ed);

    case WM_CREATE:
        EditCreate(win);
        return 0;

    default:
        return WmDefaultWindowProcedure(win, msg);
    }
}

pageable void WmInitEditControl(void) {
    /* One extra pointer, for the edit_data. The whole window is client area: the control draws its own border, if it wants one. */
    WmCreateWindowClassEx(EDIT_CLASS_NAME, NULL, 1, NULL, NULL, WmEditWinProc, CS_ALLCLIENT, NULL);
}
