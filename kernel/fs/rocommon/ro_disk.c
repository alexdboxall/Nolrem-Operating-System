/*
* ro_disk.c - synchronous reads from the disk under a read only filesystem
*
* The disk driver only transfers whole blocks, at offsets that are multiples of the block
* size. The filesystems want to read arbitrary stretches (a directory record, the middle of a
* file), so this is where that is sorted out: the whole blocks in the middle of a request go
* straight to where they're wanted, and anything at the ends goes through a one block buffer.
*/

#include <common.h>
#include <errno.h>
#include <string.h>
#include <heap.h>
#include <aio.h>
#include <vfs.h>
#include <stdbit.h>
#include <fs/rocommon/ro_common.h>

/*
* Tears down an aio that was created with KeCreateIO but that the disk didn't accept (so it will never be signalled).
* Signalling it ourselves lets KeWaitIO let go of the file and destroy the mutex. (As in the FAT driver.)
*/
static void RoIoAbort(struct aio* aio, int status) {
    aio->callback = NULL;
    aio->sub = NULL;
    KeSignalDoneIO(aio, status);
    KeWaitIO(aio, TIMEOUT_INFINITE);
}

/* A synchronous read. 'io' is updated with how much was done. */
static int RoDiskTransfer(struct file* disk, struct transfer* io) {
    struct aio aio;
    KeCreateIO(&aio, disk, *io, NULL, NULL);

    int status = KeReadFile(&aio);
    if (status != 0) {
        RoIoAbort(&aio, status);
        return status;
    }

    status = KeWaitIO(&aio, TIMEOUT_INFINITE);
    if (status == 0) {
        *io = aio.transfer;
    }
    return status;
}

pageable int RoVolInit(struct ro_vol* vol, struct file* disk, const struct ro_fs_ops* ops, void* fs) {
    uint32_t block = disk->node->stat.st_blksize;
    if (block < 512 || block > RO_MAX_DEV_BLOCK || (block & (block - 1)) != 0) {
        return ENOTSUP;
    }

    memset(vol, 0, sizeof(*vol));
    vol->disk = disk;
    vol->dev = disk->node->stat.st_dev;
    vol->disk_bytes = disk->node->stat.st_size;
    vol->dev_block = block;
    vol->dev_block_mask = block - 1;

    /* Big enough to hold two blocks (a record that crosses from one to the next), and to hold at least a CD sector. */
    vol->window = 2 * MAX(block, 2048u);

    vol->ops = ops;
    vol->fs = fs;
    vol->msgbox = NULL;
    return 0;
}

int RoDiskReadToTransfer(struct ro_vol* vol, uint64_t disk_byte, uint64_t count, struct transfer* io) {
    uint8_t* bounce = NULL;
    int status = 0;

    while (count != 0) {
        uint32_t within = (uint32_t) disk_byte & vol->dev_block_mask;

        if (within == 0 && count >= vol->dev_block) {
            /*
            * Aligned, so transfer as many whole blocks as we can directly. The disk transfer is a copy of
            * ours with the offset replaced by the disk's, and ours is moved on by however much was done.
            */
            uint64_t length = count & ~(uint64_t) vol->dev_block_mask;

            struct transfer disk_io = *io;
            disk_io.offset = disk_byte;
            disk_io.length_remaining = length;

            status = RoDiskTransfer(vol->disk, &disk_io);
            if (status != 0) {
                break;
            }

            uint64_t done = length - disk_io.length_remaining;
            if (done == 0) {
                status = EIO;       /* no progress would mean looping forever */
                break;
            }

            io->offset += done;
            io->length_remaining -= done;
            io->address = ((uint8_t*) io->address) + done;

            disk_byte += done;
            count -= done;

        } else {
            /* Part of a block: read the whole thing and copy out what we want. */
            if (bounce == NULL) {
                bounce = AllocHeap(vol->dev_block);
                if (bounce == NULL) {
                    status = ENOMEM;
                    break;
                }
            }

            struct transfer block_io = KeCreateKernelTransfer(bounce, vol->dev_block, disk_byte - within, TRANSFER_READ);
            status = RoDiskTransfer(vol->disk, &block_io);
            if (status == 0 && block_io.length_remaining != 0) {
                status = EIO;       /* a short read means something is wrong with the disk */
            }
            if (status != 0) {
                break;
            }

            uint64_t chunk = MIN((uint64_t) (vol->dev_block - within), count);
            status = KePerformTransfer(bounce + within, io, chunk);
            if (status != 0) {
                break;
            }

            disk_byte += chunk;
            count -= chunk;
        }
    }

    if (bounce != NULL) {
        FreeHeap(bounce);
    }
    return status;
}

int RoDiskReadBytes(struct ro_vol* vol, uint64_t disk_byte, void* buffer, size_t length) {
    struct transfer io = KeCreateKernelTransfer(buffer, length, 0, TRANSFER_READ);

    int status = RoDiskReadToTransfer(vol, disk_byte, length, &io);
    if (status == 0 && io.length_remaining != 0) {
        status = EIO;
    }
    return status;
}
