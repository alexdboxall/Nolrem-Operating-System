/*
* iso_rr.c - Rock Ridge (and the System Use Sharing Protocol that carries it)
*
* The System Use area at the end of a directory record is a list of entries, each
* of which is a two letter signature, a length (which includes the first four
* bytes), a version, and then its data. If it doesn't fit, a CE entry says where
* the rest is.
*/

#include <common.h>
#include <errno.h>
#include <string.h>
#include <heap.h>
#include <unaligned.h>
#include <fs/iso9660/iso_private.h>

/* How many times a continuation area can lead to another before we give up (a loop would be endless). */
#define ISO_MAX_CE_DEPTH 4

/*
* A date and time in the 7 byte form of a directory record: the years since 1900, month, day, hour,
* minute, second, and the offset from UTC in units of 15 minutes. 0 if it isn't a date.
*/
uint64_t IsoParseDate7(const uint8_t* p) {
    int tz = (int) (int8_t) p[6] * 15;
    return RoUnixTime(1900 + p[0], p[1], p[2], p[3], p[4], p[5], tz);
}

/* The 17 byte form: sixteen digits and the offset (as above). */
static uint64_t IsoParseDate17(const uint8_t* p) {
    int digits[14];
    for (int i = 0; i < 14; ++i) {
        if (p[i] < '0' || p[i] > '9') {
            return 0;
        }
        digits[i] = p[i] - '0';
    }
    int year = digits[0] * 1000 + digits[1] * 100 + digits[2] * 10 + digits[3];
    int month = digits[4] * 10 + digits[5];
    int day = digits[6] * 10 + digits[7];
    int hour = digits[8] * 10 + digits[9];
    int minute = digits[10] * 10 + digits[11];
    int second = digits[12] * 10 + digits[13];
    return RoUnixTime(year, month, day, hour, minute, second, (int) (int8_t) p[16] * 15);
}

static void IsoAppendLink(struct iso_rr* rr, const char* text, size_t length) {
    if (rr->link == NULL) {
        return;
    }
    for (size_t i = 0; i < length; ++i) {
        if (rr->link_length + 1 >= rr->link_capacity) {
            return;     /* too long: the target is cut off */
        }
        rr->link[rr->link_length++] = text[i];
    }
    rr->link[rr->link_length] = '\0';
}

/*
* SL: the target of a symbolic link, as a list of components, each with its own flags and length. A
* component can be carried on in the next one (or the next entry), and a '/' goes between them.
*/
static void IsoParseSymlink(struct iso_rr* rr, const uint8_t* p, uint32_t length) {
    if (length < 5) {
        return;
    }
    rr->sl = true;
    if (rr->link == NULL) {
        return;     /* it's a link, but nobody wants to know where to */
    }

    uint32_t at = 5;
    bool continued = rr->link_continues;

    while (at + 2 <= length) {
        uint8_t flags = p[at];
        uint8_t component_length = p[at + 1];
        if (at + 2 + component_length > length) {
            break;
        }

        if (!continued && rr->link_length != 0 && rr->link[rr->link_length - 1] != '/') {
            IsoAppendLink(rr, "/", 1);
        }

        if (flags & 0x02) {                     /* CURRENT */
            IsoAppendLink(rr, ".", 1);
        } else if (flags & 0x04) {              /* PARENT */
            IsoAppendLink(rr, "..", 2);
        } else if (flags & 0x18) {              /* ROOT, or VOLROOT: both are "/" for us */
            IsoAppendLink(rr, "/", 1);
        } else if (!(flags & 0x20)) {           /* (HOST is not something we can do anything with) */
            IsoAppendLink(rr, (const char*) p + at + 2, component_length);
        }

        continued = (flags & 0x01) != 0;
        at += 2u + component_length;
    }

    rr->link_continues = continued;
}

static void IsoParseTimes(struct iso_rr* rr, const uint8_t* p, uint32_t length) {
    if (length < 5) {
        return;
    }
    uint8_t flags = p[4];
    uint32_t each = (flags & 0x80) ? 17 : 7;
    uint32_t at = 5;

    /* The times are there in this order, for the ones that the flags say. */
    for (int bit = 0; bit < 7; ++bit) {
        if (!(flags & (1 << bit))) {
            continue;
        }
        if (at + each > length) {
            return;
        }
        uint64_t t = (flags & 0x80) ? IsoParseDate17(p + at) : IsoParseDate7(p + at);
        at += each;

        if (bit == 1) {
            rr->mtime = t;
            rr->have_mtime = true;
        } else if (bit == 2) {
            rr->atime = t;
            rr->have_atime = true;
        } else if (bit == 3) {                  /* "attributes": when the file's status last changed */
            rr->ctime = t;
            rr->have_ctime = true;
        }
    }
}

static void IsoWalkSusp(struct iso_vol* iv, const uint8_t* p, uint32_t length, struct iso_rr* rr, int depth) {
    while (length >= 4) {
        uint32_t entry = p[2];
        if (entry < 4 || entry > length) {
            return;
        }

        if (p[0] == 'S' && p[1] == 'T') {                       /* the end */
            return;

        } else if (p[0] == 'C' && p[1] == 'E' && entry >= 28) {
            uint32_t block = ReadUnaligned32LE(p + 4);
            uint32_t offset = ReadUnaligned32LE(p + 12);
            uint32_t size = ReadUnaligned32LE(p + 20);

            /* It's inside one block, and not something strange. */
            if (depth < ISO_MAX_CE_DEPTH && size != 0 && size <= iv->lb_size
                    && offset < iv->lb_size && offset + size <= iv->lb_size) {
                uint8_t* area = AllocHeap(size);
                if (area != NULL) {
                    uint64_t where = ((uint64_t) block << iv->lb_shift) + offset;
                    if (RoDiskReadBytes(&iv->ro, where, area, size) == 0) {
                        IsoWalkSusp(iv, area, size, rr, depth + 1);
                    }
                    FreeHeap(area);
                }
            }

        } else if (p[0] == 'P' && p[1] == 'X' && entry >= 36) {
            rr->px = true;
            rr->mode = ReadUnaligned32LE(p + 4);
            rr->nlink = ReadUnaligned32LE(p + 12);
            rr->uid = ReadUnaligned32LE(p + 20);
            rr->gid = ReadUnaligned32LE(p + 28);

        } else if (p[0] == 'T' && p[1] == 'F') {
            IsoParseTimes(rr, p, entry);

        } else if (p[0] == 'N' && p[1] == 'M' && entry >= 5) {
            uint8_t flags = p[4];
            /* (An NM for "." or ".." isn't a name. Those records aren't looked at anyway.) */
            if (!(flags & 0x06)) {
                uint32_t part = entry - 5;
                if (rr->name_length + part > RO_NAME_MAX) {
                    part = RO_NAME_MAX - rr->name_length;
                }
                memcpy(rr->name + rr->name_length, p + 5, part);
                rr->name_length += part;
                rr->name[rr->name_length] = '\0';
                rr->nm = true;
            }

        } else if (p[0] == 'S' && p[1] == 'L') {
            IsoParseSymlink(rr, p, entry);

        } else if (p[0] == 'C' && p[1] == 'L' && entry >= 12) {
            rr->cl = ReadUnaligned32LE(p + 4);

        } else if (p[0] == 'R' && p[1] == 'E') {
            rr->re = true;

        } else if (p[0] == 'Z' && p[1] == 'F') {
            rr->zf = true;
        }

        p += entry;
        length -= entry;
    }
}

void IsoParseRR(struct iso_vol* iv, const struct iso_rec* rec, struct iso_rr* rr) {
    /* The caller can have set 'link' and 'link_capacity' first, and they're kept. */
    char* link = rr->link;
    uint32_t link_capacity = rr->link_capacity;
    memset(rr, 0, sizeof(*rr));
    rr->link = link;
    rr->link_capacity = link_capacity;
    if (link != NULL && link_capacity != 0) {
        link[0] = '\0';
    }

    if (rec->su_length <= iv->su_skip) {
        return;
    }
    IsoWalkSusp(iv, rec->su + iv->su_skip, rec->su_length - iv->su_skip, rr, 0);
}

/*
* Does this volume have Rock Ridge? The first record of the root directory (its "." entry) says so, with an SP
* entry at the very start of the System Use area, and that also says how many bytes to skip at the start
* of the System Use area of every other record. Some old discs have the Rock Ridge entries but no SP, so a PX
* or an RR entry will do.
*/
bool IsoDetectRockRidge(struct iso_vol* iv, const struct iso_rec* root_dot, uint8_t* skip_out) {
    (void) iv;
    *skip_out = 0;

    const uint8_t* p = root_dot->su;
    uint32_t length = root_dot->su_length;

    if (length >= 7 && p[0] == 'S' && p[1] == 'P' && p[2] == 7 && p[4] == 0xBE && p[5] == 0xEF) {
        *skip_out = p[6];
        return true;
    }

    while (length >= 4) {
        uint32_t entry = p[2];
        if (entry < 4 || entry > length) {
            break;
        }
        if ((p[0] == 'R' && p[1] == 'R') || (p[0] == 'P' && p[1] == 'X') || (p[0] == 'E' && p[1] == 'R')) {
            return true;
        }
        p += entry;
        length -= entry;
    }
    return false;
}
