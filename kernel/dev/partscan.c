/*
 * dev/partscan.c - finding the partitions of a disk
 *
 * See include/partscan.h for what it does. The layout of what's on the disk:
 *
 * MBR (sector 0)
 *   0x000  boot code (446 bytes)
 *   0x1BE  four 16 byte entries:  +0 boot flag (0x80 active, 0x00 not, nothing else is allowed)
 *                                 +1 start CHS (3 bytes, no longer used)   +4 type
 *                                 +5 end CHS                               +8 start LBA (32 bits)
 *                                 +12 number of sectors (32 bits)
 *   0x1FE  0x55 0xAA
 *
 * EBR (the sector in front of each logical drive of an extended partition) is the same, but only the first two
 * entries mean anything: the first is the logical drive (its start is relative to this EBR), the second is the
 * next EBR (its start is relative to the start of the whole extended partition), or empty at the end.
 *
 * GPT
 *   sector 1   the header: "EFI PART", revision, header size, CRC of the header (with that field as 0), its own
 *              location, the backup header's location, the first and last sector that partitions can use,
 *              the disk GUID, where the entry array starts, how many entries, how big each is, and the CRC of
 *              the whole array
 *   entries    (usually 128 of 128 bytes, in sectors 2 to 33): type GUID, unique GUID, first sector, last sector
 *              (inclusive), attributes, and a UTF-16 name. A type GUID of zero is an unused entry.
 *   The last sector of the disk has the backup header, and the backup entries are just before it.
 */

#include <common.h>
#include <errno.h>
#include <string.h>
#include <heap.h>
#include <partscan.h>
#include <unaligned.h>

#define MBR_TABLE       0x1BE
#define MBR_ENTRIES     4
#define MAX_EBR_CHAIN   128

#define MBR_TYPE_EXTENDED_CHS   0x05
#define MBR_TYPE_EXTENDED_LBA   0x0F
#define MBR_TYPE_EXTENDED_LINUX 0x85
#define MBR_TYPE_PROTECTIVE     0xEE

#define GPT_MIN_HEADER          92
#define GPT_MAX_ENTRY_ARRAY     (1024 * 1024)
#define GPT_ATTR_LEGACY_BOOT    (1ull << 2)

/* CRC-32 (reflected, polynomial 0xEDB88320), a nibble at a time so there's no big table. */
export pageable uint32_t KeCrc32(uint32_t crc, const void* data, size_t length) {
    static const uint32_t pageablerodata table[16] = {
        0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
        0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C,
    };
    const uint8_t* p = data;

    crc = ~crc;
    for (size_t i = 0; i < length; ++i) {
        crc ^= p[i];
        crc = (crc >> 4) ^ table[crc & 15];
        crc = (crc >> 4) ^ table[crc & 15];
    }
    return ~crc;
}

/*
* ---------------------------------------------------------------------------
* MBR
* ---------------------------------------------------------------------------
*/

struct mbr_entry {
    bool empty;
    uint8_t boot;
    uint8_t type;
    uint32_t start;
    uint32_t sectors;
};

static pageable bool IsExtendedType(uint8_t type) {
    return type == MBR_TYPE_EXTENDED_CHS || type == MBR_TYPE_EXTENDED_LBA || type == MBR_TYPE_EXTENDED_LINUX;
}

/*
* Reads the four entries of a sector that has the 0x55 0xAA, and says whether they can be a partition table.
* This is stricter than it looks, because it is also how a boot sector of a filesystem (which has the same signature, and
* some of its code and text where the table would be) is told apart from a real MBR:
*   - the boot flag of each entry is exactly 0x00 or 0x80
*   - an entry that isn't all zero has a type, and starts after the MBR itself, and isn't empty
*   - the entries don't overlap (except that the protective entry of a hybrid MBR is allowed to)
*   - there's at least one entry
*/
static pageable bool MbrParse(const uint8_t* sector, struct mbr_entry* entries, bool* has_protective) {
    bool any = false;
    *has_protective = false;

    for (int i = 0; i < MBR_ENTRIES; ++i) {
        const uint8_t* e = sector + MBR_TABLE + 16 * i;
        struct mbr_entry* m = &entries[i];

        m->boot = e[0];
        m->type = e[4];
        m->start = ReadUnaligned32LE(e + 8);
        m->sectors = ReadUnaligned32LE(e + 12);

        m->empty = true;
        for (int j = 0; j < 16; ++j) {
            if (e[j] != 0) {
                m->empty = false;
            }
        }
        if (m->empty) {
            continue;
        }

        if ((m->boot != 0x00 && m->boot != 0x80) || m->type == 0 || m->start == 0 || m->sectors == 0) {
            return false;
        }
        if (m->type == MBR_TYPE_PROTECTIVE) {
            *has_protective = true;
        }
        any = true;
    }
    if (!any) {
        return false;
    }

    for (int i = 0; i < MBR_ENTRIES; ++i) {
        for (int j = i + 1; j < MBR_ENTRIES; ++j) {
            const struct mbr_entry* a = &entries[i];
            const struct mbr_entry* b = &entries[j];
            if (a->empty || b->empty || a->type == MBR_TYPE_PROTECTIVE || b->type == MBR_TYPE_PROTECTIVE) {
                continue;
            }
            uint64_t a_end = (uint64_t) a->start + a->sectors;
            uint64_t b_end = (uint64_t) b->start + b->sectors;
            if (a->start < b_end && b->start < a_end) {
                return false;
            }
        }
    }
    return true;
}

static pageable void AddMbrPartition(struct part_info* out, int* count, int max, const struct mbr_entry* e,
                            uint64_t first, bool logical, uint64_t total_sectors) {
    if (*count >= max) {
        return;
    }
    if (total_sectors != 0 && first + e->sectors > total_sectors) {
        return;     /* runs off the end of the disk (a disk image that was cut short, perhaps): not usable */
    }

    struct part_info* p = &out[(*count)++];
    memset(p, 0, sizeof(*p));
    p->first_lba = first;
    p->sectors = e->sectors;
    p->mbr_type = e->type;
    p->boot = (e->boot & 0x80) != 0;
    p->logical = logical;
}

/*
* The logical drives of an extended partition: each EBR says where its drive is, and where the next EBR is.
*/
static pageable int WalkExtended(part_read_fn read, void* context, uint64_t total_sectors,
                        uint64_t ext_start, uint64_t ext_sectors, uint8_t* sector,
                        struct part_info* out, int* count, int max) {
    uint64_t ext_end = ext_start + ext_sectors;
    uint64_t ebr = ext_start;

    for (int link = 0; link < MAX_EBR_CHAIN && *count < max; ++link) {
        if (total_sectors != 0 && ebr >= total_sectors) {
            break;
        }
        int status = read(context, ebr, 1, sector);
        if (status != 0) {
            /* a bad link in the chain only costs the drives after it */
            return link == 0 ? status : 0;
        }
        if (sector[510] != 0x55 || sector[511] != 0xAA) {
            break;
        }

        struct mbr_entry first, next;
        const uint8_t* e0 = sector + MBR_TABLE;
        const uint8_t* e1 = sector + MBR_TABLE + 16;
        first.boot = e0[0]; first.type = e0[4]; first.start = ReadUnaligned32LE(e0 + 8); first.sectors = ReadUnaligned32LE(e0 + 12);
        next.boot = e1[0]; next.type = e1[4]; next.start = ReadUnaligned32LE(e1 + 8); next.sectors = ReadUnaligned32LE(e1 + 12);

        if (first.type != 0 && first.sectors != 0 && !IsExtendedType(first.type)) {
            uint64_t start = ebr + first.start;
            if (start >= ext_start && start + first.sectors <= ext_end) {
                AddMbrPartition(out, count, max, &first, start, true, total_sectors);
            }
        }

        if (next.type == 0 || !IsExtendedType(next.type) || next.start == 0) {
            break;
        }
        uint64_t next_ebr = ext_start + next.start;
        if (next_ebr <= ebr || next_ebr >= ext_end) {
            break;      /* it has to go forward, or this would go round and round */
        }
        ebr = next_ebr;
    }
    return 0;
}

static pageable int ScanMbr(part_read_fn read, void* context, uint64_t total_sectors,
                   const struct mbr_entry* entries, uint8_t* sector, struct part_info* out, int max, int* count) {
    for (int i = 0; i < MBR_ENTRIES; ++i) {
        const struct mbr_entry* e = &entries[i];
        if (e->empty || IsExtendedType(e->type) || e->type == MBR_TYPE_PROTECTIVE) {
            continue;
        }
        AddMbrPartition(out, count, max, e, e->start, false, total_sectors);
    }

    /* Logical drives come after the primary ones (as numbers 5 and up do on other systems) */
    for (int i = 0; i < MBR_ENTRIES; ++i) {
        const struct mbr_entry* e = &entries[i];
        if (e->empty || !IsExtendedType(e->type)) {
            continue;
        }
        int status = WalkExtended(read, context, total_sectors, e->start, e->sectors, sector, out, count, max);
        if (status != 0) {
            return status;
        }
    }
    return 0;
}

/*
* ---------------------------------------------------------------------------
* GPT
* ---------------------------------------------------------------------------
*/

/* Reads and checks a GPT header from sector 'lba', and then its entries. Returns 0 only if they are all good. */
static pageable int GptRead(part_read_fn read, void* context, uint32_t sector_size, uint64_t total_sectors, uint64_t lba,
                   uint8_t* sector, uint8_t** entries_out, uint32_t* count_out, uint32_t* size_out,
                   uint64_t* first_usable, uint64_t* last_usable) {
    if (total_sectors != 0 && lba >= total_sectors) {
        return EINVAL;
    }
    int status = read(context, lba, 1, sector);
    if (status != 0) {
        return status;
    }
    if (memcmp(sector, "EFI PART", 8) != 0) {
        return EINVAL;
    }

    uint32_t revision = ReadUnaligned32LE(sector + 8);
    uint32_t header_size = ReadUnaligned32LE(sector + 12);
    uint32_t header_crc = ReadUnaligned32LE(sector + 16);

    if ((revision >> 16) != 1 || header_size < GPT_MIN_HEADER || header_size > sector_size) {
        return EINVAL;
    }

    /* the CRC is of the header with its own field as zero */
    uint8_t saved[4];
    memcpy(saved, sector + 16, 4);
    memset(sector + 16, 0, 4);
    uint32_t crc = KeCrc32(0, sector, header_size);
    memcpy(sector + 16, saved, 4);
    if (crc != header_crc) {
        return EINVAL;
    }

    uint64_t my_lba = ReadUnaligned64LE(sector + 24);
    uint64_t first = ReadUnaligned64LE(sector + 40);
    uint64_t last = ReadUnaligned64LE(sector + 48);
    uint64_t array_lba = ReadUnaligned64LE(sector + 72);
    uint32_t entry_count = ReadUnaligned32LE(sector + 80);
    uint32_t entry_size = ReadUnaligned32LE(sector + 84);
    uint32_t array_crc = ReadUnaligned32LE(sector + 88);

    if (my_lba != lba || first > last || first < 2 || (total_sectors != 0 && last >= total_sectors)) {
        return EINVAL;
    }
    /* entries are 128 bytes times a power of 2, though the specification allows other sizes in theory */
    if (entry_size < 128 || entry_size > 4096 || (entry_size & (entry_size - 1)) != 0 || entry_count == 0) {
        return EINVAL;
    }
    if (entry_count > GPT_MAX_ENTRY_ARRAY / entry_size) {
        return EINVAL;
    }
    if (array_lba < 2 || (total_sectors != 0 && array_lba >= total_sectors)) {
        return EINVAL;
    }

    uint32_t array_bytes = entry_count * entry_size;
    uint32_t array_sectors = (array_bytes + sector_size - 1) / sector_size;
    if (total_sectors != 0 && array_lba + array_sectors > total_sectors) {
        return EINVAL;
    }

    uint8_t* array = AllocHeap((size_t) array_sectors * sector_size);
    if (array == NULL) {
        return ENOMEM;
    }
    status = read(context, array_lba, array_sectors, array);
    if (status == 0 && KeCrc32(0, array, array_bytes) != array_crc) {
        status = EINVAL;
    }
    if (status != 0) {
        FreeHeap(array);
        return status;
    }

    *entries_out = array;
    *count_out = entry_count;
    *size_out = entry_size;
    *first_usable = first;
    *last_usable = last;
    return 0;
}

static pageable bool GuidIsZero(const uint8_t* g) {
    for (int i = 0; i < 16; ++i) {
        if (g[i] != 0) {
            return false;
        }
    }
    return true;
}

/* Returns 0 if a good GPT was found (and its partitions put in the list), EINVAL if not, or an error that matters. */
static pageable int ScanGpt(part_read_fn read, void* context, uint32_t sector_size, uint64_t total_sectors,
                   uint8_t* sector, struct part_info* out, int max, int* count) {
    uint8_t* entries = NULL;
    uint32_t entry_count = 0, entry_size = 0;
    uint64_t first_usable = 0, last_usable = 0;

    int status = GptRead(read, context, sector_size, total_sectors, 1, sector, &entries, &entry_count, &entry_size,
                         &first_usable, &last_usable);
    if (status != 0 && total_sectors > 2) {
        /* the copy at the start is no good: the one in the last sector will be */
        status = GptRead(read, context, sector_size, total_sectors, total_sectors - 1, sector, &entries, &entry_count,
                         &entry_size, &first_usable, &last_usable);
    }
    if (status != 0) {
        return status == ENOMEM ? ENOMEM : EINVAL;
    }

    for (uint32_t i = 0; i < entry_count && *count < max; ++i) {
        const uint8_t* e = entries + (size_t) i * entry_size;
        if (GuidIsZero(e)) {
            continue;
        }
        uint64_t first = ReadUnaligned64LE(e + 32);
        uint64_t last = ReadUnaligned64LE(e + 40);
        uint64_t attributes = ReadUnaligned64LE(e + 48);

        /* an entry that's outside of the area it is allowed to use isn't believed */
        if (first > last || first < first_usable || last > last_usable) {
            continue;
        }

        struct part_info* p = &out[(*count)++];
        memset(p, 0, sizeof(*p));
        p->first_lba = first;
        p->sectors = last - first + 1;
        memcpy(p->type_guid, e, 16);
        p->boot = (attributes & GPT_ATTR_LEGACY_BOOT) != 0;
    }

    FreeHeap(entries);
    return 0;
}

/*
* ---------------------------------------------------------------------------
* Finding which
* ---------------------------------------------------------------------------
*/

pageable int KeScanPartitionTable(
    part_read_fn read, void* context, uint32_t sector_size, uint64_t total_sectors,
    struct part_info* out, int max, int* count, enum part_scheme* scheme
) {
    *count = 0;
    *scheme = PART_SCHEME_NONE;

    /* the tables are laid out in 512 bytes, so a disk with sectors smaller than that has no table */
    if (sector_size < 512 || sector_size > 4096 || (sector_size & (sector_size - 1)) != 0 || max <= 0) {
        return 0;
    }

    uint8_t* sector = AllocHeap(sector_size);
    if (sector == NULL) {
        return ENOMEM;
    }

    int status = read(context, 0, 1, sector);
    if (status != 0) {
        FreeHeap(sector);
        return status;
    }

    struct mbr_entry mbr[MBR_ENTRIES];
    bool protective = false;
    bool mbr_good = false;
    if (sector[510] == 0x55 && sector[511] == 0xAA) {
        mbr_good = MbrParse(sector, mbr, &protective);
    }

    /*
    * A GPT is looked for if there's a protective partition, or if there isn't a usable MBR to take its place.
    * (A disk with a GPT and no protective MBR at all is wrong, but it's what a disk is left as when the
    * first sector is wiped, and the partitions are still there.) A good MBR with no protective entry wins over
    * a GPT header that's lying around, as that is what a disk looks like that was once GPT and was partitioned again.
    */
    if (protective || !mbr_good) {
        status = ScanGpt(read, context, sector_size, total_sectors, sector, out, max, count);
        if (status == 0) {
            *scheme = PART_SCHEME_GPT;
            FreeHeap(sector);
            return 0;
        }
        if (status != EINVAL) {
            FreeHeap(sector);
            return status;
        }
        *count = 0;
    }

    if (mbr_good) {
        /* (the sector buffer is reused for the EBRs, which is fine as the entries were copied out) */
        status = ScanMbr(read, context, total_sectors, mbr, sector, out, max, count);
        if (status != 0) {
            FreeHeap(sector);
            return status;
        }
        *scheme = PART_SCHEME_MBR;
    }

    FreeHeap(sector);
    return 0;
}
