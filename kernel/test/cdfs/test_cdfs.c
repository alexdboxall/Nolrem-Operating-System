/*
 * Tests for the pure parts of the optical disc filesystem drivers (fs/rocommon, fs/iso9660, fs/udf):
 * the name conversions, the date conversions, and the parsing of the small on-disk structures.
 * Nothing here needs a disc or any threads. Call RunCdfsTests().
 */

#include <common.h>
#include <string.h>
#include <errno.h>
#include <_test.h>
#include <fs/rocommon/ro_common.h>
#include <fs/iso9660/iso_private.h>
#include <fs/udf/udf_private.h>

static void TestUtf16(void) {
    char out[32];

    /* "A", e-acute (2 bytes of UTF-8), euro sign (3), and U+1F600 as a surrogate pair (4) */
    static const uint8_t in[] = { 0x00, 0x41, 0x00, 0xE9, 0x20, 0xAC, 0xD8, 0x3D, 0xDE, 0x00 };
    static const uint8_t want[] = { 'A', 0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80, 0 };

    CHECK(RoUtf16BEToUtf8(in, sizeof(in), out, sizeof(out)) == 10);
    CHECK(memcmp(out, want, sizeof(want)) == 0);

    /* it has to fit, with the terminator */
    CHECK(RoUtf16BEToUtf8(in, sizeof(in), out, 10) < 0);
    CHECK(RoUtf16BEToUtf8(in, sizeof(in), out, 11) == 10);
    CHECK(RoUtf16BEToUtf8(in, 0, out, sizeof(out)) == 0);
    CHECK(out[0] == '\0');
}

static void TestLatin1(void) {
    char out[8];
    static const uint8_t in[] = { 'c', 'a', 'f', 0xE9 };

    CHECK(RoLatin1ToUtf8(in, sizeof(in), out, sizeof(out)) == 5);
    CHECK(strcmp(out, "caf\xC3\xA9") == 0);
    CHECK(RoLatin1ToUtf8(in, sizeof(in), out, 5) < 0);
}

static void TestNameMatch(void) {
    CHECK(RoNameMatch("abc", "abc") == 2);
    CHECK(RoNameMatch("ABC", "abc") == 1);
    CHECK(RoNameMatch("abd", "abc") == 0);
    CHECK(RoNameMatch("abc", "abcd") == 0);
    CHECK(RoNameMatch("", "a") == 0);
}

static void TestUnixTime(void) {
    CHECK(RoUnixTime(1970, 1, 1, 0, 0, 0, 0) == 0);
    CHECK(RoUnixTime(2000, 1, 1, 0, 0, 0, 0) == 946684800);
    CHECK(RoUnixTime(2001, 9, 9, 1, 46, 40, 0) == 1000000000);
    CHECK(RoUnixTime(2000, 3, 1, 0, 0, 0, 0) == 951868800);       /* after a leap day that is divisible by 400 */
    CHECK(RoUnixTime(2024, 2, 29, 0, 0, 0, 0) == 1709164800);
    CHECK(RoUnixTime(2100, 3, 1, 0, 0, 0, 0) == 4107542400ull);   /* 2100 isn't a leap year */

    /* a zone ahead of UTC is earlier in UTC */
    CHECK(RoUnixTime(1970, 1, 2, 1, 0, 0, 60) == 86400);
    CHECK(RoUnixTime(1970, 1, 1, 0, 0, 0, -60) == 3600);

    /* nonsense is nothing */
    CHECK(RoUnixTime(1969, 12, 31, 23, 59, 59, 0) == 0);
    CHECK(RoUnixTime(2000, 0, 1, 0, 0, 0, 0) == 0);
    CHECK(RoUnixTime(2000, 13, 1, 0, 0, 0, 0) == 0);
}

static void TestIsoNames(void) {
    char name[32];

    strcpy(name, "FILE.TXT;1");
    IsoStripVersion(name, true);
    CHECK(strcmp(name, "FILE.TXT") == 0);

    strcpy(name, "X.Y;12");
    IsoStripVersion(name, true);
    CHECK(strcmp(name, "X.Y") == 0);

    strcpy(name, "README.");
    IsoStripVersion(name, true);
    CHECK(strcmp(name, "README") == 0);

    strcpy(name, "README.;1");
    IsoStripVersion(name, true);
    CHECK(strcmp(name, "README") == 0);

    /* names of Joliet discs have no such thing: a trailing dot is a trailing dot */
    strcpy(name, "end.");
    IsoStripVersion(name, false);
    CHECK(strcmp(name, "end.") == 0);

    /* a semicolon with no version number after it is just part of the name */
    strcpy(name, "A;B");
    IsoStripVersion(name, true);
    CHECK(strcmp(name, "A;B") == 0);
    strcpy(name, "NAME;");
    IsoStripVersion(name, true);
    CHECK(strcmp(name, "NAME;") == 0);

    strcpy(name, "a");
    IsoStripVersion(name, true);
    CHECK(strcmp(name, "a") == 0);
}

static void TestIsoDate(void) {
    /* year-1900, month, day, hour, minute, second, zone in quarters of an hour */
    static const uint8_t utc[7] = { 100, 1, 1, 0, 0, 0, 0 };
    static const uint8_t ahead[7] = { 100, 1, 1, 1, 0, 0, 4 };
    static const uint8_t behind[7] = { 100, 1, 1, 0, 0, 0, (uint8_t) -4 };
    static const uint8_t blank[7] = { 0, 0, 0, 0, 0, 0, 0 };

    CHECK(IsoParseDate7(utc) == 946684800);
    CHECK(IsoParseDate7(ahead) == 946684800);
    CHECK(IsoParseDate7(behind) == 946684800 + 3600);
    CHECK(IsoParseDate7(blank) == 0);
}

static void TestIsoRecord(void) {
    uint8_t raw[40];
    struct iso_rec rec;

    memset(raw, 0, sizeof(raw));
    raw[0] = 34;
    raw[2] = 0x10; raw[3] = 0x20;               /* lba 0x2010 */
    raw[10] = 0x00; raw[11] = 0x08;             /* size 0x800 */
    raw[25] = ISO_FLAG_DIR;
    raw[32] = 1;                                /* a name of 1 byte (the 0 of "."), so no padding byte */

    CHECK(IsoParseRecord(raw, 34, &rec) == 0);
    CHECK(rec.lba == 0x2010);
    CHECK(rec.size == 0x800);
    CHECK(rec.flags == ISO_FLAG_DIR);
    CHECK(rec.name_length == 1);
    CHECK(rec.su_length == 0);

    /* with a name of an even length, there's a padding byte, and then the system use area */
    raw[0] = 40;
    raw[32] = 2; raw[33] = 'A'; raw[34] = 'B';
    CHECK(IsoParseRecord(raw, 40, &rec) == 0);
    CHECK(rec.su == raw + 36);
    CHECK(rec.su_length == 4);

    /* too short, longer than there is, and a name that doesn't fit */
    CHECK(IsoParseRecord(raw, 33, &rec) != 0);
    raw[0] = 33;
    CHECK(IsoParseRecord(raw, 40, &rec) != 0);
    raw[0] = 40;
    CHECK(IsoParseRecord(raw, 39, &rec) != 0);
    raw[32] = 200;
    CHECK(IsoParseRecord(raw, 40, &rec) != 0);
}

static void MakeTag(uint8_t* tag, uint16_t ident, uint32_t location) {
    memset(tag, 0, 16);
    tag[0] = (uint8_t) ident; tag[1] = (uint8_t) (ident >> 8);
    tag[2] = 3;
    tag[12] = (uint8_t) location; tag[13] = (uint8_t) (location >> 8);
    tag[14] = (uint8_t) (location >> 16); tag[15] = (uint8_t) (location >> 24);
    tag[4] = UdfTagChecksum(tag);
}

static void TestUdfTag(void) {
    uint8_t tag[16];
    uint16_t ident = 0;

    MakeTag(tag, UDF_TAG_AVDP, 256);
    CHECK(UdfTagValid(tag, 256, &ident));
    CHECK(ident == UDF_TAG_AVDP);
    CHECK(UdfTagValid(tag, UDF_ANY_LOCATION, NULL));

    /* it is for a different block than where it is */
    CHECK(!UdfTagValid(tag, 257, NULL));

    /* damaged */
    tag[7] ^= 1;
    CHECK(!UdfTagValid(tag, 256, NULL));
    tag[7] ^= 1;

    /* the checksum byte itself isn't part of the sum */
    uint8_t sum = tag[4];
    tag[4] = 0;
    CHECK(UdfTagChecksum(tag) == sum);

    /* blank blocks (all zero) have a good checksum, but aren't descriptors */
    memset(tag, 0, sizeof(tag));
    CHECK(!UdfTagValid(tag, UDF_ANY_LOCATION, NULL));
}

static void TestUdfCs0(void) {
    char out[16];
    static const uint8_t latin[] = { 8, 'a', 'b', 0xE9 };
    static const uint8_t wide[] = { 16, 0x00, 'a', 0x20, 0xAC };
    static const uint8_t bad[] = { 9, 'a' };

    CHECK(UdfDecodeCS0(latin, sizeof(latin), out, sizeof(out)) == 0);
    CHECK(strcmp(out, "ab\xC3\xA9") == 0);

    CHECK(UdfDecodeCS0(wide, sizeof(wide), out, sizeof(out)) == 0);
    CHECK(strcmp(out, "a\xE2\x82\xAC") == 0);

    CHECK(UdfDecodeCS0(bad, sizeof(bad), out, sizeof(out)) != 0);
    CHECK(UdfDecodeCS0(latin, 0, out, sizeof(out)) == 0);
    CHECK(out[0] == '\0');
    CHECK(UdfDecodeCS0(latin, sizeof(latin), out, 3) != 0);
}

static void TestUdfTimestamp(void) {
    /* type and zone, year, month, day, hour, minute, second, and the fractions */
    uint8_t t[12] = { 0x00, 0x10, 0xD1, 0x07, 9, 9, 1, 46, 40, 0, 0, 0 };

    CHECK(UdfTimestamp(t) == 1000000000);

    /* 02:46:40 in a zone that's an hour ahead */
    t[0] = 60; t[1] = 0x10; t[6] = 2;
    CHECK(UdfTimestamp(t) == 1000000000);

    /* 00:46:40 an hour behind (a zone is 12 bits, two's complement) */
    t[0] = (uint8_t) (-60 & 0xFF); t[1] = 0x10 | (uint8_t) ((-60 >> 8) & 0x0F); t[6] = 0;
    CHECK(UdfTimestamp(t) == 1000000000);

    /* "no zone given" is taken as UTC */
    t[0] = 0x01; t[1] = 0x18; t[6] = 1;
    CHECK(UdfTimestamp(t) == 1000000000);
}

static void TestUdfSymlink(void) {
    char out[64];

    /* ../x/y */
    static const uint8_t up[] = { 3, 0, 0, 0,  5, 2, 0, 0, 8, 'x',  5, 2, 0, 0, 8, 'y' };
    CHECK(UdfSymlinkTarget(up, sizeof(up), out, sizeof(out)) == 6);
    CHECK(strcmp(out, "../x/y") == 0);

    /* /u */
    static const uint8_t abs[] = { 2, 0, 0, 0,  5, 2, 0, 0, 8, 'u' };
    CHECK(UdfSymlinkTarget(abs, sizeof(abs), out, sizeof(out)) == 2);
    CHECK(strcmp(out, "/u") == 0);

    /* just the root */
    static const uint8_t root[] = { 2, 0, 0, 0 };
    CHECK(UdfSymlinkTarget(root, sizeof(root), out, sizeof(out)) == 1);
    CHECK(strcmp(out, "/") == 0);

    /* ./a/../b */
    static const uint8_t mix[] = { 4, 0, 0, 0,  5, 2, 0, 0, 8, 'a',  3, 0, 0, 0,  5, 2, 0, 0, 8, 'b' };
    CHECK(UdfSymlinkTarget(mix, sizeof(mix), out, sizeof(out)) == 8);
    CHECK(strcmp(out, "./a/../b") == 0);

    /* a component that says it's longer than there is, and one that doesn't fit */
    static const uint8_t cut[] = { 5, 9, 0, 0, 8, 'a' };
    CHECK(UdfSymlinkTarget(cut, sizeof(cut), out, sizeof(out)) < 0);
    CHECK(UdfSymlinkTarget(up, sizeof(up), out, 4) < 0);
}

export void RunCdfsTests(void) {
    RUN_TEST(TestUtf16);
    RUN_TEST(TestLatin1);
    RUN_TEST(TestNameMatch);
    RUN_TEST(TestUnixTime);
    RUN_TEST(TestIsoNames);
    RUN_TEST(TestIsoDate);
    RUN_TEST(TestIsoRecord);
    RUN_TEST(TestUdfTag);
    RUN_TEST(TestUdfCs0);
    RUN_TEST(TestUdfTimestamp);
    RUN_TEST(TestUdfSymlink);
}
