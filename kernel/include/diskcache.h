#pragma once

#include <common.h>

/*
 * Disk block cache.
 *
 * A small, generic cache of recently read disk blocks. It sits on the disk's own
 * vnode, in front of whatever driver implements it: KeDiskCacheAttach() replaces
 * the vnode's read and write operations with ones that look in the cache first and
 * otherwise hand the request on to the driver's original operations unchanged. So
 * it works for the floppy, IDE, optical or any other driver, and everything above
 * the disk (partitions, FAT, CDFS, raw access) benefits without knowing about it.
 *
 * KeCreateDiskPartitions() attaches every disk that goes through it (except RAM
 * disks, which are already memory), so drivers don't have to do anything.
 *
 * What is cached:
 *   - Reads into kernel buffers whose offset and length are multiples of the disk's
 *     block size (st_blksize, which must be a power of two from 512 to 4096).
 *     Anything else (user buffers, odd alignment) just passes through.
 *   - A read is a hit only if every block of it is cached. The cache never
 *     shortens a request that went to the driver, it just skips it.
 *   - Reads bigger than the cache is allowed to be are not cached at all (so one
 *     big sequential read doesn't wash out everything else).
 *
 * Writes are write-through: they always go to the disk. Blocks they touch are
 * dropped from the cache before the write is started and again when it completes,
 * and any read that started before a write cannot insert its (possibly stale)
 * data afterwards.
 *
 * How much is kept depends on the memory situation, using the physical memory
 * predicates:
 *   normal           up to 1/8 of the free memory, at most DISKCACHE_MAX_BYTES
 *   running low      at most DISKCACHE_RUNNING_LOW_BYTES
 *   low              at most DISKCACHE_LOW_BYTES (a couple of pages of the most
 *                    recently used data)
 *   out of memory    only DISKCACHE_GUARANTEED_BYTES
 * The cache never grows past this, and a memory reclaim callback (registered by
 * KeInitDiskCache) shrinks it to this when the system asks for memory back.
 *
 * Locking: one mutex protects all of the cache's state. It is never held across any
 * disk I/O, only across memory copies and heap allocation, and nothing it calls
 * calls back into the cache. All of it runs in thread context.
 *
 * Removable media: the cache has no way of knowing a disk was swapped. Whoever
 * notices (a driver, or the code that rescans a disk) must call
 * KeDiskCacheInvalidate(). KeCreateDiskPartitions() does so for a disk it is
 * handed again.
 *
 * There is no read-ahead and no write-back: this is deliberately basic.
 */

#define DISKCACHE_MAX_BYTES             (512 * 1024)
#define DISKCACHE_RUNNING_LOW_BYTES     (32 * 1024)
#define DISKCACHE_LOW_BYTES             (8 * 1024)      /* two pages */

/*
 * What the cache keeps whatever the memory situation (a block or two): a read of a page of a file needs the blocks that the
 * filesystem looks at to find it (a FAT sector, a directory entry) again for the next one, and without any, each
 * page that is read has to go to the disk for them all again. They are allocated as part of reading a page in
 * when it is the page that is being read (see AIO_FLAG_ON_CRITICAL_PAGING_PATH), and are not given back when memory is short.
 */
#define DISKCACHE_GUARANTEED_BYTES      (4 * 1024)

struct vnode;

struct disk_cache_stats {
    size_t bytes;           /* held right now */
    size_t blocks;          /* held right now */
    size_t budget;          /* what the memory situation allows right now */
    uint32_t hits;          /* requests satisfied without touching the disk */
    uint32_t misses;        /* cacheable reads that had to go to the disk */
    uint32_t inserted;      /* blocks added */
    uint32_t evicted;       /* blocks dropped to make room or on reclaim */
    int devices;            /* disks attached */
};

/* Sets up the cache and registers its reclaim callback. Call once, after the scheduler and heap are up. */
void KeInitDiskCache(void);

/*
 * Puts the cache in front of a disk vnode. Safe to call again for the same vnode (it
 * then just empties that disk's cache). Returns 0, or EINVAL for a vnode that
 * can't be cached (no read operation, block size not a power of two from 512 to
 * 4096), ENOMEM, or ENODEV if the cache hasn't been initialised.
 */
int KeDiskCacheAttach(struct vnode* disk);

/*
 * Takes the cache away from a disk vnode (restoring its operations) and frees its
 * blocks. For drivers that are removing a disk. Requests that are already in
 * flight finish normally.
 */
void KeDiskCacheDetach(struct vnode* disk);

/* Throws away everything cached for this disk, e.g. because the media changed. */
void KeDiskCacheInvalidate(struct vnode* disk);

/* Shrinks the cache to what the current memory situation allows. Returns the number of bytes freed. */
size_t KeDiskCacheTrim(void);

void KeGetDiskCacheStats(struct disk_cache_stats* out);
