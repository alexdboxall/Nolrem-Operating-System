/*
 * Tests for the partition table scanner (dev/partscan.c). It reads sectors through a callback, so these
 * use a pretend disk that is a few sectors that were written by the test and zeros everywhere else.
 * Nothing here needs a real device or any threads. Call RunPartscanTests().
 */

#include <common.h>
#include <string.h>
#include <errno.h>
#include <_test.h>
#include <partscan.h>

#define SECTOR      512
#define MAX_SPECIAL 24

struct fake_disk {
    uint64_t total;
    int count;
    uint64_t lba[MAX_SPECIAL];
    uint8_t data[MAX_SPECIAL][SECTOR];
};

static uint8_t* FakeSector(struct fake_disk* d, uint64_t lba) {
    for (int i = 0; i < d->count; ++i) {
        if (d->lba[i] == lba) {
            return d->data[i];
        }
    }
    CHECK(d->count < MAX_SPECIAL);
    d->lba[d->count] = lba;
    memset(d->data[d->count], 0, SECTOR);
    return d->data[d->count++];
}

indirect static int FakeRead(void* context, uint64_t lba, uint32_t count, void* buffer) {
    struct fake_disk* d = context;
    for (uint32_t s = 0; s < count; ++s) {
        uint8_t* out = (uint8_t*) buffer + (size_t) s * SECTOR;
        if (lba + s >= d->total) {
            return EIO;
        }
        memset(out, 0, SECTOR);
        for (int i = 0; i < d->count; ++i) {
            if (d->lba[i] == lba + s) {
                memcpy(out, d->data[i], SECTOR);
            }
        }
    }
    return 0;
}

static void PutLE32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (uint8_t) (v >> (8 * i)); }
static void PutLE64(uint8_t* p, uint64_t v) { PutLE32(p, (uint32_t) v); PutLE32(p + 4, (uint32_t) (v >> 32)); }

static void MbrEntry(uint8_t* sector, int index, uint8_t boot, uint8_t type, uint32_t start, uint32_t count) {
    uint8_t* e = sector + 0x1BE + 16 * index;
    memset(e, 0, 16);
    e[0] = boot;
    e[4] = type;
    PutLE32(e + 8, start);
    PutLE32(e + 12, count);
    sector[510] = 0x55;
    sector[511] = 0xAA;
}

static int Scan(struct fake_disk* d, struct part_info* out, int max, int* count, enum part_scheme* scheme) {
    return KeScanPartitionTable(FakeRead, d, SECTOR, d->total, out, max, count, scheme);
}

static void TestCrc32(void) {
    /* the standard check value */
    CHECK(KeCrc32(0, "123456789", 9) == 0xCBF43926u);
    CHECK(KeCrc32(0, "", 0) == 0);
    /* it can be done in pieces */
    uint32_t part = KeCrc32(0, "1234", 4);
    CHECK(KeCrc32(part, "56789", 5) == 0xCBF43926u);
}

static void TestMbr(void) {
    struct fake_disk d = { .total = 100000 };
    struct part_info p[8];
    int n;
    enum part_scheme s;

    uint8_t* mbr = FakeSector(&d, 0);
    MbrEntry(mbr, 0, 0x80, 0x06, 63, 20000);
    MbrEntry(mbr, 2, 0x00, 0x83, 30000, 5000);

    CHECK(Scan(&d, p, 8, &n, &s) == 0);
    CHECK(s == PART_SCHEME_MBR && n == 2);
    CHECK(p[0].first_lba == 63 && p[0].sectors == 20000 && p[0].mbr_type == 0x06 && p[0].boot && !p[0].logical);
    CHECK(p[1].first_lba == 30000 && p[1].sectors == 5000 && p[1].mbr_type == 0x83 && !p[1].boot);

    /* only as many as there's room for */
    CHECK(Scan(&d, p, 1, &n, &s) == 0 && n == 1 && p[0].first_lba == 63);

    /* a partition that goes past the end of the disk is left out; one that is in the disk is kept */
    MbrEntry(mbr, 1, 0x00, 0x83, 50000, 1000000);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && n == 2);

    /* ...unless the size of the disk isn't known */
    d.total = 100000;
    CHECK(KeScanPartitionTable(FakeRead, &d, SECTOR, 0, p, 8, &n, &s) == 0 && n == 3);
}

static void TestNotMbr(void) {
    struct fake_disk d = { .total = 2880 };
    struct part_info p[8];
    int n;
    enum part_scheme s;

    /*
     * The boot sector of a real FAT floppy (as made by mformat): the 0x55 0xAA is there, and where the table
     * would be there is something that looks like an active FAT12 partition, but one that starts at sector 0.
     */
    uint8_t* boot = FakeSector(&d, 0);
    boot[0] = 0xEB; boot[1] = 0x3C; boot[2] = 0x90;
    MbrEntry(boot, 0, 0x80, 0x01, 0, 2880);
    CHECK(Scan(&d, p, 8, &n, &s) == 0);
    CHECK(s == PART_SCHEME_NONE && n == 0);

    /* the other things that are wrong: a flag that isn't 0 or 0x80, overlap, no signature, nothing in it */
    d.total = 100000;
    boot = FakeSector(&d, 0);
    memset(boot, 0, SECTOR);
    MbrEntry(boot, 0, 0x01, 0x83, 100, 1000);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_NONE);

    memset(boot, 0, SECTOR);
    MbrEntry(boot, 0, 0, 0x83, 100, 1000);
    MbrEntry(boot, 1, 0, 0x83, 500, 1000);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_NONE);

    memset(boot, 0, SECTOR);
    MbrEntry(boot, 0, 0, 0x83, 100, 1000);
    boot[510] = 0;
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_NONE);

    memset(boot, 0, SECTOR);
    boot[510] = 0x55; boot[511] = 0xAA;
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_NONE);

    /* and a disk that can't be read is an error, not "no partitions" */
    d.total = 0;
    CHECK(Scan(&d, p, 8, &n, &s) != 0);
}

static void TestExtended(void) {
    struct fake_disk d = { .total = 1000000 };
    struct part_info p[8];
    int n;
    enum part_scheme s;

    MbrEntry(FakeSector(&d, 0), 0, 0x80, 0x0B, 63, 5000);
    MbrEntry(FakeSector(&d, 0), 1, 0, 0x0F, 10000, 200000);

    /* first drive: at 63 from its EBR (10000), then the next EBR at 3000 from the start of the extended partition */
    MbrEntry(FakeSector(&d, 10000), 0, 0, 0x83, 63, 1000);
    MbrEntry(FakeSector(&d, 10000), 1, 0, 0x05, 3000, 2063);
    MbrEntry(FakeSector(&d, 13000), 0, 0, 0x07, 63, 2000);

    CHECK(Scan(&d, p, 8, &n, &s) == 0);
    CHECK(s == PART_SCHEME_MBR && n == 3);
    CHECK(!p[0].logical && p[0].first_lba == 63);
    CHECK(p[1].logical && p[1].first_lba == 10063 && p[1].sectors == 1000 && p[1].mbr_type == 0x83);
    CHECK(p[2].logical && p[2].first_lba == 13063 && p[2].sectors == 2000 && p[2].mbr_type == 0x07);

    /* a chain that goes back on itself ends */
    MbrEntry(FakeSector(&d, 13000), 1, 0, 0x05, 0, 100);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && n == 3);
    MbrEntry(FakeSector(&d, 13000), 1, 0, 0x05, 3000, 100);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && n == 3);

    /* a drive that isn't inside the extended partition is not believed */
    MbrEntry(FakeSector(&d, 13000), 0, 0, 0x07, 63, 900000);
    MbrEntry(FakeSector(&d, 13000), 1, 0, 0, 0, 0);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && n == 2);
}

/* A GPT of one disk with entries as {first, last}, written at the start (and the end, if backup). */
static void WriteGpt(struct fake_disk* d, int entries, const uint64_t (*ranges)[2], bool backup) {
    uint64_t total = d->total;

    /* four slots of 128 bytes is exactly one sector */
    uint8_t array[SECTOR];
    memset(array, 0, sizeof(array));
    for (int i = 0; i < entries; ++i) {
        uint8_t* e = array + 128 * i;
        e[0] = 0xAF; e[1] = (uint8_t) (i + 1);             /* a type GUID that isn't zero */
        PutLE64(e + 32, ranges[i][0]);
        PutLE64(e + 40, ranges[i][1]);
        PutLE64(e + 48, i == 1 ? 4 : 0);                   /* the second is "legacy BIOS bootable" */
    }
    uint32_t array_crc = KeCrc32(0, array, 4 * 128);

    for (int copy = 0; copy < (backup ? 2 : 1); ++copy) {
        uint64_t my = copy == 0 ? 1 : total - 1;
        uint64_t other = copy == 0 ? total - 1 : 1;
        uint64_t array_lba = copy == 0 ? 2 : total - 2;

        uint8_t* h = FakeSector(d, my);
        memset(h, 0, SECTOR);
        memcpy(h, "EFI PART", 8);
        PutLE32(h + 8, 0x00010000);
        PutLE32(h + 12, 92);
        PutLE64(h + 24, my);
        PutLE64(h + 32, other);
        PutLE64(h + 40, 3);
        PutLE64(h + 48, total - 3);
        PutLE64(h + 72, array_lba);
        PutLE32(h + 80, 4);
        PutLE32(h + 84, 128);
        PutLE32(h + 88, array_crc);
        PutLE32(h + 16, KeCrc32(0, h, 92));

        memcpy(FakeSector(d, array_lba), array, SECTOR);
    }

    /* the protective MBR */
    MbrEntry(FakeSector(d, 0), 0, 0, 0xEE, 1, (uint32_t) (total - 1));
}

static void TestGpt(void) {
    static const uint64_t ranges[2][2] = { { 100, 199 }, { 1000, 1999 } };
    struct fake_disk d = { .total = 100000 };
    struct part_info p[8];
    int n;
    enum part_scheme s;

    WriteGpt(&d, 2, ranges, true);
    CHECK(Scan(&d, p, 8, &n, &s) == 0);
    CHECK(s == PART_SCHEME_GPT && n == 2);
    CHECK(p[0].first_lba == 100 && p[0].sectors == 100 && !p[0].boot && p[0].type_guid[0] == 0xAF && p[0].type_guid[1] == 1);
    CHECK(p[1].first_lba == 1000 && p[1].sectors == 1000 && p[1].boot && p[1].type_guid[1] == 2);

    /* the primary header is damaged: the copy at the end is used */
    uint8_t* h = FakeSector(&d, 1);
    h[40] ^= 0x55;
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_GPT && n == 2 && p[1].first_lba == 1000);

    /* the entries of the primary are damaged: the same */
    h[40] ^= 0x55;
    FakeSector(&d, 2)[3] ^= 0xFF;
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_GPT && n == 2);

    /* both are damaged: there's a protective partition and nothing else, so no partitions */
    FakeSector(&d, d.total - 2)[3] ^= 0xFF;
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && n == 0);

    /* if the size isn't known, the backup can't be found, but the primary is fine */
    FakeSector(&d, 2)[3] ^= 0xFF;
    CHECK(KeScanPartitionTable(FakeRead, &d, SECTOR, 0, p, 8, &n, &s) == 0 && s == PART_SCHEME_GPT && n == 2);

    /* a GPT with its first sector wiped is still a GPT */
    memset(FakeSector(&d, 0), 0, SECTOR);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_GPT && n == 2);

    /* ...but an MBR with a real partition (and no protective one) takes priority over a header that was left behind */
    MbrEntry(FakeSector(&d, 0), 0, 0, 0x83, 500, 100);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_MBR && n == 1 && p[0].first_lba == 500);
}

static void TestGptRanges(void) {
    /* entries that are outside of the usable area (3 to total-3), or backwards, are not believed */
    static const uint64_t ranges[4][2] = { { 1, 50 }, { 200, 100 }, { 300, 399 }, { 99990, 99999 } };
    struct fake_disk d = { .total = 100000 };
    struct part_info p[8];
    int n;
    enum part_scheme s;

    WriteGpt(&d, 4, ranges, true);
    CHECK(Scan(&d, p, 8, &n, &s) == 0 && s == PART_SCHEME_GPT && n == 1);
    CHECK(p[0].first_lba == 300 && p[0].sectors == 100);
}

export void RunPartscanTests(void) {
    RUN_TEST(TestCrc32);
    RUN_TEST(TestMbr);
    RUN_TEST(TestNotMbr);
    RUN_TEST(TestExtended);
    RUN_TEST(TestGpt);
    RUN_TEST(TestGptRanges);
}
