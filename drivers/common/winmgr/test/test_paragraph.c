/*
 * Tests for the edit control's paragraph layout (controls/edit/edit.c), in the system font. Call RunEditParagraphTests()
 * once the window manager is running (it needs the font, from the disk); it is not part of the driver (the Makefile
 * leaves out test/). Failures are logged and counted, so that this reports on a release build as well.
 */

#include <common.h>
#include <string.h>
#include <errno.h>
#include <log.h>
#include <_WINMGR/api.h>
#include <_WINMGR/winmgr_internal.h>
#include <CLIPDRAW/font/font_structures.h>
#include "../controls/edit/edit_internal.h"

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++failures;                                                         \
            KeLogPrintf("EDIT TEST FAILED: %s (line %d)\n", #cond, __LINE__);   \
        }                                                                       \
    } while (0)

extern struct font* WmGetSystemFont(void);

/* How wide the first `len` bytes of `str` are, on a line of their own. */
static int WidthOf(struct font* font, const char* str, size_t len) {
    char buf[600];
    if (len >= sizeof(buf)) {
        return -1;
    }
    memcpy(buf, str, len);
    buf[len] = 0;
    struct rect r;
    int chars;
    if (CdGetTextLineBounds(font, buf, (struct point) {0, 0}, -1, &r, EDIT_LAYOUT_FLAGS, &chars, 0) != 0) {
        return -1;
    }
    return r.w;
}

/* What has to be true of any layout: the lines cover the text, in order, each with a character in it, and break between characters. */
static void CheckStructure(struct paragraph* p, const char* what) {
    if (p->vislines_used < 1) {
        KeLogPrintf("EDIT TEST: no lines in %s\n", what);
        ++failures;
        return;
    }
    CHECK(p->vislines_used <= p->num_vislines_allocated);
    CHECK(p->num_vislines_allocated >= EDIT_INLINE_VISLINES);
    CHECK(p->num_vislines_allocated == EDIT_INLINE_VISLINES || p->more_vislines != NULL);
    CHECK(p->text != NULL && p->text[p->text_len] == 0 && p->text_allocated > p->text_len);
    CHECK(EditGetVisline(p, 0)->start_index_rel_para == 0);
    CHECK(EditGetVisline(p, p->vislines_used) == NULL);
    CHECK(EditGetVisline(p, -1) == NULL);
    size_t total = 0;
    for (int i = 0; i < p->vislines_used; ++i) {
        struct visline_info* v = EditGetVisline(p, i);
        size_t len = EditGetVislineLength(p, i);
        CHECK(v->start_index_rel_para == total);
        CHECK(len >= 1 || p->text_len == 0);
        /* Never in the middle of a UTF-8 character. */
        CHECK(v->start_index_rel_para >= p->text_len || ((uint8_t) p->text[v->start_index_rel_para] & 0xC0) != 0x80);
        /* A newline is only ever the last character of its line. */
        for (size_t j = 0; j + 1 < len; ++j) {
            CHECK(p->text[v->start_index_rel_para + j] != '\n');
        }
        total += len;
    }
    CHECK(total == p->text_len);
}

static void TestBasics(struct font* font) {
    struct paragraph p;
    CHECK(EditComputeParagraphFromText("", font, &p, 100, EDIT_WRAP_WORD) == 0);
    CheckStructure(&p, "empty");
    CHECK(p.text_len == 0 && p.vislines_used == 1 && EditGetVisline(&p, 0)->bounding_width_px == 0);
    EditFreeParagraph(&p);
    EditFreeParagraph(&p);          /* twice is fine */
    CHECK(p.text == NULL && p.vislines_used == 0);

    CHECK(EditComputeParagraphFromText("\n", font, &p, 100, EDIT_WRAP_WORD) == 0);
    CheckStructure(&p, "newline");
    CHECK(p.text_len == 1 && p.vislines_used == 1 && EditGetVisline(&p, 0)->bounding_width_px == 0);
    EditFreeParagraph(&p);

    /* Only the first paragraph is taken, and the text is the control's own copy. */
    char src[] = "abc\ndef";
    CHECK(EditComputeParagraphFromText(src, font, &p, 1000, EDIT_WRAP_WORD) == 0);
    CheckStructure(&p, "two paragraphs");
    CHECK(p.text_len == 4 && memcmp(p.text, "abc\n", 5) == 0 && p.vislines_used == 1);
    CHECK(p.text != src);
    src[0] = 'X';
    CHECK(p.text[0] == 'a');
    CHECK(EditGetVisline(&p, 0)->bounding_width_px == WidthOf(font, "abc", 3));
    EditFreeParagraph(&p);

    /* No newline at the end. */
    CHECK(EditComputeParagraphFromText("abc", font, &p, 1000, EDIT_WRAP_WORD) == 0);
    CheckStructure(&p, "no newline");
    CHECK(p.text_len == 3 && p.vislines_used == 1);
    EditFreeParagraph(&p);

    /* Bad arguments and bad text. */
    CHECK(EditComputeParagraphFromText(NULL, font, &p, 100, EDIT_WRAP_WORD) == EINVAL);
    CHECK(EditComputeParagraphFromText("a", NULL, &p, 100, EDIT_WRAP_WORD) == EINVAL);
    CHECK(EditComputeParagraphFromText("a", font, NULL, 100, EDIT_WRAP_WORD) == EINVAL);
    CHECK(EditComputeParagraphFromText("a", font, &p, 100, 99) == EINVAL);
    CHECK(EditComputeParagraphFromText("ab\xff" "cd", font, &p, 100, EDIT_WRAP_WORD) != 0);
    CHECK(p.text == NULL && p.more_vislines == NULL);
}

static void TestNoWrap(struct font* font) {
    const char* text = "The quick brown fox jumps over the lazy dog and keeps on running for a very long way indeed\n";
    struct paragraph p;
    CHECK(EditComputeParagraphFromText((char*) text, font, &p, 50, EDIT_WRAP_NONE) == 0);
    CheckStructure(&p, "no wrap");
    CHECK(p.vislines_used == 1);
    int w = WidthOf(font, text, strlen(text) - 1);
    CHECK(w > 50 && EditGetVisline(&p, 0)->bounding_width_px == w);
    EditFreeParagraph(&p);
}

/* Checks each line of a wrapped paragraph against the font: that it fits, and that it had to stop where it did. */
static void CheckWrapped(struct font* font, struct paragraph* p, int page, int mode, const char* what) {
    CheckStructure(p, what);
    for (int i = 0; i < p->vislines_used; ++i) {
        struct visline_info* v = EditGetVisline(p, i);
        const char* line = p->text + v->start_index_rel_para;
        size_t len = EditGetVislineLength(p, i);
        size_t shown = len;
        while (shown > 0 && (line[shown - 1] == '\n' || (mode == EDIT_WRAP_WORD && line[shown - 1] == ' '))) {
            --shown;
        }
        int w = WidthOf(font, line, shown);
        CHECK(w <= v->bounding_width_px);
        if (mode == EDIT_WRAP_CHAR) {
            CHECK(v->bounding_width_px == WidthOf(font, line, len - (line[len - 1] == '\n' ? 1 : 0)));
        }

        /* It fits, unless it is a single character (or a word, if breaking at words) that is too wide on its own. */
        bool single = true;
        for (size_t j = 1; j < shown; ++j) {
            if (mode == EDIT_WRAP_CHAR ? (((uint8_t) line[j] & 0xC0) != 0x80) : line[j] == ' ') {
                single = false;
            }
        }
        if (!single) {
            CHECK(v->bounding_width_px <= page);
        }

        /* And it stopped as soon as the next character wouldn't fit (a word, for words). */
        bool last = i == p->vislines_used - 1;
        if (!last && mode == EDIT_WRAP_CHAR && line[len - 1] != '\n') {
            int next_bytes = 1;
            while (((uint8_t) line[len + next_bytes] & 0xC0) == 0x80) {
                ++next_bytes;
            }
            CHECK(WidthOf(font, line, len + (size_t) next_bytes) > page);
        }
        if (!last && mode == EDIT_WRAP_WORD && line[len - 1] != '\n') {
            /* The next line starts a word (not a space), and had that word fitted here the line would have gone on. */
            CHECK(line[len] != ' ');
            size_t word_end = len;
            while (line[word_end] != 0 && line[word_end] != ' ' && line[word_end] != '\n') {
                ++word_end;
            }
            size_t lead = shown;                /* the text up to the end of the first word of the next line */
            CHECK(WidthOf(font, line, word_end) > page || lead == 0);
        }
    }
}

static void TestWrapping(struct font* font) {
    const char* text = "The quick brown fox jumps over the lazy dog and keeps on running for a very long way indeed, "
                       "past the hills and the rivers and the sea\n";
    for (int mode = EDIT_WRAP_WORD; mode <= EDIT_WRAP_CHAR; ++mode) {
        for (int page = 1; page <= 400; page += (page < 40 ? 3 : 37)) {
            struct paragraph p;
            CHECK(EditComputeParagraphFromText((char*) text, font, &p, page, mode) == 0);
            CheckWrapped(font, &p, page, mode, "wrapped");
            if (page == 1) {
                /* One character to a line at the narrowest (or one word, for words, as there are none of one character in this text but "a"). */
                CHECK(mode == EDIT_WRAP_WORD || p.vislines_used == (int) strlen(text) - 1);
            }
            EditFreeParagraph(&p);
        }
    }
}

static void TestGrowth(struct font* font) {
    /* Far more lines than there is room for in the paragraph itself, so that more_vislines is made and grown (16, 32, 64, ...). */
    char text[501];
    for (int i = 0; i < 500; ++i) {
        text[i] = 'a' + (i % 26);
    }
    text[500] = 0;
    struct paragraph p;
    CHECK(EditComputeParagraphFromText(text, font, &p, 14, EDIT_WRAP_CHAR) == 0);
    CheckWrapped(font, &p, 14, EDIT_WRAP_CHAR, "growth");
    if (p.vislines_used <= 100) {
        KeLogPrintf("EDIT TEST: growth made only %d lines\n", p.vislines_used);
    }
    CHECK(p.vislines_used > 100);
    CHECK(p.num_vislines_allocated >= p.vislines_used && p.more_vislines != NULL);
    EditFreeParagraph(&p);
}

static void TestHungSpaces(struct font* font) {
    /* "aaaa" fits exactly, and the spaces after it don't: all of them stay on its line, and the next word starts the next one. */
    const char* text = "aaaa     aaaa\n";
    int page = WidthOf(font, "aaaa", 4);
    struct paragraph p;
    CHECK(EditComputeParagraphFromText((char*) text, font, &p, page, EDIT_WRAP_WORD) == 0);
    CheckStructure(&p, "hung spaces");
    CHECK(p.vislines_used == 2);
    CHECK(EditGetVisline(&p, 1)->start_index_rel_para == 9);
    CHECK(EditGetVisline(&p, 0)->bounding_width_px == page);
    CHECK(EditGetVislineLength(&p, 0) == 9 && EditGetVislineLength(&p, 1) == 5);
    EditFreeParagraph(&p);

    /* Spaces up to the newline hang on the line, and the newline does not start an empty one. */
    const char* text2 = "aaaa     \n";
    CHECK(EditComputeParagraphFromText((char*) text2, font, &p, page, EDIT_WRAP_WORD) == 0);
    CheckStructure(&p, "hung spaces before newline");
    CHECK(p.vislines_used == 1);
    EditFreeParagraph(&p);
}

static void TestUtf8(struct font* font) {
    /* Multi-byte characters: indices are in bytes, and breaks are between characters. */
    const char* text = "h\xC3\xA9llo w\xC3\xB6rld \xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9 \xC3\xB6\xC3\xB6\xC3\xB6\xC3\xB6\n";
    for (int page = 5; page < 120; page += 7) {
        for (int mode = EDIT_WRAP_WORD; mode <= EDIT_WRAP_CHAR; ++mode) {
            struct paragraph p;
            int err = EditComputeParagraphFromText((char*) text, font, &p, page, mode);
            if (err == EBFONT) {
                return;     /* the font has no accented letters: nothing to test */
            }
            CHECK(err == 0);
            if (err == 0) {
                CheckStructure(&p, "utf8");
                EditFreeParagraph(&p);
            }
        }
    }
}

void RunEditParagraphTests(void) {
    failures = 0;
    struct font* font = WmGetSystemFont();
    if (font == NULL) {
        KeLogPrintf("edit paragraph tests: no system font\n");
        return;
    }
    TestBasics(font);
    TestNoWrap(font);
    TestWrapping(font);
    TestGrowth(font);
    TestHungSpaces(font);
    TestUtf8(font);
    if (failures == 0) {
        KeLogPrintf("edit paragraph tests: ALL PASSED\n");
    } else {
        KeLogPrintf("edit paragraph tests: %d FAILED\n", failures);
    }
}
