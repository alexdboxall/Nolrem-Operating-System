#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
* Finding the partitions of a disk from what is written on it. This doesn't touch any device or
* vnode: sectors are read through a callback, so it can be tested on its own.
*
* The schemes it knows:
*   MBR   the table in sector 0, including logical drives in extended partitions (a chain of
*         "EBRs", which is how a disk gets more than four)
*   GPT   the GUID Partition Table. It's checked as hard as the specification allows (both CRCs,
*         the sizes and the ranges), and if the primary copy at the start of the disk is bad, the
*         backup copy at the end is used. A disk with a GPT has a "protective" MBR (one partition,
*         type 0xEE, that covers the disk), so that old software doesn't think the disk is empty.
*         Where an MBR has real partitions as well as the protective one (a "hybrid" MBR), the GPT
*         is the truth.
*   none  The disk is one filesystem and has no table (a floppy disk, a USB stick formatted with no
*         partitions, a CD). This is the answer for a disk with no table, and also for a disk
*         whose first sector only looks a bit like one: the boot sector of a FAT filesystem has the same
*         0x55 0xAA at the end as an MBR does, and the bytes where an MBR has its table are just part of the
*         boot code. So a table has to pass every sanity check (see MbrParse) or it isn't one.
*/

enum part_scheme {
    PART_SCHEME_NONE,
    PART_SCHEME_MBR,
    PART_SCHEME_GPT,
};

struct part_info {
    uint64_t first_lba;         /* in sectors of the device */
    uint64_t sectors;
    uint8_t mbr_type;           /* the MBR's type byte (0 for GPT) */
    uint8_t type_guid[16];      /* GPT's partition type, as it is on the disk (all zero for MBR) */
    bool boot;                  /* MBR: the active flag. GPT: "legacy BIOS bootable" */
    bool logical;               /* MBR: in an extended partition */
};

/* Reads 'count' sectors from sector 'lba' into 'buffer'. Returns 0, or an error (including a read past the end). */
typedef int (*part_read_fn)(void* context, uint64_t lba, uint32_t count, void* buffer);

/*
* Looks for a partition table. 'total_sectors' is the size of the disk, or 0 if it's not known (then
* nothing is checked against the end of the disk, and a backup GPT can't be looked for).
*
* At most 'max' partitions are returned (in 'out'), with how many in 'count'. The scheme is PART_SCHEME_NONE
* if there's no table, in which case 'count' is 0. An error is only returned if the disk can't be read at all.
*
* The partitions aren't "usable" in any sense, they're only what the table says. Extended partitions
* (the containers) and the protective partition aren't in the list.
*/
int KeScanPartitionTable(
    part_read_fn read, void* context, uint32_t sector_size, uint64_t total_sectors,
    struct part_info* out, int max, int* count, enum part_scheme* scheme
);

/* The CRC-32 that GPT uses (the same as zip and Ethernet). */
uint32_t KeCrc32(uint32_t crc, const void* data, size_t length);
