/*
* udf_icb.c - what UDF calls ICBs: turning a block address into a place on the disk, and a File Entry into a node
*
* A block is addressed by (partition reference, logical block number): which of the logical volume's
* partition maps, and the block in it. UdfMapBlock turns that into the number of a block on the disc, and
* this depends on the kind of map (see udf_private.h), then a File Entry is read from there and its allocation
* descriptors (which are also addresses, and so are mapped the same way) say where the file's data is.
*/

#include <common.h>
#include <errno.h>
#include <string.h>
#include <heap.h>
#include <sem.h>
#include <log.h>
#include <unaligned.h>
#include <fs/udf/udf_private.h>

/* An absurd number of indirect entries or continuations means the disc is damaged, and (more to the point) it might loop. */
#define UDF_MAX_INDIRECT        8
#define UDF_MAX_CONTINUATIONS   4096
#define UDF_MAX_AED_BYTES       65536
#define UDF_MAX_SYMLINK         1024

/*
* ---------------------------------------------------------------------------
* Descriptors
* ---------------------------------------------------------------------------
*/

uint8_t UdfTagChecksum(const uint8_t* tag) {
    uint8_t sum = 0;
    for (int i = 0; i < 16; ++i) {
        if (i != 4) {
            sum = (uint8_t) (sum + tag[i]);
        }
    }
    return sum;
}

/*
* Is this the tag (the first 16 bytes) of a descriptor? 'location' is the number it should say that its
* block is, or UDF_ANY_LOCATION if that isn't to be checked (some writers get it wrong for the File Entries).
* The CRC isn't checked: it's no use to us if it's wrong, as there's no other copy to use instead.
*/
bool UdfTagValid(const uint8_t* tag, uint32_t location, uint16_t* ident) {
    if (UdfTagChecksum(tag) != tag[4]) {
        return false;
    }
    if (location != UDF_ANY_LOCATION && ReadUnaligned32LE(tag + 12) != location) {
        return false;
    }
    uint16_t id = ReadUnaligned16LE(tag);
    if (id == 0) {
        return false;
    }
    if (ident != NULL) {
        *ident = id;
    }
    return true;
}

/*
* Reads a block of the disc (a number counted from the start of the device) into 'buffer' (which is a logical block
* long), and checks it for being a descriptor. Returns UDF_NO_TAG (-1) if it's not one, or an error if it can't be read.
*/
int UdfReadTagged(struct udf_vol* uv, uint64_t block, uint32_t location, uint16_t* ident, uint8_t* buffer) {
    if (uv->blocks != 0 && block >= uv->blocks) {
        return EIO;
    }
    int status = RoDiskReadBytes(&uv->ro, block << uv->lb_shift, buffer, uv->lb_size);
    if (status != 0) {
        return status;
    }
    return UdfTagValid(buffer, location, ident) ? 0 : UDF_NO_TAG;
}

/*
* dstrings and file names are "CS0": the first byte says how wide the characters are
* (8 for Latin-1, 16 for UTF-16BE), and the rest are the characters. 254 and 255 are what some old writers put for
* those. A name that doesn't fit is an error.
*/
int UdfDecodeCS0(const uint8_t* ident, size_t length, char* out, size_t out_size) {
    if (length == 0) {
        out[0] = '\0';
        return 0;
    }

    int result;
    switch (ident[0]) {
    case 8:
    case 254:
        result = RoLatin1ToUtf8(ident + 1, length - 1, out, out_size);
        break;
    case 16:
    case 255:
        result = RoUtf16BEToUtf8(ident + 1, (length - 1) & ~(size_t) 1, out, out_size);
        break;
    default:
        return EILSEQ;
    }
    return result < 0 ? ENAMETOOLONG : 0;
}

/*
* A 12 byte timestamp: 16 bits of type (4 bits) and time zone (12 bits, signed, minutes east of UTC, and
* -2047 means that it isn't said), then the year (16, signed) and then month, day, hour, minute, second, and finer than that
* which isn't kept.
*/
uint64_t UdfTimestamp(const uint8_t* t) {
    uint16_t type_tz = ReadUnaligned16LE(t);
    int zone = type_tz & 0x0FFF;
    if (zone & 0x0800) {
        zone -= 0x1000;
    }
    if (zone < -1440 || zone > 1440) {
        zone = 0;
    }
    int year = (int16_t) ReadUnaligned16LE(t + 2);
    return RoUnixTime(year, t[4], t[5], t[6], t[7], t[8], zone);
}

/*
* (Returns the length of the path, or a negative error.)
* A symbolic link's data is a series of path components: a type, the length of the name that follows it, an unused
* 16 bits, and the name. Types: 1 and 2 are the root, 3 is "..", 4 is ".", and 5 is a name.
*/
int UdfSymlinkTarget(const uint8_t* data, size_t length, char* out, size_t out_size) {
    size_t used = 0;
    size_t i = 0;

    while (i + 4 <= length) {
        uint8_t type = data[i];
        size_t name_length = data[i + 1];
        const uint8_t* name = data + i + 4;
        if (i + 4 + name_length > length) {
            return -EIO;
        }
        i += 4 + name_length;

        const char* literal = NULL;
        char converted[RO_NAME_MAX + 1];

        switch (type) {
        case 1:
        case 2:
            used = 0;               /* back to the root, whatever was before */
            literal = "/";
            break;
        case 3:
            literal = "../";
            break;
        case 4:
            literal = "./";
            break;
        case 5: {
            if (UdfDecodeCS0(name, name_length, converted, sizeof(converted)) != 0) {
                return -EIO;
            }
            size_t n = strlen(converted);
            if (used + n + 2 > out_size) {
                return -ENAMETOOLONG;
            }
            memcpy(out + used, converted, n);
            used += n;
            out[used++] = '/';
            continue;
        }
        default:
            return -EIO;
        }

        size_t n = strlen(literal);
        if (used + n + 1 > out_size) {
            return -ENAMETOOLONG;
        }
        memcpy(out + used, literal, n);
        used += n;
    }

    /* Components each end in a slash, but the path doesn't, unless it is only the root. */
    if (used > 1 && out[used - 1] == '/') {
        --used;
    }
    out[used] = '\0';
    return (int) used;
}

/*
* ---------------------------------------------------------------------------
* Mapping blocks
* ---------------------------------------------------------------------------
*/

int UdfFindPhysicalMap(const struct udf_vol* uv, uint8_t partition) {
    for (uint32_t i = 0; i < uv->map_count; ++i) {
        if (uv->maps[i].type == UDF_MAP_PHYSICAL && uv->maps[i].partition == partition) {
            return (int) i;
        }
    }
    return -1;
}

/* A byte of the metadata file to a place on the disc, where that's in an extent that has data. */
static int UdfMetadataByte(const struct ro_node* meta, uint64_t offset, uint64_t* disk_byte) {
    uint32_t low = 0;
    uint32_t high = meta->extent_count;

    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        const struct ro_extent* e = &meta->extents[mid];
        if (offset < e->file_start) {
            high = mid;
        } else if (offset - e->file_start >= e->length) {
            low = mid + 1;
        } else {
            if (e->disk_byte == RO_SPARSE) {
                return EIO;
            }
            *disk_byte = e->disk_byte + (offset - e->file_start);
            return 0;
        }
    }
    return EIO;
}

static int UdfVirtualEntry(struct udf_vol* uv, struct udf_map* map, uint32_t lbn, uint32_t* entry) {
    uint64_t offset = (uint64_t) map->vat_header + 4ull * lbn;
    uint32_t within = (uint32_t) offset & (uv->lb_size - 1);
    int status = 0;

    if (within + 4 > uv->lb_size) {
        /* An entry across two blocks (a header that isn't a multiple of 4: it doesn't happen) */
        uint8_t raw[4];
        size_t got;
        status = RoNodeReadBytes(map->vat, offset, raw, 4, &got);
        if (status == 0 && got != 4) {
            status = EIO;
        }
        *entry = ReadUnaligned32LE(raw);
        return status;
    }

    KeAcquireMutex(&uv->vat_lock, TIMEOUT_INFINITE);

    uint64_t index = offset >> uv->lb_shift;
    if (!uv->vat_block_valid || uv->vat_block_index != index) {
        size_t got;
        uv->vat_block_valid = false;
        status = RoNodeReadBytes(map->vat, index << uv->lb_shift, uv->vat_block, uv->lb_size, &got);
        if (status == 0) {
            memset(uv->vat_block + got, 0, uv->lb_size - got);
            uv->vat_block_index = index;
            uv->vat_block_valid = true;
        }
    }
    if (status == 0) {
        *entry = ReadUnaligned32LE(uv->vat_block + within);
    }

    KeReleaseMutex(&uv->vat_lock);
    return status;
}

/*
* Number of the block of the disc that a block of one of the logical volume's partitions is.
*/
int UdfMapBlock(struct udf_vol* uv, uint16_t partref, uint32_t lbn, uint64_t* block) {
    if (partref >= uv->map_count) {
        return EIO;
    }
    struct udf_map* map = &uv->maps[partref];
    const struct udf_partition* part = &uv->partitions[map->partition];
    if (!part->valid) {
        return EIO;
    }

    uint64_t result;

    switch (map->type) {
    case UDF_MAP_PHYSICAL:
        if (lbn >= part->length) {
            return EIO;
        }
        result = (uint64_t) part->start + lbn;
        break;

    case UDF_MAP_SPARABLE:
        if (lbn >= part->length) {
            return EIO;
        }
        result = (uint64_t) part->start + lbn;
        if (map->packet_length != 0) {
            uint32_t within = lbn % map->packet_length;
            uint32_t packet = lbn - within;
            for (uint32_t i = 0; i < map->spare_count; ++i) {
                uint32_t original = map->spares[2 * i];
                if (original >= 0xFFFFFFF0u) {
                    continue;
                }
                if (original == packet) {
                    /* The mapped location is a block of the disc, not of the partition. */
                    result = (uint64_t) map->spares[2 * i + 1] + within;
                    break;
                }
            }
        }
        break;

    case UDF_MAP_VIRTUAL: {
        if (lbn >= map->vat_entries || map->vat == NULL) {
            return EIO;
        }
        uint32_t entry = 0;
        int status = UdfVirtualEntry(uv, map, lbn, &entry);
        if (status != 0) {
            return status;
        }
        if (entry == 0xFFFFFFFFu || entry >= part->length) {
            return EIO;     /* not allocated */
        }
        result = (uint64_t) part->start + entry;
        break;
    }

    case UDF_MAP_METADATA: {
        if (map->meta == NULL) {
            return EIO;
        }
        uint64_t disk_byte;
        int status = UdfMetadataByte(map->meta, (uint64_t) lbn << uv->lb_shift, &disk_byte);
        if (status != 0) {
            return status;
        }
        result = disk_byte >> uv->lb_shift;
        break;
    }

    default:
        return EIO;
    }

    if (uv->blocks != 0 && result >= uv->blocks) {
        return EIO;
    }
    *block = result;
    return 0;
}

/* How many blocks from this one are certain to be in a line on the disc (a run of 1 doesn't mean anything about the next). */
static uint32_t UdfRunLength(const struct udf_vol* uv, const struct udf_map* map, uint32_t lbn) {
    switch (map->type) {
    case UDF_MAP_SPARABLE:
        return map->packet_length != 0 ? map->packet_length - (lbn % map->packet_length) : 1;
    case UDF_MAP_PHYSICAL:
        return uv->partitions[map->partition].length - lbn;
    default:
        return 1;
    }
}

/*
* ---------------------------------------------------------------------------
* The Virtual Allocation Table and the Metadata File
* ---------------------------------------------------------------------------
*/

static int UdfRegIdIs(const uint8_t* regid, const char* id) {
    return memcmp(regid + 1, id, strlen(id)) == 0;
}

/*
* Reads the File Entry at an exact block of the disc (not one given as a partition reference). Its own partition, for
* short allocation descriptors, is the physical map of the partition it is in.
*/
static int UdfNodeAtBlock(struct udf_vol* uv, uint64_t block, uint16_t partref, struct ro_node** out, struct stat* st);

/*
* Finds and reads the VAT of a map: it's the last File Entry on the disc, but the last few blocks may be something
* else (the "lead-out" of a CD, or blocks that were never used), so look back a bit.
*/
int UdfLoadVat(struct udf_vol* uv, uint32_t map_index) {
    struct udf_map* map = &uv->maps[map_index];
    int phys = UdfFindPhysicalMap(uv, map->partition);
    if (phys < 0 || uv->blocks == 0) {
        return EIO;
    }

    uint8_t* buffer = AllocHeap(uv->lb_size);
    if (buffer == NULL) {
        return ENOMEM;
    }

    int result = EIO;
    for (uint64_t back = 1; back <= 32 && back <= uv->blocks; ++back) {
        uint64_t block = uv->blocks - back;
        uint16_t ident;

        if (UdfReadTagged(uv, block, UDF_ANY_LOCATION, &ident, buffer) != 0) {
            continue;
        }
        if (ident != UDF_TAG_FE && ident != UDF_TAG_EFE) {
            continue;
        }
        uint8_t file_type = buffer[27];
        if (file_type != UDF_FT_VAT && file_type != UDF_FT_UNSPECIFIED) {
            continue;
        }

        struct ro_node* vat;
        struct stat st;
        if (UdfNodeAtBlock(uv, block, (uint16_t) phys, &vat, &st) != 0) {
            continue;
        }

        /* Which sort? The 1.50 one has a trailer, and the newer one a header. */
        uint32_t header = 0;
        uint64_t size = vat->size;
        bool good = false;

        if (file_type == UDF_FT_VAT) {
            uint8_t head[4];
            size_t got;
            if (size >= 152 && RoNodeReadBytes(vat, 0, head, 4, &got) == 0 && got == 4) {
                header = ReadUnaligned16LE(head);
                good = header >= 152 && header <= size && (header & 3) == 0;
                if (good) {
                    map->vat_entries = (uint32_t) ((size - header) >> 2);
                }
            }
        } else if (size >= 36) {
            uint8_t trailer[36];
            size_t got;
            if (RoNodeReadBytes(vat, size - 36, trailer, 36, &got) == 0 && got == 36
                    && UdfRegIdIs(trailer, "*UDF Virtual Alloc Tbl")) {
                header = 0;
                good = true;
                map->vat_entries = (uint32_t) ((size - 36) >> 2);
            }
        }

        if (!good) {
            RoNodeFree(vat);
            continue;
        }

        map->vat = vat;
        map->vat_header = header;
        result = 0;
        break;
    }

    FreeHeap(buffer);
    return result;
}

/*
* The metadata file (UDF 2.50's way of keeping all the directories together on the disc) is a plain file
* in the partition below, and its blocks are what "the metadata partition" is. The mirror has the same contents, and
* is what to use if the first can't be read.
*/
int UdfLoadMetadata(struct udf_vol* uv, uint32_t map_index, uint32_t main_lbn, uint32_t mirror_lbn) {
    struct udf_map* map = &uv->maps[map_index];
    int phys = UdfFindPhysicalMap(uv, map->partition);
    if (phys < 0) {
        return EIO;
    }

    uint32_t candidates[2] = { main_lbn, mirror_lbn };
    for (int i = 0; i < 2; ++i) {
        if (candidates[i] == 0xFFFFFFFFu) {
            continue;
        }
        uint64_t block;
        struct stat st;
        struct ro_node* meta;

        if (UdfMapBlock(uv, (uint16_t) phys, candidates[i], &block) != 0) {
            continue;
        }
        if (UdfNodeAtBlock(uv, block, (uint16_t) phys, &meta, &st) != 0) {
            continue;
        }
        map->meta = meta;
        return 0;
    }
    return EIO;
}

/*
* ---------------------------------------------------------------------------
* File Entries
* ---------------------------------------------------------------------------
*/

/* Adds 'length' bytes of file, that start in a partition at 'lbn', to a node. */
static int UdfAddRun(struct udf_vol* uv, struct ro_node* node, uint16_t partref, uint32_t lbn, uint32_t length, uint32_t extent_type) {
    if (extent_type == 1 || extent_type == 2) {
        return RoNodeAddExtent(node, RO_SPARSE, length);
    }
    if (partref >= uv->map_count) {
        return EIO;
    }
    const struct udf_map* map = &uv->maps[partref];

    while (length != 0) {
        uint64_t block;
        int status = UdfMapBlock(uv, partref, lbn, &block);
        if (status != 0) {
            return status;
        }

        uint64_t run_blocks = UdfRunLength(uv, map, lbn);
        uint64_t bytes = MIN((uint64_t) length, run_blocks << uv->lb_shift);

        status = RoNodeAddExtent(node, block << uv->lb_shift, bytes);
        if (status != 0) {
            return status;
        }

        uint32_t used_blocks = (uint32_t) ((bytes + uv->lb_size - 1) >> uv->lb_shift);
        lbn += used_blocks;
        length -= (uint32_t) bytes;
    }
    return 0;
}

/*
* Goes through allocation descriptors in 'area' (which are of the sort 'ad_type', and 'partref' is the partition for the short ones)
* and adds them. Stops when there's enough for 'wanted' bytes of the file.
*/
static int UdfWalkAllocations(struct udf_vol* uv, struct ro_node* node, uint16_t partref, uint32_t ad_type,
                              const uint8_t* area, uint32_t area_length, uint64_t wanted) {
    uint32_t ad_size = (ad_type == UDF_AD_SHORT) ? 8 : (ad_type == UDF_AD_LONG ? 16 : 20);
    uint8_t* continuation = NULL;
    int status = 0;

    for (uint32_t hops = 0; hops <= UDF_MAX_CONTINUATIONS; ++hops) {
        uint32_t next_area_length = 0;
        uint32_t next_lbn = 0;
        uint16_t next_partref = partref;
        bool have_next = false;

        for (uint32_t pos = 0; pos + ad_size <= area_length; pos += ad_size) {
            const uint8_t* ad = area + pos;
            uint32_t word = ReadUnaligned32LE(ad);
            uint32_t length = word & 0x3FFFFFFFu;
            uint32_t type = word >> 30;

            if (length == 0 && type != 3) {
                goto done;      /* the end of the list */
            }

            uint32_t lbn;
            uint16_t ref = partref;
            if (ad_type == UDF_AD_SHORT) {
                lbn = ReadUnaligned32LE(ad + 4);
            } else if (ad_type == UDF_AD_LONG) {
                lbn = ReadUnaligned32LE(ad + 4);
                ref = ReadUnaligned16LE(ad + 8);
            } else {
                lbn = ReadUnaligned32LE(ad + 12);
                ref = ReadUnaligned16LE(ad + 16);
            }

            if (type == 3) {
                have_next = true;
                next_lbn = lbn;
                next_partref = ref;
                next_area_length = length;
                break;
            }

            status = UdfAddRun(uv, node, ref, lbn, length, type);
            if (status != 0) {
                goto done;
            }
            if (node->mapped >= wanted) {
                goto done;
            }
        }

        if (!have_next) {
            break;
        }

        /* The list carries on elsewhere, in an Allocation Extent Descriptor. */
        if (next_area_length < 24 || next_area_length > UDF_MAX_AED_BYTES) {
            status = EIO;
            goto done;
        }

        uint64_t block;
        status = UdfMapBlock(uv, next_partref, next_lbn, &block);
        if (status != 0) {
            goto done;
        }

        if (continuation != NULL) {
            FreeHeap(continuation);
        }
        continuation = AllocHeap(next_area_length);
        if (continuation == NULL) {
            status = ENOMEM;
            goto done;
        }
        status = RoDiskReadBytes(&uv->ro, block << uv->lb_shift, continuation, next_area_length);
        if (status != 0) {
            goto done;
        }

        uint16_t ident;
        if (!UdfTagValid(continuation, UDF_ANY_LOCATION, &ident) || ident != UDF_TAG_AED) {
            status = EIO;
            goto done;
        }
        uint32_t listed = ReadUnaligned32LE(continuation + 20);
        if (listed > next_area_length - 24) {
            status = EIO;
            goto done;
        }

        area = continuation + 24;
        area_length = listed;
        partref = next_partref;
    }

done:
    if (continuation != NULL) {
        FreeHeap(continuation);
    }
    return status;
}

static mode_t UdfModeFromType(uint8_t file_type, enum ro_kind* kind) {
    switch (file_type) {
    case UDF_FT_DIRECTORY:  *kind = RO_DIR;     return S_IFDIR;
    case UDF_FT_SYMLINK:    *kind = RO_SYMLINK; return S_IFLNK;
    case UDF_FT_BLOCK:      *kind = RO_SPECIAL; return S_IFBLK;
    case UDF_FT_CHAR:       *kind = RO_SPECIAL; return S_IFCHR;
    case UDF_FT_FIFO:       *kind = RO_SPECIAL; return S_IFIFO;
    case UDF_FT_SOCKET:     *kind = RO_SPECIAL; return S_IFSOCK;
    default:                *kind = RO_FILE;    return S_IFREG;
    }
}

/*
* Makes a node from a File Entry that has been read into 'entry' (a block long), where 'block' is its block of the disc.
*/
static int UdfNodeFromEntry(struct udf_vol* uv, const uint8_t* entry, uint16_t ident, uint16_t partref,
                            uint32_t ino, struct ro_node** out, struct stat* st) {
    bool extended = (ident == UDF_TAG_EFE);
    uint32_t fixed = extended ? 216 : 176;

    uint8_t file_type = entry[27];
    uint16_t flags = ReadUnaligned16LE(entry + 34);
    uint32_t ad_type = flags & 7;
    uint64_t info_length = ReadUnaligned64LE(entry + 56);
    uint32_t ea_length = ReadUnaligned32LE(entry + (extended ? 208 : 168));
    uint32_t ad_length = ReadUnaligned32LE(entry + (extended ? 212 : 172));

    if (ea_length > uv->lb_size || ad_length > uv->lb_size
            || fixed + ea_length > uv->lb_size || fixed + ea_length + ad_length > uv->lb_size) {
        return EIO;
    }
    const uint8_t* area = entry + fixed + ea_length;

    enum ro_kind kind;
    mode_t type = UdfModeFromType(file_type, &kind);

    struct ro_node* node = RoNodeCreate(&uv->ro, kind, ino);
    if (node == NULL) {
        return ENOMEM;
    }

    int status = 0;
    if (ad_type == UDF_AD_INLINE) {
        /* The data is in here, in the place of the descriptors. */
        uint64_t size = MIN(info_length, (uint64_t) ad_length);
        uint8_t* copy = AllocHeap(size != 0 ? (size_t) size : 1);
        if (copy == NULL) {
            status = ENOMEM;
        } else {
            memcpy(copy, area, (size_t) size);
            RoNodeSetInline(node, copy, size);
        }
    } else if (ad_type > UDF_AD_EXTENDED) {
        status = EIO;
    } else {
        node->size = info_length;
        status = UdfWalkAllocations(uv, node, partref, ad_type, area, ad_length, info_length);
    }

    /* A symbolic link's data is path components: make the path from them, and have that as the data instead. */
    if (status == 0 && kind == RO_SYMLINK) {
        if (node->size == 0 || node->size > UDF_MAX_SYMLINK) {
            status = EIO;
        } else {
            uint8_t* raw = AllocHeap((size_t) node->size);
            char* target = AllocHeap(UDF_MAX_SYMLINK + 1);
            if (raw == NULL || target == NULL) {
                status = ENOMEM;
            } else {
                size_t got;
                status = RoNodeReadBytes(node, 0, raw, (size_t) node->size, &got);
                if (status == 0) {
                    int length = UdfSymlinkTarget(raw, got, target, UDF_MAX_SYMLINK + 1);
                    if (length <= 0) {
                        status = EIO;
                    } else {
                        node->extent_count = 0;
                        node->mapped = 0;
                        RoNodeSetInline(node, (uint8_t*) target, (uint64_t) length);
                        target = NULL;
                    }
                }
            }
            if (raw != NULL) {
                FreeHeap(raw);
            }
            if (target != NULL) {
                FreeHeap(target);
            }
        }
    }

    if (status != 0) {
        RoNodeFree(node);
        return status;
    }

    uint32_t perm = ReadUnaligned32LE(entry + 44);
    uint32_t uid = ReadUnaligned32LE(entry + 36);
    uint32_t gid = ReadUnaligned32LE(entry + 40);
    uint32_t links = ReadUnaligned16LE(entry + 48);
    uint64_t atime = UdfTimestamp(entry + (extended ? 80 : 72));
    uint64_t mtime = UdfTimestamp(entry + (extended ? 92 : 84));
    uint64_t ctime = UdfTimestamp(entry + (extended ? 116 : 96));

    memset(st, 0, sizeof(*st));
    st->st_ino = ino;
    st->st_mode = type | (((perm & 7) | ((perm >> 5) & 7) << 3 | ((perm >> 10) & 7) << 6) & 0555);
    st->st_nlink = links != 0 ? links : 1;
    st->st_uid = (uid == 0xFFFFFFFFu) ? 0 : uid;      /* all ones is "not specified" */
    st->st_gid = (gid == 0xFFFFFFFFu) ? 0 : gid;
    st->st_blksize = uv->lb_size;
    st->st_size = RoClampSize(node->size);
    st->st_blocks = RoClampSize((node->size + uv->lb_size - 1) >> uv->lb_shift);
    st->st_atime = atime;
    st->st_mtime = mtime;
    st->st_ctime = ctime;

    *out = node;
    return 0;
}

/*
* Reads the File Entry at (partref, lbn), going through Indirect Entries (which say "it's really over there"), and
* returns it in a heap block with its tag, and the partition that it ended up being in.
*/
static int UdfReadEntry(struct udf_vol* uv, uint64_t block, uint16_t partref, uint8_t** buffer_out, uint16_t* ident_out, uint16_t* partref_out) {
    uint8_t* buffer = AllocHeap(uv->lb_size);
    if (buffer == NULL) {
        return ENOMEM;
    }

    for (int hop = 0; hop <= UDF_MAX_INDIRECT; ++hop) {
        uint16_t ident;
        int status = UdfReadTagged(uv, block, UDF_ANY_LOCATION, &ident, buffer);
        if (status != 0) {
            FreeHeap(buffer);
            return status == UDF_NO_TAG ? EIO : status;
        }

        if (ident == UDF_TAG_FE || ident == UDF_TAG_EFE) {
            *buffer_out = buffer;
            *ident_out = ident;
            *partref_out = partref;
            return 0;
        }
        if (ident != UDF_TAG_IE) {
            break;
        }

        /* An indirect entry has a long_ad to the real one. */
        uint16_t next_ref = ReadUnaligned16LE(buffer + 20 + 8);
        uint32_t next_lbn = ReadUnaligned32LE(buffer + 20 + 4);
        status = UdfMapBlock(uv, next_ref, next_lbn, &block);
        if (status != 0) {
            FreeHeap(buffer);
            return status;
        }
        partref = next_ref;
    }

    FreeHeap(buffer);
    return EIO;
}

static int UdfNodeAtBlock(struct udf_vol* uv, uint64_t block, uint16_t partref, struct ro_node** out, struct stat* st) {
    uint8_t* entry;
    uint16_t ident;
    uint16_t entry_partref;

    int status = UdfReadEntry(uv, block, partref, &entry, &ident, &entry_partref);
    if (status != 0) {
        return status;
    }
    uint32_t ino = block > 0xFFFFFFFFu ? 0 : (uint32_t) block;
    status = UdfNodeFromEntry(uv, entry, ident, entry_partref, ino, out, st);
    FreeHeap(entry);
    return status;
}

/*
* Makes the node for the File Entry at (partref, lbn). 'ino' is its number, which is the block of the disc.
*/
int UdfBuildNode(struct udf_vol* uv, uint16_t partref, uint32_t lbn, uint32_t ino, struct ro_node** out, struct stat* st) {
    uint64_t block;
    int status = UdfMapBlock(uv, partref, lbn, &block);
    if (status != 0) {
        return status;
    }
    if (block > 0xFFFFFFFFu) {
        return EOVERFLOW;
    }

    uint8_t* entry;
    uint16_t ident;
    uint16_t entry_partref;
    status = UdfReadEntry(uv, block, partref, &entry, &ident, &entry_partref);
    if (status != 0) {
        return status;
    }

    status = UdfNodeFromEntry(uv, entry, ident, entry_partref, ino, out, st);
    FreeHeap(entry);
    return status;
}
