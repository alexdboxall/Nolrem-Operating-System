/*
* udf_dir.c - UDF directories: a list of File Identifier Descriptors
*
* Each one is a name and the address of the File Entry of what's called that. They are in the directory's data, one after another,
* each made a multiple of 4 bytes long. Ones that have been deleted are still there (with a flag), and the first
* of the directory is the parent (".."), which the VFS layer deals with itself.
*/

#include <common.h>
#include <errno.h>
#include <dirent.h>
#include <string.h>
#include <heap.h>
#include <unaligned.h>
#include <udf/udf_private.h>

#define UDF_FID_MIN     38
#define UDF_FID_MAX     1024    /* a name of 255 16 bit characters is 549 */

struct udf_scan {
    struct ro_reader reader;
    struct ro_node* dir;
    uint64_t pos;
    bool listing;                   /* for a listing: names that a struct dirent can't hold are skipped */

    uint8_t characteristics;
    uint16_t partref;
    uint32_t lbn;
    char name[RO_NAME_MAX + 1];
};

/* The next entry that's something to show, or ENOENT at the end. */
static int UdfScanNext(struct udf_scan* scan, uint64_t* start) {
    while (true) {
        if (scan->pos >= scan->dir->size) {
            return ENOENT;
        }

        const uint8_t* p;
        uint32_t available;
        int status = RoReaderGet(&scan->reader, scan->pos, UDF_FID_MAX, &p, &available);
        if (status != 0) {
            return status;
        }
        if (available < UDF_FID_MIN) {
            return available == 0 ? ENOENT : EIO;
        }

        uint16_t ident;
        if (!UdfTagValid(p, UDF_ANY_LOCATION, &ident) || ident != UDF_TAG_FID) {
            return EIO;
        }

        uint8_t characteristics = p[18];
        uint32_t name_length = p[19];
        uint32_t impl_length = ReadUnaligned16LE(p + 36);
        uint32_t total = (UDF_FID_MIN + impl_length + name_length + 3) & ~3u;
        if (total > available || total > UDF_FID_MAX) {
            return EIO;
        }

        *start = scan->pos;
        scan->pos += total;

        if (characteristics & (UDF_FID_DELETED | UDF_FID_PARENT)) {
            continue;
        }

        const uint8_t* name = p + UDF_FID_MIN + impl_length;
        if (name_length == 0 || UdfDecodeCS0(name, name_length, scan->name, sizeof(scan->name)) != 0 || scan->name[0] == '\0') {
            continue;       /* a name that can't be used (or is too long) is not something we can show */
        }
        if (scan->listing && strlen(scan->name) > RO_DIRENT_NAME_MAX) {
            continue;
        }

        scan->characteristics = characteristics;
        scan->lbn = ReadUnaligned32LE(p + 24);
        scan->partref = ReadUnaligned16LE(p + 28);
        return 0;
    }
}

static int UdfScanOpen(struct udf_scan* scan, struct ro_node* dir, uint64_t pos, bool listing) {
    scan->dir = dir;
    scan->listing = listing;
    scan->pos = pos;
    return RoReaderOpen(&scan->reader, dir);
}

/*
* The d_type of an entry. A directory says so itself, but for the others (a link, a device, a plain file) it takes the
* File Entry, which is one block read.
*/
static uint8_t UdfEntryDirentType(struct udf_vol* uv, uint64_t block) {
    uint8_t* buffer = AllocHeap(uv->lb_size);
    if (buffer == NULL) {
        return DT_REG;
    }

    uint8_t type = DT_REG;
    uint16_t ident;
    if (UdfReadTagged(uv, block, UDF_ANY_LOCATION, &ident, buffer) == 0 && (ident == UDF_TAG_FE || ident == UDF_TAG_EFE)) {
        switch (buffer[27]) {
        case UDF_FT_DIRECTORY:  type = DT_DIR; break;
        case UDF_FT_SYMLINK:    type = DT_LNK; break;
        case UDF_FT_BLOCK:      type = DT_BLK; break;
        case UDF_FT_CHAR:       type = DT_CHR; break;
        case UDF_FT_FIFO:       type = DT_FIFO; break;
        case UDF_FT_SOCKET:     type = DT_SOCK; break;
        default:                break;
        }
    }
    FreeHeap(buffer);
    return type;
}

indirect int UdfLookup(struct ro_node* dir, const char* name, struct ro_lookup* out) {
    struct udf_vol* uv = dir->vol->fs;

    struct udf_scan* scan = AllocHeap(sizeof(struct udf_scan));
    if (scan == NULL) {
        return ENOMEM;
    }
    int status = UdfScanOpen(scan, dir, 0, false);
    if (status != 0) {
        FreeHeap(scan);
        return status;
    }

    /* An exact match is the best, or else the first one that's the same but for the case. */
    bool found = false;
    bool have_similar = false;
    uint16_t found_partref = 0;
    uint32_t found_lbn = 0;

    uint64_t start;
    while ((status = UdfScanNext(scan, &start)) == 0) {
        int match = RoNameMatch(name, scan->name);
        if (match == 2) {
            found = true;
            found_partref = scan->partref;
            found_lbn = scan->lbn;
            break;
        }
        if (match == 1 && !have_similar) {
            have_similar = true;
            found_partref = scan->partref;
            found_lbn = scan->lbn;
        }
    }
    RoReaderClose(&scan->reader);
    FreeHeap(scan);

    if (!found && have_similar) {
        found = true;
        status = 0;
    }
    if (!found) {
        return status != 0 ? status : ENOENT;
    }

    uint64_t block;
    status = UdfMapBlock(uv, found_partref, found_lbn, &block);
    if (status != 0) {
        return status;
    }
    if (block > 0xFFFFFFFFu) {
        return EOVERFLOW;
    }

    uint32_t ino = (uint32_t) block;
    out->existing = KeTryFindAndReferenceExistingVnode(ino, dir->vol->dev);
    if (out->existing != NULL) {
        return 0;
    }
    return UdfBuildNode(uv, found_partref, found_lbn, ino, &out->node, &out->st);
}

indirect int UdfReadDir(struct ro_node* dir, struct transfer* io) {
    struct udf_vol* uv = dir->vol->fs;

    uint64_t index;
    if (RoReadDirEntryNumber(io, &index) != 0) {
        return EINVAL;
    }

    int status;
    if (RoDoDotEntries(dir, io, index, &status)) {
        return status;
    }
    uint64_t want = index - 2;

    uint64_t start_pos = 0;
    uint64_t current = 0;
    if (want >= dir->hint_index) {
        start_pos = dir->hint_pos;
        current = dir->hint_index;
    }

    struct udf_scan* scan = AllocHeap(sizeof(struct udf_scan));
    if (scan == NULL) {
        return ENOMEM;
    }
    status = UdfScanOpen(scan, dir, start_pos, true);
    if (status != 0) {
        FreeHeap(scan);
        return status;
    }

    uint64_t start;
    while ((status = UdfScanNext(scan, &start)) == 0) {
        if (current == want) {
            uint64_t block = 0;
            uint8_t type = (scan->characteristics & UDF_FID_DIRECTORY) ? DT_DIR : DT_REG;

            if (UdfMapBlock(uv, scan->partref, scan->lbn, &block) != 0 || block > 0xFFFFFFFFu) {
                block = 0;
            } else if (type != DT_DIR) {
                type = UdfEntryDirentType(uv, block);
            }

            status = RoTransferDirEntry(&uv->ro, io, (uint32_t) block, type, scan->name);
            if (status == 0) {
                dir->hint_index = (uint32_t) (current + 1);
                dir->hint_pos = scan->pos;
            }
            break;
        }
        ++current;
    }

    RoReaderClose(&scan->reader);
    FreeHeap(scan);
    return status == ENOENT ? 0 : status;
}
