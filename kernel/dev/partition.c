
/*
 * dev/partition.c - Disk Partitions
 *
 * Implements functions for detecting and returning partitions on a disk, and a
 * partition device driver that sits between the filesystem and the disk driver.
 */

#include <heap.h>
#include <vfs.h>
#include <log.h>
#include <errno.h>
#include <string.h>
#include <transfer.h>
#include <sys/stat.h>
#include <dirent.h>
#include <aio.h>
#include <filesystem.h>
#include <diskutil.h>
#include <partition.h>
#include <partscan.h>
#include <divmod.h>

struct partition_data {
    struct file* fs;
    struct file* disk;
    int id;
    uint64_t start_byte;
    uint64_t length_bytes;
    int disk_bytes_per_sector;
    int media_type;
    bool boot;
};

struct partition_async_context {
    struct aio* aio;
    struct aio* subaio;
};

indirect static void KePartitionAccessAsyncCallback(void* _aio) {
    struct aio* aio = _aio;
    struct aio* subaio = aio->sub;

    if (subaio->result_code == 0) {
        struct transfer* tr = &aio->transfer;
        struct transfer real_transfer = subaio->transfer;
        uint64_t length = subaio->extra_data;

        uint64_t bytes_transferred = length - real_transfer.length_remaining;

        tr->offset += bytes_transferred;
        tr->length_remaining -= bytes_transferred;
        tr->address = ((uint8_t*) tr->address) + bytes_transferred;
    }

    KeSignalDoneIO(aio, subaio->result_code);
    FreeHeap(subaio);
}

static int KePartitionAccess(struct aio* aio, bool write) {
    struct vnode* node = aio->node;
    struct transfer* tr = &aio->transfer;
    struct partition_data* partition = node->data;
   
    uint64_t start_addr = tr->offset + partition->start_byte;
    int64_t length = tr->length_remaining;
    if (tr->offset + tr->length_remaining > partition->length_bytes) {
        length = ((int64_t) partition->length_bytes) - ((int64_t) tr->offset);
    }
    if (length < 0) {
        length = 0;     /* starts beyond the end of the partition: nothing to transfer, not a huge unsigned count */
    }

    struct transfer real_transfer = *tr;
    real_transfer.length_remaining = length;
    real_transfer.offset = start_addr;

    struct aio* subaio = AllocHeap(sizeof(struct aio));
    if (subaio == NULL) {
        return ENOMEM;
    }
    KeCreateIO(subaio, partition->disk, real_transfer, KePartitionAccessAsyncCallback, (void*) aio);
    aio->sub = subaio;
    subaio->extra_data = length;
    int res = (write ? KeWriteFile : KeReadFile)(subaio);
    if (res != 0) {
        /* Not queued, so it will never be signalled: finish it off ourselves (see KeFileAccess). */
        aio->sub = NULL;
        subaio->callback = NULL;
        KeSignalDoneIO(subaio, res);
        KeWaitIO(subaio, TIMEOUT_INFINITE);
        FreeHeap(subaio);
    }
    return res;
}

indirect static int KePartitionRead(struct aio* aio) {   
    return KePartitionAccess(aio, false);
}

indirect static int KePartitionWrite(struct aio* aio) {
    return KePartitionAccess(aio, true);
}

indirect static int KePartitionCreate(struct vnode* node, struct vnode** fs, const char*, int flags, mode_t mode) {
    struct partition_data* partition = node->data;
    if (partition->fs != NULL) {
        return EALREADY;
    }

    partition->fs = KeCreateFile(*fs, (int) mode, flags, true, true);
    if (partition->fs == NULL) {
        return ENOMEM;
    }
    return 0;
}

indirect static int KePartitionFollow(struct vnode* node, struct vnode** out, const char* name) {
    struct partition_data* partition = node->data;

    if (!strcmp(name, "fs")) {
        if (partition->fs == NULL) {
            return EINVAL;
        }
        
        *out = partition->fs->node;
        KeRefObject(*out);          /* what VnodeFollow gives back is the caller's to give back */
        return 0;
    }

    return EINVAL;
}

static const struct vnode_operations dev_ops = {
    .read           = KePartitionRead,
    .write          = KePartitionWrite,
    .create         = KePartitionCreate,
    .follow         = KePartitionFollow,
};

pageable struct file* KeCreatePartition(
    struct file* disk, uint64_t start, uint64_t length, int id, 
    int sector_size, int media_type, bool boot
) {
    struct partition_data* data = AllocHeap(sizeof(struct partition_data));
    if (data == NULL) {
        return NULL;
    }
    data->disk = disk;
    data->disk_bytes_per_sector = sector_size;
    data->id = id;
    data->length_bytes = length;
    data->start_byte = start;
    data->media_type = media_type;
    data->boot = boot;
    data->fs = NULL;

    struct vnode* node = KeCreateVnode(dev_ops, (struct stat) {
        .st_mode = S_IFBLK | S_IRWXU | S_IRWXG | S_IRWXO,
        .st_blksize = sector_size,
        .st_blocks = (blkcnt_t) KeUDivMod64By32(length, (uint32_t) sector_size, &(uint32_t) { 0 }),
        .st_nlink = 1,
        .st_size = length,
        .st_dev = KeNextDevId()
    });

    if (node == NULL) {
        FreeHeap(data);
        return NULL;
    }
    node->data = data;

    struct file* partition = KeCreateFile(node, 0, 0, true, true);
    KeDerefObject(node);        /* the file holds its own reference now (or, if it failed, this frees the node) */
    if (partition == NULL) {
        FreeHeap(data);
        return NULL;
    }

    /* Not every partition holds a filesystem we know, so 'nothing mounted' is not an error here. */
    (void) KeMountFilesystemForDisk(partition);
    return partition;
}

/*
 * A synchronous read of whole sectors of the disk, for the scanner.
 */
indirect static pageable int KeReadDiskSectors(void* context, uint64_t lba, uint32_t count, void* buffer) {
    struct file* disk = context;
    uint32_t sector_size = disk->node->stat.st_blksize;
    uint64_t length = (uint64_t) count * sector_size;

    struct aio aio;
    KeCreateIO(&aio, disk, KeCreateKernelTransfer(buffer, length, lba * sector_size, TRANSFER_READ), NULL, NULL);

    int status = KeReadFile(&aio);
    if (status != 0) {
        /* Not queued, so nothing will signal it: do it ourselves so that waiting for it can clean it up. */
        aio.callback = NULL;
        aio.sub = NULL;
        KeSignalDoneIO(&aio, status);
        KeWaitIO(&aio, TIMEOUT_INFINITE);
        return status;
    }

    status = KeWaitIO(&aio, TIMEOUT_INFINITE);
    if (status == 0 && aio.transfer.length_remaining != 0) {
        status = EIO;       /* the disk ended before the sector did */
    }
    return status;
}

/*
 * Returns a null terminated array of partitions (to be freed by the caller, but not the partitions in it), or NULL
 * if the disk is to be used as a single piece. That is what a disk with no partition table is, and it's what is wanted for
 * the kinds of media that don't have them: a floppy disk (whose boot sector, with the same 0x55 0xAA at the end, looks
 * enough like an MBR to fool anything that doesn't check), and an optical disc (where a hybrid ISO image
 * does have a table in its first sector, but the filesystem is on the whole disc).
 */
export pageable struct file** KeGetPartitionsForDisk(struct file* disk, int disk_type) {
    if (disk_type == DISKUTIL_TYPE_FLOPPY || disk_type == DISKUTIL_TYPE_OPTICAL) {
        return NULL;
    }

    uint32_t sector_size = disk->node->stat.st_blksize;
    if (sector_size < 512 || sector_size > 4096 || (sector_size & (sector_size - 1)) != 0) {
        return NULL;
    }

    /* How many sectors there are (0, meaning not known, if the size doesn't fit what a disk can say about itself). */
    uint64_t total_sectors = 0;
    uint32_t size_bytes = disk->node->stat.st_size;
    if (size_bytes != 0 && size_bytes != 0xFFFFFFFFu) {
        total_sectors = size_bytes >> __builtin_ctz(sector_size);
    }

    struct part_info* found = AllocHeap(sizeof(struct part_info) * MAX_PARTITIONS_PER_DISK);
    if (found == NULL) {
        return NULL;
    }

    int count = 0;
    enum part_scheme scheme;
    int status = KeScanPartitionTable(KeReadDiskSectors, disk, sector_size, total_sectors,
                                      found, MAX_PARTITIONS_PER_DISK, &count, &scheme);
    if (status != 0 || scheme == PART_SCHEME_NONE) {
        if (status != 0) {
            KeLogPrintf("PART: couldn't read the partition table (error %d)\n", status);
        }
        FreeHeap(found);
        return NULL;
    }
    KeLogPrintf("PART: %s partition table, %d partition(s)\n", scheme == PART_SCHEME_GPT ? "GPT" : "MBR", count);

    struct file** partitions = AllocHeap(sizeof(struct file*) * (count + 1));
    if (partitions == NULL) {
        FreeHeap(found);
        return NULL;
    }
    memset(partitions, 0, sizeof(struct file*) * (count + 1));

    int created = 0;
    for (int i = 0; i < count; ++i) {
        const struct part_info* p = &found[i];
        struct file* partition = KeCreatePartition(
            disk, p->first_lba * sector_size, p->sectors * sector_size,
            i, sector_size, p->mbr_type, p->boot
        );
        if (partition != NULL) {
            partitions[created++] = partition;
        }
    }

    FreeHeap(found);
    return partitions;
}
