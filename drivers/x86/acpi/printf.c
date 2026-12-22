#include "glue.h"
#include <common.h>
#include <stdint.h>

/*
 * KeLogPrintf() only knows %d, %s, %c and %x, which is not what ACPICA's messages are written in (%u, %08X, %llX, %-8.8s,
 * ...). This formats into a buffer, and the buffer is what is logged. It is what the C library's vsnprintf() does for the
 * conversions that matter here (no floating point), and it always ends the output with a NUL.
 */

struct fmt_out {
    char* buf;
    size_t size;
    size_t pos;         /* how much there would be, even past the end of the buffer */
};

static pageable void FmtPut(struct fmt_out* o, char c) {
    if (o->pos + 1 < o->size) {
        o->buf[o->pos] = c;
    }
    o->pos++;
}

static pageable void FmtPad(struct fmt_out* o, char c, int count) {
    while (count-- > 0) {
        FmtPut(o, c);
    }
}

static pageable void FmtString(struct fmt_out* o, const char* s, size_t len, int width, bool left) {
    int pad = width > (int) len ? width - (int) len : 0;
    if (!left) {
        FmtPad(o, ' ', pad);
    }
    for (size_t i = 0; i < len; ++i) {
        FmtPut(o, s[i]);
    }
    if (left) {
        FmtPad(o, ' ', pad);
    }
}

static pageable void FmtNumber(struct fmt_out* o, uint64_t value, bool negative, unsigned base, bool upper, bool alt,
                      char sign_char, bool left, bool zero, int width, int precision) {
    char digits[24];
    int ndigits = 0;
    const char* alphabet = upper ? "0123456789ABCDEF" : "0123456789abcdef";

    if (value == 0 && precision == 0) {
        ndigits = 0;
    } else if (value == 0) {
        digits[ndigits++] = '0';
    } else {
        while (value != 0) {
            digits[ndigits++] = alphabet[value % base];
            value /= base;
        }
    }

    char prefix[3];
    int nprefix = 0;
    if (negative) {
        prefix[nprefix++] = '-';
    } else if (sign_char != 0) {
        prefix[nprefix++] = sign_char;
    }
    if (alt && base == 16 && ndigits != 0) {
        prefix[nprefix++] = '0';
        prefix[nprefix++] = upper ? 'X' : 'x';
    } else if (alt && base == 8 && (ndigits == 0 || digits[ndigits - 1] != '0')) {
        digits[ndigits++] = '0';
    }

    int zeros = precision > ndigits ? precision - ndigits : 0;
    int total = nprefix + zeros + ndigits;
    if (zero && !left && precision < 0 && width > total) {
        zeros += width - total;
        total = width;
    }
    int pad = width > total ? width - total : 0;

    if (!left) {
        FmtPad(o, ' ', pad);
    }
    for (int i = 0; i < nprefix; ++i) {
        FmtPut(o, prefix[i]);
    }
    FmtPad(o, '0', zeros);
    while (ndigits > 0) {
        FmtPut(o, digits[--ndigits]);
    }
    if (left) {
        FmtPad(o, ' ', pad);
    }
}

pageable int AcpicaVsnprintf(char* out, size_t size, const char* format, va_list args) {
    struct fmt_out o = { out, size, 0 };

    for (const char* p = format; *p != '\0'; ++p) {
        if (*p != '%') {
            FmtPut(&o, *p);
            continue;
        }
        ++p;

        bool left = false, plus = false, space = false, alt = false, zero = false;
        for (;; ++p) {
            if (*p == '-') left = true;
            else if (*p == '+') plus = true;
            else if (*p == ' ') space = true;
            else if (*p == '#') alt = true;
            else if (*p == '0') zero = true;
            else break;
        }

        int width = 0;
        if (*p == '*') {
            width = va_arg(args, int);
            if (width < 0) {
                left = true;
                width = -width;
            }
            ++p;
        } else {
            while (*p >= '0' && *p <= '9') {
                width = width * 10 + (*p - '0');
                ++p;
            }
        }

        int precision = -1;
        if (*p == '.') {
            ++p;
            precision = 0;
            if (*p == '*') {
                precision = va_arg(args, int);
                ++p;
            } else {
                while (*p >= '0' && *p <= '9') {
                    precision = precision * 10 + (*p - '0');
                    ++p;
                }
            }
        }

        int longness = 0;      /* -2 hh, -1 h, 0 none, 1 l (and z, t), 2 ll (and j) */
        for (;; ++p) {
            if (*p == 'h') longness = longness == -1 ? -2 : -1;
            else if (*p == 'l') longness = longness == 1 ? 2 : 1;
            else if (*p == 'z' || *p == 't') longness = 1;
            else if (*p == 'j' || *p == 'q') longness = 2;
            else break;
        }

        char conv = *p;
        if (conv == '\0') {
            break;
        }

        switch (conv) {
        case '%':
            FmtPut(&o, '%');
            break;

        case 'c':
            FmtString(&o, &(char) { (char) va_arg(args, int) }, 1, width, left);
            break;

        case 's': {
            const char* s = va_arg(args, const char*);
            if (s == NULL) {
                s = "(null)";
            }
            size_t len = 0;
            while (s[len] != '\0' && (precision < 0 || (int) len < precision)) {
                ++len;
            }
            FmtString(&o, s, len, width, left);
            break;
        }

        case 'd':
        case 'i': {
            int64_t v;
            if (longness == 2) v = va_arg(args, int64_t);
            else if (longness == 1) v = va_arg(args, long);
            else v = va_arg(args, int);
            if (longness == -1) v = (int16_t) v;
            if (longness == -2) v = (int8_t) v;
            bool neg = v < 0;
            uint64_t mag = neg ? (uint64_t) 0 - (uint64_t) v : (uint64_t) v;
            FmtNumber(&o, mag, neg, 10, false, false, plus ? '+' : (space ? ' ' : 0), left, zero, width, precision);
            break;
        }

        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            uint64_t v;
            if (longness == 2) v = va_arg(args, uint64_t);
            else if (longness == 1) v = va_arg(args, unsigned long);
            else v = va_arg(args, unsigned int);
            if (longness == -1) v = (uint16_t) v;
            if (longness == -2) v = (uint8_t) v;
            unsigned base = conv == 'u' ? 10 : (conv == 'o' ? 8 : 16);
            FmtNumber(&o, v, false, base, conv == 'X', alt, 0, left, zero, width, precision);
            break;
        }

        case 'p': {
            uint64_t v = (uint64_t) (size_t) va_arg(args, void*);
            FmtNumber(&o, v, false, 16, false, true, 0, left, false, width, precision);
            break;
        }

        default:
            /* Not something we know. Print it as it was written, so that it can be seen. */
            FmtPut(&o, '%');
            FmtPut(&o, conv);
            break;
        }
    }

    if (o.size != 0) {
        o.buf[o.pos < o.size ? o.pos : o.size - 1] = '\0';
    }
    return (int) o.pos;
}
