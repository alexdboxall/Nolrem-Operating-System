#include <diskutil.h>
#include <string.h>
#include <spinlock.h>
#include <vfs.h>
#include <errno.h>
#include <log.h>
#include <heap.h>
#include <partition.h>
#include <diskcache.h>
#include <sys/stat.h>

#ifndef no_inline
#define no_inline __attribute__((noinline))
#endif

static struct spinlock lock;

/*
 * Stores how many disks of each type have been allocated so far.
 */
static int type_table[__DISKUTIL_NUM_TYPES];

/*
 * Filesystems get mounted to the VFS as drvX:, where X is an increasing number.
 * This value stores the number the next disk gets.
 */
static int next_mounted_disk_num = 0;

/*
 * Maps a drive type to a string that will form part of the drive name.
 */
static const char pageablerodata type_strings[__DISKUTIL_NUM_TYPES][6] = {
	[DISKUTIL_TYPE_FIXED] 	    = "hd",
	[DISKUTIL_TYPE_FLOPPY] 	    = "fd",
	[DISKUTIL_TYPE_NETWORK]		= "net",
	[DISKUTIL_TYPE_OPTICAL]		= "cd",
	[DISKUTIL_TYPE_OTHER]		= "other",
	[DISKUTIL_TYPE_RAM]			= "ram",
	[DISKUTIL_TYPE_REMOVABLE]	= "rm",
	[DISKUTIL_TYPE_VIRTUAL]		= "virt",
};

/**
 * Initialises the disk utility functions. Must be called before any partitions
 * are created or any drive names are generated.
 */
pageable void KeInitDiskUtil(void) {
    KeInitSpinlock(&lock);
    memset(type_table, 0, sizeof(type_table));
}

/**
 * Given a string and an integer less than 1000, it converts the integer to a
 * string, and appends it to the end of the existing string, in place. The
 * string should have enough buffer allocated to fit the number.
 * 
 * Returns 0 on success, else EINVAL.
 */
static pageable int KeAppendNumberToString(char* str, int num) {
    if (str == NULL || num >= 1000) {
        return EINVAL;
    }

    char num_str[4];
    memset(num_str, 0, 4);
    if (num < 10) {
        num_str[0] = num + '0';

    } else if (num < 100) {
        num_str[0] = (num / 10) + '0';
        num_str[1] = (num % 10) + '0';

    } else {
        num_str[0] = (num / 100) + '0';
        num_str[1] = ((num / 10) % 10) + '0';
        num_str[2] = (num % 10) + '0';
    }

    strcat(str, num_str);
    return 0;
}

/*
 * The counters are changed with `lock` held, which is a spinlock, so nothing can be paged in while it is. These two are
 * the only code that holds it, and are kept apart (no_inline) from the name generators, which are pageable.
 */
static no_inline int KeNextMountedDiskNum(void) {
    KeAcquireSpinlock(&lock);
    int disk_num = next_mounted_disk_num++;
    KeReleaseSpinlock(&lock);
    return disk_num;
}

static no_inline int KeNextDiskNumOfType(int type) {
    KeAcquireSpinlock(&lock);
    int disk_num = type_table[type]++;
    KeReleaseSpinlock(&lock);
    return disk_num;
}

/**
 * Returns the name the next-mounted filesystem should receive (e.g. drv0, 
 * drv1, etc.) Each call to this function will return a different string. The 
 * caller is responsible for freeing the returned string.
 */
export pageable char* KeGenerateNewMountedDiskName() {
    char name[16];
    strcpy(name, "drv");

    int disk_num = KeNextMountedDiskNum();

    KeAppendNumberToString(name, disk_num);

    KeLogPrintf("MNT : %s\n", name);
    return KeStrdup(name);
}

/**
 * Returns the name the next-mounted raw disk should receive, based on its type 
 * (e.g. raw-hd0, raw-hd1, raw-fd0). Each call to this function will return a 
 * different string. The caller is responsible for freeing the returned string.
 */
export pageable char* KeGenerateNewRawDiskName(int type) {
    char name[16] = "raw-";

    if (type >= __DISKUTIL_NUM_TYPES || type < 0) {
        type = DISKUTIL_TYPE_OTHER;
    }

    strcat(name, type_strings[type]);

    int disk_num = KeNextDiskNumOfType(type);

    KeAppendNumberToString(name, disk_num);
    KeLogPrintf("RAW : %s\n", name);
    return KeStrdup(name);
}

/**
 * Generates and returns the name of a partition from its partition index within
 * a drive (e.g. part0, part1). The caller must free the returned string.
 */
static pageable char* KeGetPartitionNameString(int index) {
    char name[16] = "part";
    KeAppendNumberToString(name, index);
    KeLogPrintf("PART: %s\n", name);
    return KeStrdup(name);
}

/**
 * Given a disk (and what kind of disk it is, a DISKUTIL_TYPE_ value), this function detects, creates and mounts
 * partitions on that disk. For each detected partition, the filesystem is also detected, and that 
 * is mounted if it exists. If the disk has no partitions,= a 'whole disk 
 * partition' will be created, the filesystem will still be detected.
 */
export pageable void KeCreateDiskPartitions(struct file* disk, int disk_type) {
    /*
     * Every disk that gets partitions gets the block cache (a disk that is handed to
     * us again has changed, so its cache is emptied). RAM disks are memory
     * already, so caching them would only use more. Not being able to cache is not
     * an error: the disk just works without.
     */
    /*if (disk_type != DISKUTIL_TYPE_RAM) {
        int cache_res = KeDiskCacheAttach(disk->node);
        if (cache_res != 0) {
            KeLogPrintf("DISKCACHE: not caching this disk (error %d)\n", cache_res);
        }
    }*/

    struct file** partitions = KeGetPartitionsForDisk(disk, disk_type);

    /*
     * The disk keeps the name strings for as long as it exists (the partition
     * helper stores the pointer), so a name is only freed here if it wasn't
     * accepted.
     */
    if (partitions == NULL || partitions[0] == NULL) {
        struct stat st = disk->node->stat;
        struct file* whole = KeCreatePartition(disk, 0, st.st_size, 0, st.st_blksize, 0, false);
        char* name = KeGetPartitionNameString(0);
        if (whole != NULL && name != NULL) {
            struct vnode* whole_disk = whole->node;
            if (VnodeCreate(disk->node, &whole_disk, name, 0, 0) != 0) {
                FreeHeap(name);
            }
        } else {
            FreeHeap(name);
        }
        FreeHeap(partitions);
        return;
    }
    
    for (int i = 0; partitions[i]; ++i) {
        struct vnode* partition = partitions[i]->node;
        char* str = KeGetPartitionNameString(i);
        if (str == NULL) {
            continue;
        }
        if (VnodeCreate(disk->node, &partition, str, 0, 0) != 0) {
            FreeHeap(str);
        }
    }
    FreeHeap(partitions);       /* just the array: the partition files themselves are permanent */
}

export pageable void KeInitDiskPartitionHelper(struct disk_partition_helper* helper) {
    helper->num_partitions = 0;
}

export int KeDiskFollowHelper(
    struct disk_partition_helper* helper, struct vnode** out, const char* name
) {
    for (int i = 0; i < helper->num_partitions; ++i) {
        if (!strcmp(helper->partition_names[i], name)) {
            *out = helper->partitions[i];
            KeRefObject(*out);      /* what VnodeFollow gives back is the caller's to give back */
            return 0;
        }
    }
    *out = NULL;
    return EINVAL;
}

export int KeDiskCreateHelper(
    struct disk_partition_helper* helper, struct vnode** in, const char* name
) {
    if (helper->num_partitions >= MAX_PARTITIONS_PER_DISK) {
        return EINVAL;
    }
    helper->partitions[helper->num_partitions] = *in;
    helper->partition_names[helper->num_partitions] = (char*) name;
    helper->num_partitions++;
    return 0;
}