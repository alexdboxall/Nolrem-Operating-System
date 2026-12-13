#pragma once

#include <common.h>

/*
 * Writes the UTF-8 encoding of `cp` (1 to 4 bytes) to `out` and returns how many
 * bytes that was. Anything that isn't a valid code point (above U+10FFFF, or a
 * UTF-16 surrogate) is written as U+FFFD.
 */
size_t EncodeUtf8(uint32_t cp, char out[4]);

/*
 * Decodes the code point that starts at `str[*i]`, stores it in `*out`, and moves
 * `*i` past it. `str` must be null terminated, and `str[*i]` must not be the 
 * terminator.
 *
 * Returns 0, or EILSEQ if the bytes are not valid UTF-8 (including overlong
 * forms, surrogates and values above U+10FFFF), or EINVAL for a bad argument.
 * On an error, `*i` and `*out` are left alone.
 */
int DecodeUtf8(const char* str, int* i, uint32_t* out);
