/*
 * vfs/diskcache.c - Disk block cache
 *
 * See include/diskcache.h for what it does and the rules it follows.
 *
 * Structure: every cached block is one heap allocation (a small header followed by
 * the data), linked into a hash table (to find it from the disk and block number)
 * and into one global most-recently-used list (to pick what to throw away). Block
 * sizes can differ between disks, so the amount held is counted in bytes.
 *
 * Each attached disk has a struct dc_dev, which remembers the driver's original
 * read and write operations. The wrappers installed on the vnode find it from the
 * vnode. A request that has to go to the driver gets a struct dc_req, which hooks
 * the request's completion callback so that the cache can be filled (reads) or
 * emptied (writes) once the request is known to have finished. The completion
 * callback runs in KeWaitIO in the thread that waits for the request, so the
 * caller's buffer is still alive.
 */

#include <common.h>
#include <diskcache.h>
#include <errno.h>
#include <string.h>
#include <heap.h>
#include <log.h>
#include <aio.h>
#include <vnode.h>
#include <mutex.h>
#include <transfer.h>
#include <phys.h>
#include <reclaim.h>
#include <prof.h>

#define DC_BUCKETS      128
#define DC_MIN_SHIFT    9       /* 512 */
#define DC_MAX_SHIFT    12      /* 4096 */
#define DC_FREE_DIVISOR 8       /* in normal conditions, at most this fraction of the free memory */

struct dc_dev {
    struct dc_dev* next;
    struct vnode* node;
    int (*orig_read)(struct aio*);
    int (*orig_write)(struct aio*);
    unsigned shift;             /* log2 of the block size */
    uint32_t gen;               /* changes whenever a write may have made cached or in-flight data stale */
    int inflight;               /* requests (and wrapper calls) that still point at this */
    bool dead;                  /* detached: freed once nothing points at it */
};

struct dc_block {
    struct dc_block* hash_next;
    struct dc_block* lru_prev;  /* towards the most recently used */
    struct dc_block* lru_next;  /* towards the least recently used */
    struct dc_dev* dev;
    uint64_t blockno;
    uint8_t data[];
};

/* A request that went to the driver, remembered until it completes. */
struct dc_req {
    struct aio* aio;
    struct dc_dev* dev;
    void (*orig_callback)(void*);
    void* orig_ctxt;
    uint8_t* address;           /* start of the caller's buffer (reads) */
    uint64_t first;             /* first and last block touched */
    uint64_t last;
    uint32_t gen;               /* the device's generation when the request was made */
    bool write;
    bool cacheable;             /* a read that may be added to the cache once it is done */
};

static struct mutex lock;
static bool ready = false;

static struct dc_block* buckets[DC_BUCKETS];
static struct dc_block* lru_head;
static struct dc_block* lru_tail;
static struct dc_dev* devices;
static size_t cache_bytes;
static size_t cache_blocks;
static int num_devices;

static uint32_t stat_hits;
static uint32_t stat_misses;
static uint32_t stat_inserted;
static uint32_t stat_evicted;

/*
 * Everything below with 'Locked' in the name needs the mutex held.
 */

static inline size_t DcBlockSize(const struct dc_dev* dev) {
    return ((size_t) 1) << dev->shift;
}

static inline unsigned DcHash(const struct dc_dev* dev, uint64_t blockno) {
    uint32_t h = ((uint32_t) blockno) ^ ((uint32_t) (blockno >> 32)) ^ (((uint32_t) (size_t) dev) >> 4);
    h ^= h >> 7;
    return h & (DC_BUCKETS - 1);
}

/*
 * How many bytes the cache may hold right now.
 */
static size_t DcBudget(void) {
    if (KeIsOutOfMemory()) {
        return DISKCACHE_GUARANTEED_BYTES;      /* not none: see DISKCACHE_GUARANTEED_BYTES */
    }
    if (KeIsMemoryLow()) {
        return DISKCACHE_LOW_BYTES;
    }

    size_t budget = KeGetFreeMemory() / DC_FREE_DIVISOR;
    if (budget > DISKCACHE_MAX_BYTES) {
        budget = DISKCACHE_MAX_BYTES;
    }
    if (KeIsMemoryRunningLow() && budget > DISKCACHE_RUNNING_LOW_BYTES) {
        budget = DISKCACHE_RUNNING_LOW_BYTES;
    }
    if (budget < DISKCACHE_LOW_BYTES) {
        budget = DISKCACHE_LOW_BYTES;       /* always keeps a couple of pages, until memory is critical */
    }
    return budget;
}

static struct dc_block* DcFindLocked(const struct dc_dev* dev, uint64_t blockno) {
    for (struct dc_block* b = buckets[DcHash(dev, blockno)]; b != NULL; b = b->hash_next) {
        if (b->dev == dev && b->blockno == blockno) {
            return b;
        }
    }
    return NULL;
}

static void DcLruUnlinkLocked(struct dc_block* b) {
    if (b->lru_prev != NULL) b->lru_prev->lru_next = b->lru_next; else lru_head = b->lru_next;
    if (b->lru_next != NULL) b->lru_next->lru_prev = b->lru_prev; else lru_tail = b->lru_prev;
    b->lru_prev = b->lru_next = NULL;
}

static void DcLruPushHeadLocked(struct dc_block* b) {
    b->lru_prev = NULL;
    b->lru_next = lru_head;
    if (lru_head != NULL) lru_head->lru_prev = b;
    lru_head = b;
    if (lru_tail == NULL) lru_tail = b;
}

static void DcTouchLocked(struct dc_block* b) {
    if (lru_head != b) {
        DcLruUnlinkLocked(b);
        DcLruPushHeadLocked(b);
    }
}

/*
 * Takes a block out of the hash table and the LRU list and takes its size off the
 * total, but doesn't free it.
 */
static void DcUnlinkLocked(struct dc_block* b) {
    struct dc_block** link = &buckets[DcHash(b->dev, b->blockno)];
    while (*link != NULL && *link != b) {
        link = &(*link)->hash_next;
    }
    if (*link == b) {
        *link = b->hash_next;
    }
    DcLruUnlinkLocked(b);
    cache_bytes -= DcBlockSize(b->dev);
    cache_blocks--;
}

static void DcRemoveLocked(struct dc_block* b) {
    DcUnlinkLocked(b);
    FreeHeap(b);
    stat_evicted++;
}

/*
 * Drops the least recently used blocks until at most 'keep' bytes are held.
 */
static size_t DcTrimLocked(size_t keep) {
    size_t before = cache_bytes;
    while (cache_bytes > keep && lru_tail != NULL) {
        DcRemoveLocked(lru_tail);
    }
    return before - cache_bytes;
}

/*
 * Drops blocks first..last of a disk.
 */
static void DcInvalidateRangeLocked(struct dc_dev* dev, uint64_t first, uint64_t last) {
    dev->gen++;

    if (cache_blocks == 0) {
        return;
    }
    if (last - first < cache_blocks) {
        for (uint64_t n = first; ; ++n) {
            struct dc_block* b = DcFindLocked(dev, n);
            if (b != NULL) {
                DcRemoveLocked(b);
            }
            if (n == last) break;
        }
    } else {
        /* Cheaper to look at everything than at every block number. */
        struct dc_block* b = lru_head;
        while (b != NULL) {
            struct dc_block* next = b->lru_next;
            if (b->dev == dev && b->blockno >= first && b->blockno <= last) {
                DcRemoveLocked(b);
            }
            b = next;
        }
    }
}

static void DcInvalidateDeviceLocked(struct dc_dev* dev) {
    dev->gen++;
    struct dc_block* b = lru_head;
    while (b != NULL) {
        struct dc_block* next = b->lru_next;
        if (b->dev == dev) {
            DcRemoveLocked(b);
        }
        b = next;
    }
}

static struct dc_dev* DcFindDeviceLocked(const struct vnode* node) {
    for (struct dc_dev* d = devices; d != NULL; d = d->next) {
        if (d->node == node) {
            return d;
        }
    }
    return NULL;
}

/*
 * Finds the cache for a disk and makes sure it stays around until DcPutDev.
 */
static struct dc_dev* DcGetDev(struct vnode* node) {
    if (KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return NULL;
    }
    struct dc_dev* dev = DcFindDeviceLocked(node);
    if (dev != NULL) {
        dev->inflight++;
    }
    KeReleaseMutex(&lock);
    return dev;
}

static void DcPutDev(struct dc_dev* dev) {
    if (KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return;     /* can't happen with an infinite timeout, but the worst case is a small leak */
    }
    dev->inflight--;
    bool free_it = dev->dead && dev->inflight == 0;
    KeReleaseMutex(&lock);
    if (free_it) {
        FreeHeap(dev);
    }
}

/*
 * Tries to satisfy a read completely from the cache. On a miss, *gen is the
 * generation to remember for adding the data afterwards.
 */
static bool DcTryHit(struct dc_dev* dev, struct aio* aio, uint64_t first, uint64_t count, uint32_t* gen) {
    if (KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return false;
    }

    bool hit = !dev->dead;
    for (uint64_t i = 0; hit && i < count; ++i) {
        hit = DcFindLocked(dev, first + i) != NULL;
    }

    if (hit) {
        size_t bsize = DcBlockSize(dev);
        for (uint64_t i = 0; i < count; ++i) {
            struct dc_block* b = DcFindLocked(dev, first + i);
            if (KePerformTransfer(b->data, &aio->transfer, bsize) != 0) {
                /* Can't happen for a kernel buffer; if it somehow does, the driver can do the request. */
                hit = false;
                break;
            }
            DcTouchLocked(b);
        }
    }

    if (hit) {
        stat_hits++;
    } else {
        stat_misses++;
    }
    *gen = dev->gen;
    KeReleaseMutex(&lock);
    return hit;
}

/*
 * Adds blocks 'first'..'first + count - 1', whose data is at 'src', if nothing has
 * been written to the disk since 'gen' and the memory situation allows it.
 */
static void DcInsertRun(struct dc_dev* dev, uint32_t gen, uint64_t first, uint64_t count, const uint8_t* src) {
    if (KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return;
    }
    if (dev->dead || dev->gen != gen) {
        KeReleaseMutex(&lock);
        return;
    }

    size_t bsize = DcBlockSize(dev);
    size_t budget = DcBudget();
    if (budget < bsize || count * bsize > budget) {
        /*
         * No room at all, or a read so big that caching it would just push out
         * everything else. Still honour a smaller budget than we hold.
         */
        DcTrimLocked(budget);
        KeReleaseMutex(&lock);
        return;
    }

    for (uint64_t i = 0; i < count; ++i) {
        struct dc_block* b = DcFindLocked(dev, first + i);
        if (b != NULL) {
            DcTouchLocked(b);       /* already there (the data is the same, nothing was written) */
            continue;
        }

        /* Make room by dropping old blocks, and reuse the memory of one if it is the right size. */
        struct dc_block* nb = NULL;
        while (cache_bytes + bsize > budget && lru_tail != NULL) {
            struct dc_block* victim = lru_tail;
            if (nb == NULL && victim->dev->shift == dev->shift) {
                DcUnlinkLocked(victim);
                stat_evicted++;
                nb = victim;
            } else {
                DcRemoveLocked(victim);
            }
        }
        if (nb == NULL) {
            /*
             * The first of the cache is not for the heap to say no to, when memory is short: it is the part that is
             * guaranteed (and that DcBudget() and DcReclaim() leave alone), so it is allocated as the paging path does.
             */
            bool guaranteed = cache_bytes + bsize <= DISKCACHE_GUARANTEED_BYTES;
            if (guaranteed) {
                KeEnterMemoryBypass();
            }
            nb = AllocHeap(sizeof(struct dc_block) + bsize);
            if (guaranteed) {
                KeLeaveMemoryBypass();
            }
            if (nb == NULL) {
                break;
            }
        }

        nb->dev = dev;
        nb->blockno = first + i;
        memcpy(nb->data, src + (size_t) (i * bsize), bsize);

        unsigned h = DcHash(dev, nb->blockno);
        nb->hash_next = buckets[h];
        buckets[h] = nb;
        DcLruPushHeadLocked(nb);
        cache_bytes += bsize;
        cache_blocks++;
        stat_inserted++;
    }

    KeReleaseMutex(&lock);
}

/*
 * Called when a request that went to the driver has finished (from KeWaitIO, with the
 * aio's result set), in place of the original completion callback.
 */
indirect static void DcRequestDone(void* ctxt) {
    struct dc_req* rq = ctxt;
    struct aio* aio = rq->aio;
    struct dc_dev* dev = rq->dev;

    if (rq->write) {
        /* Whatever raced with the write may have read either version, so drop it all again. */
        if (KeAcquireMutex(&lock, TIMEOUT_INFINITE) == 0) {
            DcInvalidateRangeLocked(dev, rq->first, rq->last);
            KeReleaseMutex(&lock);
        }

    } else if (rq->cacheable && aio->result_code == 0) {
        /* Only the blocks the driver really transferred. */
        uint64_t total = (rq->last - rq->first + 1) << dev->shift;
        uint64_t done = total - aio->transfer.length_remaining;
        uint64_t blocks = done >> dev->shift;
        if (blocks != 0) {
            DcInsertRun(dev, rq->gen, rq->first, blocks, rq->address);
        }
    }

    void (*callback)(void*) = rq->orig_callback;
    void* callback_ctxt = rq->orig_ctxt;
    DcPutDev(dev);
    FreeHeap(rq);

    if (callback != NULL) {
        callback(callback_ctxt);
    }
}

/*
 * The read and write operations that are installed on an attached disk.
 */
static int DcAccess(struct aio* aio, bool write) {
    struct dc_dev* dev = DcGetDev(aio->node);
    if (dev == NULL) {
        return ENODEV;      /* raced with the disk being detached */
    }
    int (*orig)(struct aio*) = write ? dev->orig_write : dev->orig_read;
    if (orig == NULL) {
        DcPutDev(dev);
        return ENOTSUP;
    }

    struct transfer* tr = &aio->transfer;
    if (tr->length_remaining == 0) {
        DcPutDev(dev);
        return orig(aio);
    }

    uint64_t mask = (((uint64_t) 1) << dev->shift) - 1;
    uint64_t first = tr->offset >> dev->shift;
    uint64_t last = (tr->offset + tr->length_remaining - 1) >> dev->shift;
    if (last < first) {
        last = first;       /* the request wraps around the end of the address space: the driver will refuse it */
    }

    bool cacheable = !write
        && tr->type == TRANSFER_INTRA_KERNEL
        && tr->address != NULL
        && ((tr->offset | tr->length_remaining) & mask) == 0;

    uint32_t gen = 0;
    if (cacheable) {
        if (DcTryHit(dev, aio, first, last - first + 1, &gen)) {
            PROF(dc_hit, first, last - first + 1);
            KeSignalDoneIO(aio, 0);
            DcPutDev(dev);
            return 0;
        }
        PROF(dc_miss, first, last - first + 1);
    } else if (write) {
        /* Take the blocks out now, so nothing reads them while the write is under way. */
        if (KeAcquireMutex(&lock, TIMEOUT_INFINITE) == 0) {
            DcInvalidateRangeLocked(dev, first, last);
            gen = dev->gen;
            KeReleaseMutex(&lock);
        }
    }

    if (!cacheable && !write) {
        DcPutDev(dev);
        return orig(aio);
    }

    struct dc_req* rq = AllocHeap(sizeof(struct dc_req));
    if (rq == NULL) {
        /*
         * Not being able to follow the request must not stop it. A write has
         * already emptied its blocks, and for a read nothing will be added.
         */
        DcPutDev(dev);
        return orig(aio);
    }

    *rq = (struct dc_req) {
        .aio = aio,
        .dev = dev,
        .orig_callback = aio->callback,
        .orig_ctxt = aio->callback_ctxt,
        .address = tr->address,
        .first = first,
        .last = last,
        .gen = gen,
        .write = write,
        .cacheable = cacheable,
    };
    aio->callback = DcRequestDone;
    aio->callback_ctxt = rq;

    int res = orig(aio);
    if (res != 0) {
        /* The driver didn't take it, so it will never be completed. Put things back as they were. */
        aio->callback = rq->orig_callback;
        aio->callback_ctxt = rq->orig_ctxt;
        DcPutDev(dev);
        FreeHeap(rq);
    }

    /* On success, the aio belongs to the driver and the waiter, and may be gone already. */
    return res;
}

indirect static int DcRead(struct aio* aio) {
    return DcAccess(aio, false);
}

indirect static int DcWrite(struct aio* aio) {
    return DcAccess(aio, true);
}

export int KeDiskCacheAttach(struct vnode* disk) {
    if (!ready) {
        return ENODEV;
    }
    if (disk == NULL || disk->ops.read == NULL) {
        return EINVAL;
    }

    long blksize = (long) disk->stat.st_blksize;
    unsigned shift = 0;
    while (shift <= DC_MAX_SHIFT && (1L << shift) < blksize) {
        shift++;
    }
    if (shift < DC_MIN_SHIFT || shift > DC_MAX_SHIFT || (1L << shift) != blksize) {
        return EINVAL;
    }

    struct dc_dev* dev = AllocHeap(sizeof(struct dc_dev));
    if (dev == NULL) {
        return ENOMEM;
    }
    *dev = (struct dc_dev) { .node = disk, .shift = shift };

    if (KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        FreeHeap(dev);
        return EBUSY;
    }
    struct dc_dev* existing = DcFindDeviceLocked(disk);
    if (existing != NULL) {
        DcInvalidateDeviceLocked(existing);
        KeReleaseMutex(&lock);
        FreeHeap(dev);
        return 0;
    }

    /*
     * Published before the operations are replaced, so a wrapper can always find
     * its device. Replacing the two pointers needs no more locking than that:
     * a request sees either the old operation or the new one.
     */
    dev->orig_read = disk->ops.read;
    dev->orig_write = disk->ops.write;
    dev->next = devices;
    devices = dev;
    num_devices++;
    disk->ops.read = DcRead;
    if (dev->orig_write != NULL) {
        disk->ops.write = DcWrite;
    }
    KeReleaseMutex(&lock);
    return 0;
}

export void KeDiskCacheDetach(struct vnode* disk) {
    if (!ready || disk == NULL || KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return;
    }

    struct dc_dev** link = &devices;
    while (*link != NULL && (*link)->node != disk) {
        link = &(*link)->next;
    }
    struct dc_dev* dev = *link;
    if (dev == NULL) {
        KeReleaseMutex(&lock);
        return;
    }

    *link = dev->next;
    num_devices--;
    DcInvalidateDeviceLocked(dev);
    disk->ops.read = dev->orig_read;
    disk->ops.write = dev->orig_write;
    dev->dead = true;
    bool free_it = dev->inflight == 0;
    KeReleaseMutex(&lock);

    if (free_it) {
        FreeHeap(dev);
    }
}

export void KeDiskCacheInvalidate(struct vnode* disk) {
    if (!ready || disk == NULL || KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return;
    }
    struct dc_dev* dev = DcFindDeviceLocked(disk);
    if (dev != NULL) {
        DcInvalidateDeviceLocked(dev);
    }
    KeReleaseMutex(&lock);
}

export size_t KeDiskCacheTrim(void) {
    if (!ready || KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return 0;
    }
    size_t freed = DcTrimLocked(DcBudget());
    KeReleaseMutex(&lock);
    return freed;
}

export void KeGetDiskCacheStats(struct disk_cache_stats* out) {
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!ready || KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return;
    }
    out->bytes = cache_bytes;
    out->blocks = cache_blocks;
    out->budget = DcBudget();
    out->hits = stat_hits;
    out->misses = stat_misses;
    out->inserted = stat_inserted;
    out->evicted = stat_evicted;
    out->devices = num_devices;
    KeReleaseMutex(&lock);
}

/*
 * Memory reclaim handler. The reclaim code doesn't say how bad things are, so look at
 * the same predicates the cache uses to limit itself: when memory is critical it all
 * goes, when it is low a couple of pages of the most recent blocks stay, and when it
 * is merely running low it shrinks to its (smaller) running low size. If it is called
 * while there is no shortage at all, it gives back half, as the caller wants
 * something back.
 */
indirect static void DcReclaim(void) {
    if (KeAcquireMutex(&lock, TIMEOUT_INFINITE) != 0) {
        return;
    }
    size_t keep;
    if (KeIsOutOfMemory()) {
        keep = DISKCACHE_GUARANTEED_BYTES;
    } else if (KeIsMemoryLow()) {
        keep = DISKCACHE_LOW_BYTES;
    } else if (KeIsMemoryRunningLow()) {
        keep = DISKCACHE_RUNNING_LOW_BYTES;
    } else {
        keep = cache_bytes / 2;
    }
    DcTrimLocked(keep);
    KeReleaseMutex(&lock);
}

pageable void KeInitDiskCache(void) {
    if (ready) {
        return;
    }
    KeInitStaticMutex(&lock);
    ready = true;

    int res = KeRegisterReclaimCallback(DcReclaim);
    if (res != 0) {
        /* The cache still limits itself as it grows, it just can't be asked to shrink. */
        KeLogPrintf("DISKCACHE: couldn't register the reclaim handler (error %d)\n", res);
    }
}
