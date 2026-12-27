#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "format.h"

struct run { uint8_t size, count; };

static const struct run runs_a[] = {      /* everything before frac_digits */
    {32, 1},                              /* name */
    {8, 1},                               /* thousands_sep */
    {28, 1},                              /* grouping */
    {16, 3},                              /* currency_symbol, int_curr_symbol, currency_space */
    {8, 2},                               /* mon_decimal_point, mon_thousands_sep */
    {32, 1},                              /* mon_grouping */
    {16, 2},                              /* positive_sign, negative_sign */
};
static const struct run runs_b[] = {      /* everything after the int8_t block */
    {32, 7},                              /* abday */
    {64, 7},                              /* day */
    {32, 12},                             /* abmon */
    {64, 12},                             /* mon */
    {32, 2},                              /* am_pm */
    {64, 4},                              /* d_t_fmt, d_fmt, t_fmt, t_fmt_ampm */
};

/* Every string, in field order, each one terminated by its own '\0'. */
static const char strings[] =
    "en-AU\0"
    ",\0"                                 /* thousands_sep */
    "\3\0"                                /* grouping: 3,3,3... */
    "$\0"                                 /* currency_symbol */
    "AUD \0"                              /* int_curr_symbol */
    "\0"                                  /* currency_space */
    ".\0"                                 /* mon_decimal_point */
    ",\0"                                 /* mon_thousands_sep */
    "\3\0"                                /* mon_grouping */
    "\0"                                  /* positive_sign */
    "-\0"                                 /* negative_sign */

    "Sun\0Mon\0Tue\0Wed\0Thu\0Fri\0Sat\0"
    "Sunday\0Monday\0Tuesday\0Wednesday\0Thursday\0Friday\0Saturday\0"
    "Jan\0Feb\0Mar\0Apr\0May\0Jun\0Jul\0Aug\0Sep\0Oct\0Nov\0Dec\0"
    "January\0February\0March\0April\0May\0June\0July\0August\0September\0October\0November\0December\0"
    "am\0pm\0"
    "%a %d %b %Y %H:%M:%S\0"              /* d_t_fmt */
    "%d/%m/%Y\0"                          /* d_fmt */
    "%H:%M:%S\0"                          /* t_fmt */
    "%I:%M:%S %p\0";                      /* t_fmt_ampm */

static const int8_t money[14] = {
    2, 2,                                 /* frac_digits, int_frac_digits */
    1, 0, 1,                              /* p_cs_precedes, p_sep_by_space, p_sign_posn:  $1.00  */
    1, 0, 1,                              /* n_cs_precedes, n_sep_by_space, n_sign_posn:  -$1.00 */
    1, 0, 1,                              /* int_p_*:  AUD 1.00 */
    1, 0, 1,                              /* int_n_*:  -AUD 1.00 */
};

_Static_assert(offsetof(struct locale, frac_digits) == 32 + 8 + 28 + 16 * 3 + 8 * 2 + 32 + 16 * 2, "runs_a is out of date");
_Static_assert(offsetof(struct locale, abday) == offsetof(struct locale, frac_digits) + sizeof money, "money[] is out of date");
_Static_assert(sizeof(struct locale) == offsetof(struct locale, abday) + 7 * 32 + 7 * 64 + 12 * 32 + 12 * 64 + 2 * 32 + 4 * 64, "runs_b is out of date");

static const char* put_runs(char* dst, const char* src, const struct run* r, size_t n)
{
    for (; n; --n, ++r) {
        for (unsigned i = 0; i < r->count; ++i) {
            char* d = dst;
            while ((*d = *src++)) {       /* the destination is already zero, so the terminator needs no copy */
                ++d;
            }
            dst += r->size;
        }
    }
    return src;
}

void LoadAustralianLocale(struct locale* l) {
    char* p = (char*) l;
    memset(l, 0, sizeof *l);

    const char* s = strings;
    s = put_runs(p, s, runs_a, sizeof runs_a / sizeof *runs_a);
    memcpy(p + offsetof(struct locale, frac_digits), money, sizeof money);
    put_runs(p + offsetof(struct locale, abday), s, runs_b, sizeof runs_b / sizeof *runs_b);
}
