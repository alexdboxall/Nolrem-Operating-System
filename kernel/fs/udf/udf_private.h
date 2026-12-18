#pragma once

/*
* Internal header for the UDF driver (read only): UDF 1.02 up to 2.60, as found on DVDs, Blu-rays,
* CD-RWs and the discs that Windows and Linux make.
*
* What a UDF volume is: an "anchor" (sector 256, or 256 sectors before the end, or the last sector) says where
* the Volume Descriptor Sequence is, which describes the partitions that make up the disc and how the
* "logical volume" is laid out on them (the partition maps). The logical volume has a File Set
* Descriptor, which says where the root directory is. A file or directory is a File Entry (an "ICB") that
* has either the data in it, or a list of allocation descriptors saying where it is. A directory's data
* is a list of File Identifier Descriptors, a name and the ICB for each.
*
* The kinds of partition map that it can handle are:
*
*   Physical    (type 1) just a stretch of the disc. What DVDs and hard disks have.
*   Virtual     (type 2 "*UDF Virtual Partition") CD-R and DVD-R's, where the Virtual Allocation Table at the
*               end of the disc says where each block really is, so the disc can be added to.
*   Sparable    (type 2 "*UDF Sparable Partition") CD-RW and DVD-RAM, where some bad packets are replaced
*               by spare ones, listed in the sparing table.
*   Metadata    (type 2 "*UDF Metadata Partition") UDF 2.50 and up, where all the directories and
*               File Entries are in one file so they can be kept close together.
*
* It does not do: the Unallocated Space Entries or space bitmaps (it never writes), named streams, or
* extended attributes. A disc written in several sessions is read as it is at the end of the last one
* only if the last block of the device is the end of it (see UdfLoadVat).
*
* The files that make up the driver are:
*
*   udf_core.c   mounting: the anchor, the volume descriptors, the partition maps, the File Set
*   udf_icb.c    mapping blocks to the disc, reading File Entries and their allocation descriptors
*   udf_dir.c    directories: File Identifier Descriptors, lookup and readdir
*
* Inode numbers are the (physical) block that the File Entry is in, which doesn't fit in 32 bits for
* a disc of more than 2 TB of 512 byte blocks (EOVERFLOW).
*/

#include <fs/rocommon/ro_common.h>

#include <mutex.h>

/* Tag identifiers (of descriptors) */
#define UDF_TAG_PVD     1       /* Primary Volume Descriptor */
#define UDF_TAG_AVDP    2       /* Anchor Volume Descriptor Pointer */
#define UDF_TAG_VDP     3       /* Volume Descriptor Pointer */
#define UDF_TAG_PD      5       /* Partition Descriptor */
#define UDF_TAG_LVD     6       /* Logical Volume Descriptor */
#define UDF_TAG_TD      8       /* Terminating Descriptor */
#define UDF_TAG_FSD     256     /* File Set Descriptor */
#define UDF_TAG_FID     257     /* File Identifier Descriptor */
#define UDF_TAG_AED     258     /* Allocation Extent Descriptor */
#define UDF_TAG_IE      259     /* Indirect Entry */
#define UDF_TAG_FE      261     /* File Entry */
#define UDF_TAG_EFE     266     /* Extended File Entry */

/* File types, in the ICB tag of a File Entry */
#define UDF_FT_UNSPECIFIED  0   /* (what the VAT of UDF 1.50 is) */
#define UDF_FT_DIRECTORY    4
#define UDF_FT_FILE         5
#define UDF_FT_BLOCK        6
#define UDF_FT_CHAR         7
#define UDF_FT_FIFO         9
#define UDF_FT_SOCKET       10
#define UDF_FT_SYMLINK      12
#define UDF_FT_VAT          248
#define UDF_FT_REALTIME     250
#define UDF_FT_META         250 /* (these two are the same: a metadata file is just 'real time' for the sake of it) */
#define UDF_FT_META_MIRROR  251
#define UDF_FT_META_BITMAP  252

/* How the allocation descriptors of a file entry are laid out (its ICB tag flags & 7) */
#define UDF_AD_SHORT        0
#define UDF_AD_LONG         1
#define UDF_AD_EXTENDED     2
#define UDF_AD_INLINE       3   /* there aren't any: the data is in the File Entry */

/* File Identifier Descriptor characteristics */
#define UDF_FID_HIDDEN      0x01
#define UDF_FID_DIRECTORY   0x02
#define UDF_FID_DELETED     0x04
#define UDF_FID_PARENT      0x08

#define UDF_MAX_PARTITIONS  8
#define UDF_MAX_MAPS        16

/* Returned (internally) by UdfReadTagged when the block is not a descriptor that has the right tag. Positive values are errors. */
#define UDF_NO_TAG          (-1)

/* A partition (from a Partition Descriptor) */
struct udf_partition {
    bool valid;
    uint16_t number;
    uint32_t vdsn;                      /* its sequence number: when there are two of them, the higher is the one */
    uint32_t start;                     /* in blocks, from the start of the disc */
    uint32_t length;                    /* in blocks */
};

enum udf_map_type {
    UDF_MAP_PHYSICAL = 1,
    UDF_MAP_VIRTUAL,
    UDF_MAP_SPARABLE,
    UDF_MAP_METADATA,
};

/*
* A partition map (of the logical volume): where 'partition reference number N' in an address goes.
*/
struct udf_map {
    enum udf_map_type type;
    uint8_t partition;                  /* the underlying physical one: an index into the volume's partitions */

    /* Sparable: packets of this many blocks (a power of 2) can have been moved. */
    uint32_t packet_length;
    uint32_t spare_count;
    uint32_t* spares;                   /* spare_count pairs: the first block of the packet that was replaced, and of what replaced it */

    /* Virtual: the Virtual Allocation Table. The first 'vat_header' bytes of it aren't entries. */
    struct ro_node* vat;
    uint32_t vat_header;
    uint32_t vat_entries;

    /* Metadata: the file that has the metadata in it. */
    struct ro_node* meta;
};

struct udf_vol {
    struct ro_vol ro;                   /* first, so a struct ro_vol* is also one of these */

    uint32_t lb_size;                   /* the logical block size, which is also what the disc's sectors are */
    uint8_t lb_shift;
    uint64_t blocks;                    /* how many blocks the device has */

    struct udf_partition partitions[UDF_MAX_PARTITIONS];
    struct udf_map maps[UDF_MAX_MAPS];
    uint32_t map_count;

    /*
    * The Virtual Allocation Table can be large (4 bytes for every block of the disc), so it is not kept
    * in memory, only the block of it that was last used. That's looked at from any thread, so there's a lock.
    */
    struct mutex vat_lock;
    uint8_t* vat_block;
    uint64_t vat_block_index;           /* which block of the VAT file is in vat_block, if vat_block_valid */
    bool vat_block_valid;

    char label[129];
};

/* udf_icb.c */
int UdfReadTagged(struct udf_vol* uv, uint64_t block, uint32_t location, uint16_t* ident, uint8_t* buffer);
int UdfMapBlock(struct udf_vol* uv, uint16_t partref, uint32_t lbn, uint64_t* block);
int UdfBuildNode(struct udf_vol* uv, uint16_t partref, uint32_t lbn, uint32_t ino, struct ro_node** out, struct stat* st);
int UdfDecodeCS0(const uint8_t* ident, size_t length, char* out, size_t out_size);
uint64_t UdfTimestamp(const uint8_t* t);

/* udf_dir.c */
int UdfLookup(struct ro_node* dir, const char* name, struct ro_lookup* out);
int UdfReadDir(struct ro_node* dir, struct transfer* io);

/* udf_core.c */
extern const struct ro_fs_ops udf_fs_ops;

/* udf_icb.c: more */
#define UDF_ANY_LOCATION 0xFFFFFFFFu    /* as the 'location' of UdfReadTagged: don't check the tag's own block number */
uint8_t UdfTagChecksum(const uint8_t* tag);
bool UdfTagValid(const uint8_t* tag, uint32_t location, uint16_t* ident);
/* the length of the path (0 if it is empty), or a negative error */
int UdfSymlinkTarget(const uint8_t* data, size_t length, char* out, size_t out_size);
int UdfLoadVat(struct udf_vol* uv, uint32_t map_index);
int UdfLoadMetadata(struct udf_vol* uv, uint32_t map_index, uint32_t main_lbn, uint32_t mirror_lbn);
int UdfFindPhysicalMap(const struct udf_vol* uv, uint8_t partition);
