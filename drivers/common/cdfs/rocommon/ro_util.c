/*
* ro_util.c - text and time conversions for the read only filesystems
*/

#include <common.h>
#include <string.h>
#include <utf8.h>
#include <rocommon/ro_common.h>

/* Writes a code point as UTF-8 if it fits in what is left. Returns the number of bytes, or -1. */
static int RoPutUtf8(uint32_t cp, char* out, size_t out_size, size_t at) {
    char encoded[4];
    size_t length = EncodeUtf8(cp, encoded);
    if (at + length + 1 > out_size) {       /* + 1 for the terminator */
        return -1;
    }
    memcpy(out + at, encoded, length);
    return (int) length;
}

int RoUtf16BEToUtf8(const uint8_t* in, size_t in_bytes, char* out, size_t out_size) {
    size_t at = 0;

    for (size_t i = 0; i + 1 < in_bytes; i += 2) {
        uint32_t cp = ((uint32_t) in[i] << 8) | in[i + 1];

        /* A surrogate pair is one character from beyond the first 64K. (A lone one becomes U+FFFD.) */
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < in_bytes) {
            uint32_t low = ((uint32_t) in[i + 2] << 8) | in[i + 3];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }

        int n = RoPutUtf8(cp, out, out_size, at);
        if (n < 0) {
            return -1;
        }
        at += (size_t) n;
    }

    if (at + 1 > out_size) {
        return -1;
    }
    out[at] = '\0';
    return (int) at;
}

int RoLatin1ToUtf8(const uint8_t* in, size_t in_bytes, char* out, size_t out_size) {
    size_t at = 0;

    for (size_t i = 0; i < in_bytes; ++i) {
        int n = RoPutUtf8(in[i], out, out_size, at);
        if (n < 0) {
            return -1;
        }
        at += (size_t) n;
    }

    if (at + 1 > out_size) {
        return -1;
    }
    out[at] = '\0';
    return (int) at;
}

/* Letters of the alphabet only (a name is UTF-8, and its other characters have to match exactly). */
static char RoFoldAscii(char c) {
    return (c >= 'a' && c <= 'z') ? (char) (c - 'a' + 'A') : c;
}

int RoNameMatch(const char* wanted, const char* actual) {
    if (!strcmp(wanted, actual)) {
        return 2;
    }
    while (*wanted != '\0' && RoFoldAscii(*wanted) == RoFoldAscii(*actual)) {
        ++wanted;
        ++actual;
    }
    return *wanted == '\0' && *actual == '\0' ? 1 : 0;
}

/*
* The number of days from 1 January 1970 to a date in the Gregorian calendar (the well known
* "days from civil" arithmetic). All of it is 32-bit.
*/
static int32_t RoDaysFromCivil(int32_t year, int32_t month, int32_t day) {
    year -= month <= 2;
    int32_t era = (year >= 0 ? year : year - 399) / 400;
    int32_t year_of_era = year - era * 400;
    int32_t day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int32_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;
}

uint64_t RoUnixTime(int year, int month, int day, int hour, int minute, int second, int tz_minutes) {
    if (year < 1970 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31
            || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60) {
        return 0;
    }

    int64_t seconds = (int64_t) RoDaysFromCivil(year, month, day) * 86400
            + hour * 3600 + minute * 60 + second - (int64_t) tz_minutes * 60;
    return seconds < 0 ? 0 : (uint64_t) seconds;
}
