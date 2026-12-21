/*
* iso_dir.c - directories of an ISO 9660 volume: walking them, looking names up, listing them, and making nodes
*
* A directory is a sequence of records, each of which is at most 255 bytes, never crosses a 2048 byte sector,
* and is followed by padding to the next sector when the next one doesn't fit. (A length of zero is that
* padding.) Every directory starts with a "." and a ".." record, which are skipped here, as the VFS layer
* answers for those itself.
*
* A file that is bigger than 4 GB (or that just was written that way) is in several records one after another
* with the same name, all but the last of which have the "multi-extent" flag. They are one file.
*/

#include <common.h>
#include <errno.h>
#include <dirent.h>
#include <string.h>
#include <heap.h>
#include <unaligned.h>
#include <iso9660/iso_private.h>

#define ISO_LINK_MAX 1024

/* The "mode" of Rock Ridge's PX entry is a POSIX one, which is not the same as this system's. */
#define POSIX_S_IFMT    0170000
#define POSIX_S_IFSOCK  0140000
#define POSIX_S_IFLNK   0120000
#define POSIX_S_IFREG   0100000
#define POSIX_S_IFBLK   0060000
#define POSIX_S_IFDIR   0040000
#define POSIX_S_IFCHR   0020000
#define POSIX_S_IFIFO   0010000

/*
* ---------------------------------------------------------------------------
* Records
* ---------------------------------------------------------------------------
*/

int IsoParseRecord(const uint8_t* bytes, uint32_t available, struct iso_rec* rec) {
    uint32_t length = bytes[0];
    if (length < ISO_REC_MIN || length > available) {
        return EIO;
    }

    rec->raw = bytes;
    rec->length = length;
    rec->ear_length = bytes[1];
    rec->lba = ReadUnaligned32LE(bytes + 2);
    rec->size = ReadUnaligned32LE(bytes + 10);
    rec->flags = bytes[25];
    rec->unit_size = bytes[26];
    rec->gap = bytes[27];
    rec->name_length = bytes[32];
    rec->name = bytes + 33;

    if (33u + rec->name_length > length) {
        return EIO;
    }

    /* The System Use area starts after the name, on an even offset. */
    uint32_t su = 33u + rec->name_length;
    if ((rec->name_length & 1) == 0) {
        ++su;
    }
    if (su < length) {
        rec->su = bytes + su;
        rec->su_length = length - su;
    } else {
        rec->su = NULL;
        rec->su_length = 0;
    }
    return 0;
}

static bool IsoIsDotRecord(const struct iso_rec* rec) {
    return rec->name_length == 1 && rec->name[0] <= 1;
}

/*
* "NAME.EXT;1" -> "NAME.EXT" (the ";n" is the version number, and nothing here has more than one of them),
* and, for names of the original sort, a name with no extension ends in a dot, which isn't part of it either.
*/
void IsoStripVersion(char* name, bool trailing_dot) {
    size_t length = strlen(name);

    for (size_t i = length; i > 0; --i) {
        if (name[i - 1] == ';') {
            bool digits = i < length;
            for (size_t j = i; j < length; ++j) {
                if (name[j] < '0' || name[j] > '9') {
                    digits = false;
                }
            }
            if (digits) {
                name[i - 1] = '\0';
                length = i - 1;
            }
            break;
        }
    }

    if (trailing_dot && length > 1 && name[length - 1] == '.') {
        name[length - 1] = '\0';
    }
}

/* 'out' has to be RO_NAME_MAX + 1 bytes. It's empty if the record has no name that can be used. */
void IsoMakeName(const struct iso_vol* iv, const struct iso_rec* rec, const struct iso_rr* rr, char* out) {
    if (rr != NULL && rr->nm) {
        memcpy(out, rr->name, rr->name_length);
        out[rr->name_length] = '\0';
        return;
    }

    int length;
    if (iv->joliet) {
        length = RoUtf16BEToUtf8(rec->name, rec->name_length & ~1u, out, RO_NAME_MAX + 1);
    } else {
        length = RoLatin1ToUtf8(rec->name, rec->name_length, out, RO_NAME_MAX + 1);
    }
    if (length < 0) {
        out[0] = '\0';
        return;
    }
    IsoStripVersion(out, !iv->joliet);
}

/*
* Whereabouts on the disc a record is (it's offset into a directory is not enough, as that's the same for
* the first record of every directory), in the units of two bytes, is its inode number.
*/
static int IsoRecordIno(const struct ro_node* dir, uint64_t position, uint32_t* ino) {
    uint64_t on_disc = position;

    for (uint32_t i = 0; i < dir->extent_count; ++i) {
        const struct ro_extent* e = &dir->extents[i];
        if (position >= e->file_start && position - e->file_start < e->length) {
            on_disc = e->disk_byte + (position - e->file_start);
            break;
        }
    }

    uint64_t units = on_disc >> 1;
    if (units > 0xFFFFFFFFu) {
        return EOVERFLOW;
    }
    *ino = (uint32_t) units;
    return 0;
}

static uint8_t IsoDirentType(const struct iso_rec* rec, const struct iso_rr* rr) {
    if (rr->cl != 0) {
        return DT_DIR;
    }
    if (rr->px) {
        switch (rr->mode & POSIX_S_IFMT) {
        case POSIX_S_IFDIR:     return DT_DIR;
        case POSIX_S_IFLNK:     return DT_LNK;
        case POSIX_S_IFCHR:     return DT_CHR;
        case POSIX_S_IFBLK:     return DT_BLK;
        case POSIX_S_IFIFO:     return DT_FIFO;
        case POSIX_S_IFSOCK:    return DT_SOCK;
        default:                return DT_REG;
        }
    }
    if (rr->sl) {
        return DT_LNK;
    }
    return (rec->flags & ISO_FLAG_DIR) ? DT_DIR : DT_REG;
}

/*
* ---------------------------------------------------------------------------
* Walking a directory
* ---------------------------------------------------------------------------
*/

struct iso_scan {
    struct ro_reader reader;
    struct ro_node* dir;
    uint64_t pos;                   /* where the next record starts */
    uint8_t bytes[ISO_REC_MAX];     /* the record that was last read */

    struct iso_rr rr;               /* and what Rock Ridge said about it, and what its name is */
    char name[RO_NAME_MAX + 1];

    uint8_t saved[ISO_REC_MAX];     /* a record kept for later (a name that matched, apart from the case) */
};

static int IsoScanOpen(struct iso_scan* scan, struct ro_node* dir, uint64_t pos) {
    scan->dir = dir;
    scan->pos = pos;
    return RoReaderOpen(&scan->reader, dir);
}

/* The next record, or ENOENT at the end of the directory. */
static int IsoScanNext(struct iso_scan* scan, struct iso_rec* rec, uint64_t* position) {
    while (true) {
        if (scan->pos >= scan->dir->size) {
            return ENOENT;
        }

        const uint8_t* p;
        uint32_t available;
        int status = RoReaderGet(&scan->reader, scan->pos, ISO_REC_MAX, &p, &available);
        if (status != 0) {
            return status;
        }
        if (available == 0) {
            return ENOENT;
        }

        uint32_t length = p[0];
        if (length == 0) {
            /* The rest of this sector is padding. */
            scan->pos = (scan->pos | (ISO_SECTOR - 1)) + 1;
            continue;
        }
        if (length < ISO_REC_MIN || length > available) {
            return EIO;
        }

        memcpy(scan->bytes, p, length);
        status = IsoParseRecord(scan->bytes, length, rec);
        if (status != 0) {
            return status;
        }

        *position = scan->pos;
        scan->pos += length;
        return 0;
    }
}

/* After a record that has the multi-extent flag: moves past the rest of that file's records. */
static void IsoScanSkipContinuations(struct iso_scan* scan) {
    struct iso_rec rec;
    uint64_t position;

    while (IsoScanNext(scan, &rec, &position) == 0) {
        if (!(rec.flags & ISO_FLAG_MULTI)) {
            return;
        }
    }
}

/*
* Works out what a record is called (and everything that Rock Ridge has to say about it) into the scan's name
* and rr. Returns false if it's not something to be shown: the "." and ".." records, a Mac resource fork, a
* relocated directory (it's in "rr_moved", but is shown where it was moved from), or one with no name.
*/
static bool IsoDescribeRecord(struct iso_vol* iv, struct iso_scan* scan, const struct iso_rec* rec) {
    if (IsoIsDotRecord(rec) || (rec->flags & ISO_FLAG_ASSOC)) {
        return false;
    }

    if (iv->rock_ridge) {
        scan->rr.link = NULL;
        scan->rr.link_capacity = 0;
        IsoParseRR(iv, rec, &scan->rr);
        if (scan->rr.re) {
            return false;
        }
    } else {
        memset(&scan->rr, 0, sizeof(scan->rr));
    }

    IsoMakeName(iv, rec, &scan->rr, scan->name);
    return scan->name[0] != '\0';
}

/*
* ---------------------------------------------------------------------------
* Making nodes
* ---------------------------------------------------------------------------
*/

static void IsoSetSizes(const struct iso_vol* iv, const struct ro_node* node, struct stat* st) {
    st->st_size = RoClampSize(node->size);
    st->st_blocks = RoClampSize((node->size + iv->lb_size - 1) >> iv->lb_shift);
}

/*
* The place and length of a directory that a CL entry points to: the "." record that it starts with says.
*/
static int IsoReadRelocated(struct iso_vol* iv, uint32_t lba, uint64_t* disk_byte, uint32_t* size) {
    uint8_t bytes[ISO_REC_MAX];
    uint64_t where = (uint64_t) lba << iv->lb_shift;

    int status = RoDiskReadBytes(&iv->ro, where, bytes, ISO_REC_MIN);
    if (status != 0) {
        return status;
    }
    if (bytes[0] > ISO_REC_MIN) {
        status = RoDiskReadBytes(&iv->ro, where, bytes, bytes[0]);
        if (status != 0) {
            return status;
        }
    }

    struct iso_rec target;
    status = IsoParseRecord(bytes, bytes[0], &target);
    if (status != 0 || !(target.flags & ISO_FLAG_DIR)) {
        return EIO;
    }

    *disk_byte = ((uint64_t) target.lba + target.ear_length) << iv->lb_shift;
    *size = target.size;
    return 0;
}

/*
* Makes the node (and what is needed for its vnode's stat) for a record. Only the record's own first extent
* is in it: a file in several records needs the rest adding after.
*/
int IsoMakeNode(struct iso_vol* iv, const struct iso_rec* rec, uint32_t ino, struct ro_node** out, struct stat* st) {
    struct iso_rr rr;
    char* link = NULL;

    memset(&rr, 0, sizeof(rr));
    if (iv->rock_ridge && rec->su_length > iv->su_skip) {
        link = AllocHeap(ISO_LINK_MAX + 1);
        if (link == NULL) {
            return ENOMEM;
        }
        rr.link = link;
        rr.link_capacity = ISO_LINK_MAX + 1;
        IsoParseRR(iv, rec, &rr);
    }

    /* What is it? Rock Ridge's word is better than the record's flags. */
    enum ro_kind kind = (rec->flags & ISO_FLAG_DIR) ? RO_DIR : RO_FILE;
    mode_t type = (kind == RO_DIR) ? S_IFDIR : S_IFREG;

    if (rr.cl != 0) {
        kind = RO_DIR;
        type = S_IFDIR;
    } else if (rr.px) {
        switch (rr.mode & POSIX_S_IFMT) {
        case POSIX_S_IFDIR:     kind = RO_DIR;      type = S_IFDIR; break;
        case POSIX_S_IFLNK:     kind = RO_SYMLINK;  type = S_IFLNK; break;
        case POSIX_S_IFCHR:     kind = RO_SPECIAL;  type = S_IFCHR; break;
        case POSIX_S_IFBLK:     kind = RO_SPECIAL;  type = S_IFBLK; break;
        case POSIX_S_IFIFO:     kind = RO_SPECIAL;  type = S_IFIFO; break;
        case POSIX_S_IFSOCK:    kind = RO_SPECIAL;  type = S_IFSOCK; break;
        default:                kind = RO_FILE;     type = S_IFREG; break;
        }
    }
    if (kind != RO_DIR && rr.sl && rr.link_length != 0) {
        kind = RO_SYMLINK;
        type = S_IFLNK;
    }

    struct ro_node* node = RoNodeCreate(&iv->ro, kind, ino);
    if (node == NULL) {
        if (link != NULL) {
            FreeHeap(link);
        }
        return ENOMEM;
    }

    int status = 0;
    if (kind == RO_DIR) {
        uint64_t disk_byte = ((uint64_t) rec->lba + rec->ear_length) << iv->lb_shift;
        uint32_t size = rec->size;
        if (rr.cl != 0) {
            status = IsoReadRelocated(iv, rr.cl, &disk_byte, &size);
        }
        if (status == 0) {
            status = RoNodeAddExtent(node, disk_byte, size);
            node->size = size;
        }

    } else if (kind == RO_SYMLINK) {
        uint8_t* target = AllocHeap(rr.link_length != 0 ? rr.link_length : 1);
        if (target == NULL) {
            status = ENOMEM;
        } else {
            memcpy(target, rr.link, rr.link_length);
            RoNodeSetInline(node, target, rr.link_length);
        }

    } else if (kind == RO_FILE) {
        status = RoNodeAddExtent(node, ((uint64_t) rec->lba + rec->ear_length) << iv->lb_shift, rec->size);
        node->size = rec->size;

        /* A file with its blocks interleaved with others', or compressed, can't be read as it is. */
        if (rec->unit_size != 0 || rec->gap != 0 || rr.zf) {
            node->error = ENOTSUP;
        }
    }

    if (link != NULL) {
        FreeHeap(link);
    }
    if (status != 0) {
        RoNodeFree(node);
        return status;
    }

    memset(st, 0, sizeof(*st));
    st->st_ino = ino;
    st->st_mode = type | (rr.px ? (rr.mode & 07555) : 0555);
    st->st_nlink = (rr.px && rr.nlink != 0) ? rr.nlink : 1;
    st->st_uid = rr.px ? rr.uid : 0;
    st->st_gid = rr.px ? rr.gid : 0;
    st->st_blksize = iv->lb_size;
    st->st_mtime = rr.have_mtime ? rr.mtime : IsoParseDate7(rec->raw + 18);
    st->st_atime = rr.have_atime ? rr.atime : st->st_mtime;
    st->st_ctime = rr.have_ctime ? rr.ctime : st->st_mtime;
    IsoSetSizes(iv, node, st);

    *out = node;
    return 0;
}

/*
* Adds the extents of the rest of a file that is in several records: they are the ones from 'next' on, as
* long as each one before has the multi-extent flag.
*/
static int IsoAddContinuations(struct iso_vol* iv, struct iso_scan* scan, struct ro_node* node, uint64_t next) {
    scan->pos = next;

    struct iso_rec rec;
    uint64_t position;

    for (uint32_t count = 0; count < RO_MAX_EXTENTS; ++count) {
        int status = IsoScanNext(scan, &rec, &position);
        if (status != 0) {
            return status == ENOENT ? EIO : status;     /* the file says it carries on, but the directory ends */
        }

        status = RoNodeAddExtent(node, ((uint64_t) rec.lba + rec.ear_length) << iv->lb_shift, rec.size);
        if (status != 0) {
            return status;
        }
        node->size += rec.size;

        if (!(rec.flags & ISO_FLAG_MULTI)) {
            return 0;
        }
    }
    return EFBIG;
}

/*
* ---------------------------------------------------------------------------
* Lookup and readdir
* ---------------------------------------------------------------------------
*/

indirect int IsoLookup(struct ro_node* dir, const char* name, struct ro_lookup* out) {
    struct iso_vol* iv = dir->vol->fs;

    struct iso_scan* scan = AllocHeap(sizeof(struct iso_scan));
    if (scan == NULL) {
        return ENOMEM;
    }
    int status = IsoScanOpen(scan, dir, 0);
    if (status != 0) {
        FreeHeap(scan);
        return status;
    }

    struct iso_rec rec;
    uint64_t position;
    uint64_t next = 0;

    /*
    * A name with exactly the right case is what we want. If there isn't one, the first that is the same
    * apart from case is as good (the same as FAT).
    */
    bool found = false;
    bool have_similar = false;
    uint64_t similar_position = 0;
    uint64_t similar_next = 0;

    while ((status = IsoScanNext(scan, &rec, &position)) == 0) {
        uint64_t after = scan->pos;

        if (IsoDescribeRecord(iv, scan, &rec)) {
            int match = RoNameMatch(name, scan->name);

            if (match == 2) {
                found = true;
                next = after;
                break;
            }
            if (match == 1 && !have_similar) {
                memcpy(scan->saved, rec.raw, rec.length);
                similar_position = position;
                similar_next = after;
                have_similar = true;
            }
        }

        if (rec.flags & ISO_FLAG_MULTI) {
            IsoScanSkipContinuations(scan);
        }
    }

    if (!found && have_similar) {
        status = IsoParseRecord(scan->saved, scan->saved[0], &rec);
        if (status == 0) {
            position = similar_position;
            next = similar_next;
            found = true;
        }
    }

    if (!found) {
        RoReaderClose(&scan->reader);
        FreeHeap(scan);
        return status != 0 ? status : ENOENT;
    }

    uint32_t ino;
    status = IsoRecordIno(dir, position, &ino);
    if (status == 0) {
        out->existing = KeTryFindAndReferenceExistingVnode(ino, dir->vol->dev);
        if (out->existing == NULL) {
            uint8_t flags = rec.flags;
            status = IsoMakeNode(iv, &rec, ino, &out->node, &out->st);

            if (status == 0 && (flags & ISO_FLAG_MULTI) && out->node->kind == RO_FILE) {
                status = IsoAddContinuations(iv, scan, out->node, next);
                if (status != 0) {
                    RoNodeFree(out->node);
                    out->node = NULL;
                } else {
                    IsoSetSizes(iv, out->node, &out->st);
                }
            }
        }
    }

    RoReaderClose(&scan->reader);
    FreeHeap(scan);
    return status;
}

indirect int IsoReadDir(struct ro_node* dir, struct transfer* io) {
    struct iso_vol* iv = dir->vol->fs;

    uint64_t index;
    if (RoReadDirEntryNumber(io, &index) != 0) {
        return EINVAL;
    }

    int status;
    if (RoDoDotEntries(dir, io, index, &status)) {
        return status;
    }
    uint64_t want = index - 2;

    /* Carry on from where the last one ended, if this is the next entry (or a later one). */
    uint64_t start_position = 0;
    uint64_t current = 0;
    if (want >= dir->hint_index) {
        start_position = dir->hint_pos;
        current = dir->hint_index;
    }

    struct iso_scan* scan = AllocHeap(sizeof(struct iso_scan));
    if (scan == NULL) {
        return ENOMEM;
    }
    status = IsoScanOpen(scan, dir, start_position);
    if (status != 0) {
        FreeHeap(scan);
        return status;
    }

    struct iso_rec rec;
    uint64_t position;

    while ((status = IsoScanNext(scan, &rec, &position)) == 0) {
        /* (a name too long to be in a struct dirent is not listed, though it can be opened) */
        bool shown = IsoDescribeRecord(iv, scan, &rec) && strlen(scan->name) <= RO_DIRENT_NAME_MAX;

        if (shown && current == want) {
            uint32_t ino;
            status = IsoRecordIno(dir, position, &ino);
            if (status == 0) {
                status = RoTransferDirEntry(&iv->ro, io, ino, IsoDirentType(&rec, &scan->rr), scan->name);
            }
            if (rec.flags & ISO_FLAG_MULTI) {
                IsoScanSkipContinuations(scan);
            }
            if (status == 0) {
                dir->hint_index = (uint32_t) (current + 1);
                dir->hint_pos = scan->pos;
            }
            break;
        }

        if (shown) {
            ++current;
        }
        if (rec.flags & ISO_FLAG_MULTI) {
            IsoScanSkipContinuations(scan);
        }
    }

    RoReaderClose(&scan->reader);
    FreeHeap(scan);

    /* Running off the end of the directory means there are no more entries: nothing is transferred. */
    return status == ENOENT ? 0 : status;
}
