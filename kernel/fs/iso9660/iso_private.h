#pragma once

/*
* Internal header for the ISO 9660 driver (read only).
*
* Besides plain ISO 9660 (level 1 to 3 names, of any block size from 512 to
* 4096, with files in several extents), it understands:
*
*   Rock Ridge   (SUSP/RRIP) long names, permissions, owners, times, symbolic links and
*                relocated directories (CL and RE), which is what Unix tools put on a disc.
*   Joliet       long Unicode names. Used when there's no Rock Ridge.
*
* It does not do: High Sierra, the ISO 9660:1999 enhanced descriptor, interleaved files,
* compressed (zisofs) files (they are seen, but fail with ENOTSUP when read), CD-ROM XA or
* Apple extensions, or El Torito (booting only needs the raw disc, not this driver).
*
* The files that make up the driver are:
*
*   iso_core.c   mounting: finding the volume descriptors and deciding which names to use
*   iso_dir.c    directory records: walking a directory, lookup, readdir, making nodes
*   iso_rr.c     the Rock Ridge (and SUSP) entries in the System Use area of a record
*
* Files and directories are identified (their inode number) by where their directory
* record is on the disc, in units of two bytes (records are always an even length, so
* two records never share one). Inode numbers are 32 bits, so anything with its
* record beyond the first 8 GB of the disc can't be given one (EOVERFLOW). Directories
* are written first by every tool that makes these, so this does not happen in practice.
*/

#include <fs/rocommon/ro_common.h>

/* Volume descriptors are in 2048 byte sectors from sector 16, whatever the block size is. */
#define ISO_SECTOR              2048
#define ISO_FIRST_VD_SECTOR     16
#define ISO_MAX_VDS             64

/* A directory record is 34 bytes plus its name, and is at most 255. */
#define ISO_REC_MIN             34
#define ISO_REC_MAX             255

#define ISO_FLAG_HIDDEN         0x01
#define ISO_FLAG_DIR            0x02
#define ISO_FLAG_ASSOC          0x04        /* "associated file": the Mac resource fork of the file with the same name */
#define ISO_FLAG_MULTI          0x80        /* the file goes on in the next record */

struct iso_vol {
    struct ro_vol ro;                       /* first, so a struct ro_vol* is also one of these */

    uint32_t lb_size;                       /* the logical block size */
    uint8_t lb_shift;
    uint64_t volume_blocks;

    bool joliet;                            /* the names are the Joliet ones */
    bool rock_ridge;                        /* there is Rock Ridge on the primary tree (and that's what is used) */
    uint8_t su_skip;                        /* bytes to skip at the start of every System Use area (SUSP SP entry) */

    char label[33];
};

/*
* A directory record that's been checked and taken apart. It points into the bytes of the record.
*/
struct iso_rec {
    const uint8_t* raw;
    uint32_t length;
    uint8_t ear_length;                     /* blocks of extended attributes before the data */
    uint8_t flags;
    uint8_t unit_size;
    uint8_t gap;
    uint32_t lba;
    uint32_t size;
    const uint8_t* name;
    uint8_t name_length;
    const uint8_t* su;                      /* System Use area */
    uint32_t su_length;
};

/*
* What the Rock Ridge entries of a record say. 'link' (which the caller gives, if it wants a symbolic
* link's target) is filled in as a null terminated string.
*/
struct iso_rr {
    bool px;
    uint32_t mode;                          /* POSIX (not this system's) */
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;

    bool have_mtime, have_atime, have_ctime;
    uint64_t mtime, atime, ctime;

    bool nm;
    uint16_t name_length;
    char name[RO_NAME_MAX + 1];

    bool sl;
    char* link;
    uint32_t link_capacity;
    uint32_t link_length;
    bool link_continues;                     /* the last component carries on in the next SL entry */

    uint32_t cl;                            /* the real place of a relocated directory (its record here is a placeholder) */
    bool re;                                /* this is a relocated directory (in the "rr_moved" directory), not to be shown there */
    bool zf;                                /* compressed */
};

/* iso_rr.c */
void IsoParseRR(struct iso_vol* iv, const struct iso_rec* rec, struct iso_rr* rr);
bool IsoDetectRockRidge(struct iso_vol* iv, const struct iso_rec* root_dot, uint8_t* skip_out);
uint64_t IsoParseDate7(const uint8_t* p);

/* iso_dir.c */
int IsoParseRecord(const uint8_t* bytes, uint32_t available, struct iso_rec* rec);
int IsoLookup(struct ro_node* dir, const char* name, struct ro_lookup* out);
int IsoReadDir(struct ro_node* dir, struct transfer* io);
int IsoMakeNode(struct iso_vol* iv, const struct iso_rec* rec, uint32_t ino, struct ro_node** out, struct stat* st);
void IsoMakeName(const struct iso_vol* iv, const struct iso_rec* rec, const struct iso_rr* rr, char* out);
void IsoStripVersion(char* name, bool trailing_dot);

/* iso_core.c */
extern const struct ro_fs_ops iso_fs_ops;
