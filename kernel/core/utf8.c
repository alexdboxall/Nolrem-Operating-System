#include <common.h>
#include <errno.h>

export userexec size_t EncodeUtf8(uint32_t cp, char out[4]) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        cp = 0xFFFD;
    }
    if (cp < 0x80) { 
        out[0] = (char) cp; 
        return 1; 
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

export userexec int DecodeUtf8(const char* str, int* i, uint32_t* out) {
    if (str == NULL || i == NULL || out == NULL || *i < 0) {
        return EINVAL;
    }

    const uint8_t* s = (const uint8_t*) str;
    int idx = *i;

    if (s[idx] == '\0') {
        return EINVAL;
    }

    uint8_t c0 = s[idx];

    // 1-byte sequence (ASCII: 0xxxxxxx)
    if (c0 < 0x80) {
        *out = c0;
        *i = idx + 1;
        return 0;
    }

    // 2-byte sequence (110xxxxx 10xxxxxx)
    if ((c0 & 0xE0) == 0xC0) {
        // Reject overlong encodings (C0, C1)
        if (c0 < 0xC2) {
            return EILSEQ;
        }
        unsigned char c1 = s[idx + 1];
        if ((c1 & 0xC0) != 0x80) {
            return EILSEQ;
        }
        *out = ((uint32_t)(c0 & 0x1F) << 6) |
                (uint32_t)(c1 & 0x3F);
        *i = idx + 2;
        return 0;
    }

    // 3-byte sequence (1110xxxx 10xxxxxx 10xxxxxx)
    if ((c0 & 0xF0) == 0xE0) {
        unsigned char c1 = s[idx + 1];
        if ((c1 & 0xC0) != 0x80) {
            return EILSEQ;
        }
        // Reject overlong encodings (E0 80..9F) and UTF-16 surrogates (ED A0..BF)
        if ((c0 == 0xE0 && c1 < 0xA0) || (c0 == 0xED && c1 >= 0xA0)) {
            return EILSEQ;
        }
        unsigned char c2 = s[idx + 2];
        if ((c2 & 0xC0) != 0x80) {
            return EILSEQ;
        }
        *out = ((uint32_t)(c0 & 0x0F) << 12) |
               ((uint32_t)(c1 & 0x3F) << 6)  |
                (uint32_t)(c2 & 0x3F);
        *i = idx + 3;
        return 0;
    }

    // 4-byte sequence (11110xxx 10xxxxxx 10xxxxxx 10xxxxxx)
    if ((c0 & 0xF8) == 0xF0) {
        // Reject out-of-range code points (> U+10FFFF)
        if (c0 > 0xF4) {
            return EILSEQ;
        }
        unsigned char c1 = s[idx + 1];
        if ((c1 & 0xC0) != 0x80) {
            return EILSEQ;
        }
        // Reject overlong (F0 80..8F) and > U+10FFFF (F4 90..BF)
        if ((c0 == 0xF0 && c1 < 0x90) || (c0 == 0xF4 && c1 >= 0x90)) {
            return EILSEQ;
        }
        unsigned char c2 = s[idx + 2];
        if ((c2 & 0xC0) != 0x80) {
            return EILSEQ;
        }
        unsigned char c3 = s[idx + 3];
        if ((c3 & 0xC0) != 0x80) {
            return EILSEQ;
        }
        *out = ((uint32_t)(c0 & 0x07) << 18) |
               ((uint32_t)(c1 & 0x3F) << 12) |
               ((uint32_t)(c2 & 0x3F) << 6)  |
                (uint32_t)(c3 & 0x3F);
        *i = idx + 4;
        return 0;
    }

    // Invalid leading byte (e.g., stray continuation byte 0x80..0xBF or 0xF5..0xFF)
    return EILSEQ;
}
