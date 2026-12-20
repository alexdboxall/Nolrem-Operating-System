#include <common.h>
#include <spinlock.h>
#include <arch.h>
#include <allocvirt.h>
#include <heap.h>
#include <vmm.h>
#include <errno.h>
#include <panic.h>
#include <csprng.h>

/* 
 * FreeVirtEx USES THE HEAP! (TO ALLOCATE!)
 * YOU CAN'T CALL FreeVirtEx IN THE 'REAL' VMM (THE ONE RESPONSIBLE FOR DOING
 * PAGE FAULT HANDLING!) IF YOU'RE ON THE 'FAULT PATH'!
 * 
 * Note that if you're in the 'file backed page fault' path, you're not on the
 * critical path - it's the AllocVmmHeap chain (anon pages) that can't use this.
 */
struct virt_range {
    size_t start_addr;
    size_t pages;
    struct virt_range* next;
};
 
export pageable int KeInitVirtArena(struct virt_arena* va, size_t start, size_t bytes) {
    va->free_list_head = KeAllocVmmHeap(sizeof(struct virt_range));
    if (va->free_list_head == NULL) {
        return ENOMEM;
    }
    va->free_list_head->start_addr = start;
    va->free_list_head->pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    va->free_list_head->next = NULL;
    InitSpinlock(&va->lock);
    return 0;
}

/*
 * `may_free_node` says whether we may give an arena node back to the VMM heap
 * (FreeVmmHeap, which takes vmm_heap_lock). The VMM heap's own grow callback has
 * to say no: it runs with vmm_heap_lock already held (it is called from inside
 * AllocVmmHeap), so freeing a node there would take that lock a second time.
 *
 * Without freeing, a range that is used up exactly is left in the list as an
 * empty one (zero pages, starting just past what was handed out). That is a
 * valid list entry: nothing can be allocated from it, and when the range that
 * was handed out is freed again, FreeVirtEx merges it straight back into it.
 *
 * `rand` (ASLR) puts the allocation at a random page in the largest free range, rather than at the start of the
 * first one that fits. That can leave a free piece on both sides of it, so it can need a new node as well as free
 * one, and so it is for callers that are allowed to use the VMM heap: it is ignored (the first fit is used) if
 * `may_free_node` is false. It is also ignored if no node can be had for the split, which only costs the
 * randomness of that one allocation, not the allocation.
 */
static size_t KeAllocVirtExImpl(struct virt_arena* va, size_t bytes, bool may_free_node, bool rand) {
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    bool randomise = rand && may_free_node && pages != 0;

    /*
     * The node for the piece left over after the allocation, if it is in the middle of a range. Like
     * KeFreeVirtEx, it has to be got before the arena lock is taken: if the VMM heap is full, growing it allocates
     * from this arena, and we would be waiting on ourselves.
     *
     * The random number is got out here too, so that the arena lock never waits on the RNG's. It is turned into a
     * position below, once the size of the range is known.
     */
    struct virt_range* spare = NULL;
    uint32_t random = 0;
    if (randomise) {
        spare = KeAllocVmmHeap(sizeof(struct virt_range));
        random = (uint32_t) KeNextCsprng();
    }

    AcquireSpinlock(&va->lock);

    struct virt_range* prev = NULL;
    struct virt_range* curr = va->free_list_head;

    if (randomise) {
        /* The largest range (the first of them, if there are several) that has room. */
        struct virt_range* best = NULL;
        struct virt_range* best_prev = NULL;
        while (curr) {
            if (curr->pages >= pages && (best == NULL || curr->pages > best->pages)) {
                best = curr;
                best_prev = prev;
            }
            prev = curr;
            curr = curr->next;
        }
        prev = best_prev;
        curr = best;
    } else {
        while (curr && curr->pages < pages) {
            prev = curr;
            curr = curr->next;
        }
    }

    if (curr == NULL) {
        ReleaseSpinlock(&va->lock);
        if (spare != NULL) KeFreeVmmHeap(spare);
        return 0; // no range large enough
    }

    /*
     * The page, counting from the start of the range, to put the allocation at. There are this many places in it
     * where it fits (at most 2^20 in a 32 bit address space: a 32 bit random number is plenty, and the multiply
     * and shift needs no 64 bit division). Without a node to split with, the start is the only choice that
     * doesn't need one.
     */
    size_t offset = 0;
    if (randomise && spare != NULL) {
        size_t places = curr->pages - pages + 1;
        offset = (size_t) (((uint64_t) random * places) >> 32);
    }

    size_t retv = curr->start_addr + offset * PAGE_SIZE;
    size_t after = curr->pages - offset - pages;        /* pages free after the allocation */
    struct virt_range* to_free = NULL;

    if (offset == 0 && after == 0 && may_free_node) {
        /* All of it. */
        if (prev) {
            prev->next = curr->next;
        } else {
            va->free_list_head = curr->next;
        }
        to_free = curr;

    } else if (offset == 0) {
        /* The start of it. */
        curr->start_addr += pages * PAGE_SIZE;
        curr->pages -= pages;

    } else if (after == 0) {
        /* The end of it. */
        curr->pages = offset;

    } else {
        /* The middle: the free range is split in two. (Only when offset != 0, so `spare` was needed and got.) */
        spare->start_addr = retv + pages * PAGE_SIZE;
        spare->pages = after;
        spare->next = curr->next;
        curr->pages = offset;
        curr->next = spare;
        spare = NULL;
    }

    ReleaseSpinlock(&va->lock);
    if (to_free != NULL) KeFreeVmmHeap(to_free);
    if (spare != NULL) KeFreeVmmHeap(spare);
    return retv;
}

export size_t KeAllocVirtEx(struct virt_arena* va, size_t bytes) {
    return KeAllocVirtExImpl(va, bytes, true, false);
}

/* At a random page in the largest free range (ASLR). Uses the VMM heap like KeAllocVirtEx and KeFreeVirtEx. */
export size_t KeAllocVirtExRandom(struct virt_arena* va, size_t bytes) {
    return KeAllocVirtExImpl(va, bytes, true, true);
}

/* For the VMM heap's grow callback only: never touches the VMM heap, see above. */
export size_t KeAllocVirtExNoHeap(struct virt_arena* va, size_t bytes) {
    return KeAllocVirtExImpl(va, bytes, false, false);
}

/*
 * Used for dynamic libraries - where a process will attempt to acquire the same range that an existing DLL is already
 * loaded at so it doesn't need to rebase a new copy
 *
 * Takes exactly [start, start + bytes) (rounded up to whole pages) out of the arena. Returns 0 on success, EALREADY if
 * any of it is already taken (nothing is taken in that case), EINVAL for an unaligned or empty or wrapping range, or
 * ENOMEM if the arena needed to be split and there was no memory to do it.
 *
 * Like KeFreeVirtEx, this uses the VMM heap, so it must not be used on the page fault path.
 */
export int KeAllocParticularVirtRange(struct virt_arena* va, size_t start, size_t bytes) {
    if (bytes == 0 || (start & (PAGE_SIZE - 1)) != 0) {
        return EINVAL;
    }
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages > ((size_t) 0 - start) / PAGE_SIZE) {
        return EINVAL;      /* would wrap around the end of the address space */
    }
    size_t end = start + pages * PAGE_SIZE;

    /* In case taking the middle of a free range leaves two pieces. As with
     * KeFreeVirtEx, this can't be allocated while holding the arena lock. */
    struct virt_range* spare = KeAllocVmmHeap(sizeof(struct virt_range));
    if (spare == NULL) {
        return ENOMEM;
    }

    AcquireSpinlock(&va->lock);

    /* The list is sorted by address and does not overlap, so the only range that can contain
     * `start` is the last one that begins at or before it. */
    struct virt_range* prev = NULL;
    struct virt_range* curr = va->free_list_head;
    while (curr && curr->start_addr + curr->pages * PAGE_SIZE <= start) {
        prev = curr;
        curr = curr->next;
    }

    if (curr == NULL || curr->start_addr > start || curr->start_addr + curr->pages * PAGE_SIZE < end) {
        ReleaseSpinlock(&va->lock);
        KeFreeVmmHeap(spare);
        return EALREADY;
    }

    size_t curr_end = curr->start_addr + curr->pages * PAGE_SIZE;
    bool free_curr = false;

    if (curr->start_addr == start && curr_end == end) {
        /* Exactly the whole range. */
        if (prev) {
            prev->next = curr->next;
        } else {
            va->free_list_head = curr->next;
        }
        free_curr = true;

    } else if (curr->start_addr == start) {
        /* The start of it. */
        curr->start_addr = end;
        curr->pages = (curr_end - end) / PAGE_SIZE;

    } else if (curr_end == end) {
        /* The end of it. */
        curr->pages = (start - curr->start_addr) / PAGE_SIZE;

    } else {
        /* The middle: the free range is split in two. */
        spare->start_addr = end;
        spare->pages = (curr_end - end) / PAGE_SIZE;
        spare->next = curr->next;
        curr->pages = (start - curr->start_addr) / PAGE_SIZE;
        curr->next = spare;
        spare = NULL;
    }

    ReleaseSpinlock(&va->lock);
    if (free_curr) {
        KeFreeVmmHeap(curr);
    }
    if (spare != NULL) {
        KeFreeVmmHeap(spare);
    }
    return 0;
}

export void KeFreeVirtEx(struct virt_arena* va, size_t start_addr, size_t bytes) {
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    size_t end_addr = start_addr + pages * PAGE_SIZE;

    /*
     * A node for the range, in case it can't be merged into a neighbour. This has to be got before taking the
     * arena lock, not while holding it: if the VMM heap is full, growing it allocates from this arena
     * (VmmSpecialHeapGetMemory), which takes the arena lock, and we would be waiting on ourselves.
     */
    struct virt_range* spare = KeAllocVmmHeap(sizeof(struct virt_range));

    AcquireSpinlock(&va->lock);

    struct virt_range* prev = NULL;
    struct virt_range* curr = va->free_list_head;
    while (curr && curr->start_addr < start_addr) {
        prev = curr;
        curr = curr->next;
    }

    int merged_left = (prev && prev->start_addr + prev->pages * PAGE_SIZE == start_addr);
    int merged_right = (curr && end_addr == curr->start_addr);

    if (merged_left && merged_right) {
        prev->pages += pages + curr->pages;
        prev->next = curr->next;
        ReleaseSpinlock(&va->lock);
        KeFreeVmmHeap(curr);
        if (spare != NULL) KeFreeVmmHeap(spare);
        return;
    }

    if (merged_left) {
        prev->pages += pages;
        ReleaseSpinlock(&va->lock);
        if (spare != NULL) KeFreeVmmHeap(spare);
        return;
    }

    if (merged_right) {
        curr->start_addr = start_addr;
        curr->pages += pages;
        ReleaseSpinlock(&va->lock);
        if (spare != NULL) KeFreeVmmHeap(spare);
        return;
    }

    /* This is only the case if AllocVmmHeap returns NULL, i.e. the system is
     * out of memory.
     */
    if (spare == NULL) {
        /* Nowhere to record the range, so it is lost. That wastes address space but nothing else. */
        ReleaseSpinlock(&va->lock);
        return;
    }
    spare->start_addr = start_addr;
    spare->pages = pages;
    spare->next = curr;
    if (prev) {
        prev->next = spare;
    } else {
        va->free_list_head = spare;
    }
    ReleaseSpinlock(&va->lock);
}
