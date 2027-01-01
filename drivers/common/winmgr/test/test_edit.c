/*
 * Tests for the edit control (controls/edit/edit.c): the text going in and coming out through the window messages, and
 * the lines being laid out again when the window changes width. The windows have no app and are left behind when it is
 * done (there is no way to destroy a window yet). Call RunEditControlTests() once the window manager is running; it is not
 * part of the driver (the Makefile leaves out test/).
 */

#include <common.h>
#include <log.h>
#include <errno.h>
#include <string.h>
#include <_WINMGR/api.h>
#include <_WINMGR/winmgr_internal.h>
#include "../controls/edit/edit_internal.h"

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++failures;                                                         \
            KeLogPrintf("EDIT CONTROL TEST FAILED: %s (line %d)\n", #cond, __LINE__);   \
        }                                                                       \
    } while (0)

static struct window* Make(struct window* parent, const char* cls, int x, int y, int w, int h) {
    return WmCreateWindow(NULL, parent, cls, (struct rect) {.x = x, .y = y, .w = w, .h = h}, WS_DEFAULT_CLIP, true);
}

static int SetText(struct window* win, const char* text) {
    return WmDispatchMessage((struct msg) {.win = win, .type = WM_SETWINTEXT, .p_arg = (void*) text});
}

static size_t TextLen(struct window* win) {
    return (size_t) WmDispatchMessage((struct msg) {.win = win, .type = WM_GETWINTEXTLEN});
}

static int GetText(struct window* win, char* buf, size_t max) {
    return WmDispatchMessage((struct msg) {.win = win, .type = WM_GETWINTEXT, .p_arg = buf, .i_arg = (int) max});
}

static int TotalLines(struct edit_data* ed) {
    int total = 0;
    for (int i = 0; i < ed->num_paragraphs; ++i) {
        total += ed->paragraphs[i].vislines_used;
    }
    return total;
}

/* Puts the text in, and checks that the same comes out, and that it is in the right number of paragraphs. */
static void RoundTrip(struct window* win, const char* text, int expect_paragraphs) {
    struct edit_data* ed = win->extra_ptrs[0];
    int err = SetText(win, text);
    if (err != 0) {
        KeLogPrintf("EDIT CONTROL TEST: SetText(\"%s\") gave %d\n", text, err);
    }
    CHECK(err == 0);
    CHECK(ed->num_paragraphs == expect_paragraphs);
    CHECK(TextLen(win) == strlen(text));
    char buf[400];
    CHECK(GetText(win, buf, sizeof(buf)) == 0);
    CHECK(strcmp(buf, text) == 0);
}

void RunEditControlTests(void) {
    failures = 0;
    struct window* top = Make(WmGetDesktop(), NULL, 470, 370, 300, 200);
    struct window* win = top == NULL ? NULL : Make(top, ".edit", 10, 10, 200, 100);
    CHECK(win != NULL);
    if (win == NULL) {
        return;
    }
    struct edit_data* ed = win->extra_ptrs[0];
    CHECK(ed != NULL);
    if (ed == NULL) {
        KeLogPrintf("edit control tests: no edit data (no font?)\n");
        return;
    }

    /* Starts with nothing, which is one empty paragraph. */
    CHECK(ed->num_paragraphs == 1 && ed->paragraphs[0].text_len == 0 && ed->paragraphs[0].vislines_used == 1);
    CHECK(TextLen(win) == 0);

    RoundTrip(win, "Hello", 1);
    RoundTrip(win, "Hello\nWorld", 2);
    RoundTrip(win, "Hello\nWorld\n", 3);            /* an empty paragraph after the last newline */
    RoundTrip(win, "\n\n\n", 4);
    RoundTrip(win, "", 1);

    /* A character that the font hasn't got can't be laid out, which is reported and leaves the text as it was (the system font
       has no accented letters at the moment, but if it gets them this is just a round trip like the others). */
    CHECK(SetText(win, "keep\nthis") == 0);
    int accented = SetText(win, "Caf\xC3\xA9 \xC3\xB6\n\xC3\xA9");
    if (accented == 0) {
        CHECK(ed->num_paragraphs == 2 && TextLen(win) == strlen("Caf\xC3\xA9 \xC3\xB6\n\xC3\xA9"));
    } else {
        CHECK(accented == EBFONT);
        CHECK(ed->num_paragraphs == 2 && TextLen(win) == 9);
    }

    /* Too small a buffer gets what fits, ended properly. */
    CHECK(SetText(win, "abcdefghij\nklm") == 0);
    char small[6];
    memset(small, 'x', sizeof(small));
    CHECK(GetText(win, small, 5) == 0);
    CHECK(strcmp(small, "abcd") == 0 && small[5] == 'x');
    CHECK(GetText(win, small, 0) == EINVAL);
    CHECK(GetText(win, NULL, 5) == EINVAL);

    /* Text that is no good leaves what was there. */
    CHECK(SetText(win, "a\xff" "b") != 0);
    CHECK(TextLen(win) == 14 && ed->num_paragraphs == 2);
    CHECK(SetText(win, NULL) == EINVAL);
    CHECK(TextLen(win) == 14);

    /* Long paragraphs wrap to the window, and are laid out again when it is a different width (which is when it is painted). */
    const char* text = "The quick brown fox jumps over the lazy dog, and then it carries on for a good while longer than that.\nShort";
    CHECK(SetText(win, text) == 0);
    CHECK(ed->num_paragraphs == 2);
    int narrow_lines = TotalLines(ed);
    CHECK(ed->paragraphs[0].vislines_used >= 3 && ed->paragraphs[1].vislines_used == 1);
    for (int p = 0; p < ed->num_paragraphs; ++p) {
        for (int l = 0; l < ed->paragraphs[p].vislines_used; ++l) {
            CHECK(EditGetVisline(&ed->paragraphs[p], l)->bounding_width_px <= win->local_client_bound.w);
        }
    }
    WmChangePosition(win, (struct rect) {.x = 10, .y = 10, .w = 280, .h = 100}, true, true);
    WmDispatchMessage((struct msg) {.win = win, .type = WM_PAINT});
    CHECK(TotalLines(ed) < narrow_lines);
    CHECK(ed->visible_width == win->local_client_bound.w - 2 * EDIT_MARGIN_PX);
    CHECK(TextLen(win) == strlen(text));            /* the text didn't change */
    WmChangePosition(win, (struct rect) {.x = 10, .y = 10, .w = 200, .h = 100}, true, true);
    WmDispatchMessage((struct msg) {.win = win, .type = WM_PAINT});
    CHECK(TotalLines(ed) == narrow_lines);

    if (failures == 0) {
        KeLogPrintf("edit control tests: ALL PASSED\n");
    } else {
        KeLogPrintf("edit control tests: %d FAILED\n", failures);
    }
}
