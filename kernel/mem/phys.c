#include <phys.h>
#include <bootloader.h>
#include <common.h>
#include <log.h>
#include <string.h>
#include <errno.h>
#include <vmm.h>
#include <scheduler.h>
#include <arch.h>
#include <assert.h>
#include <panic.h>
#include <thread.h>
#include <cpu.h>

/*
 * How much of the free pool each kind of allocation is allowed to take. An allocation is refused (or has to make room
 * first) if it would leave fewer frames than its floor, so the frames between two floors are kept for the kind of
 * allocation that is allowed below the higher one.
 *
 *   free frames
 *     above LOW_MEM_THRESHOLD        anyone
 *     LOW_MEM_THRESHOLD .. CRITICAL  the 'bypass' class: what has to work for memory to be given back (the page fault
 *                                    handler, the page tables and its own heap, and all of the I/O that is reading a
 *                                    page in, in whatever thread it is done). It is a clean, file backed page that is
 *                                    being brought in, so every frame that it takes is one that can be discarded again.
 *     CRITICAL .. ABSOLUTE_RESERVE   the 'emergency' class: the hard error, which has to be able to tell the user
 *     ABSOLUTE_RESERVE and below     nobody (but a panic, which has given up on everything else)
 *
 * Everything else (a kernel stack growing, a heap, a page of .bss) is 'normal', and when it is at the floor it first
 * tries to discard something, and if that gets it a frame it goes on, and otherwise it is refused.
 */
#define LOW_MEM_THRESHOLD       15
#define CRITICAL_THRESHOLD      5
#define ABSOLUTE_RESERVE        2

/* At or below this many free frames, caches start to be given back (it doesn't stop anything). */
#define RUNNING_LOW_THRESHOLD   32

/*
 * An allocation that has to discard to get its frame discards this many, so that the next one has a frame to take
 * without a discard of its own (and not the walk of the frame table that goes with one).
 */
#define ALLOC_RECLAIM_BATCH     3

enum {
    KE_MEM_NORMAL = 0,
    KE_MEM_BYPASS = 1,
    KE_MEM_EMERGENCY = 2,
};

static struct phys_page* sys_pp_table;
static _Atomic size_t sys_total_pp;
static _Atomic size_t sys_free_pp;

/*
 * How many pages KeDiscardPage() could discard right now: the same test as
 * KeFindDiscardPage() applies, i.e. file backed, in use by something, not wired, not dirty.
 * Each page remembers whether it is counted (discardable_counted), so the count only ever
 * moves when a page's answer changes.
 */
static _Atomic size_t sys_discardable_pp;

/*
 * How many entries sys_pp_table has (every frame below this address * PAGE_SIZE has one). KeReinitPhys() makes it
 * bigger, and does that last, once the new entries are ready, so everything else can read it without a lock.
 */
static _Atomic size_t sys_pp_count;

/*
 * Where to start looking for a free frame: there are none (that are there to be had) below this, or, if it has gone
 * wrong, not many. Frames are given out lowest first, so without this every allocation has to walk past all the frames
 * that were given out before it, which gets slow as memory fills up. Allocating moves it up, to just past the frame that
 * it took, and freeing a frame moves it down to that frame if it is lower. It is only a hint, and is allowed to
 * be too high (that happens if a frame is freed as an allocation passes it, and costs nothing but that the
 * frame isn't found until the search has to start again from the beginning, which it does before it gives up).
 */
static _Atomic size_t sys_alloc_hint;

/* How many entries it will have when everything that can be is in: the end of the highest usable RAM. */
static size_t sys_pp_wanted;

/* The end of the part of the table that is mapped (page aligned): the table goes on from here, if it grows. */
static size_t sys_pp_mapped_end;

/*
 * Memory that is never given out, as physical addresses: the kernel, from 0x10000 to here, and the first part of the
 * frame table (made by KeInitPhys(), which is mapped to the same addresses plus ARCH_KRNL_MAPPING_BASE).
 */
static size_t sys_kernel_end_phys;
static size_t sys_table_start_phys;
static size_t sys_table_end_phys;

/* All the RAM the firmware gave, whether or not it can be used (so, in 64 bits). */
static uint64_t sys_installed_bytes;

/*
 * A copy of the bootloader's table of RAM. The original is in memory that is given back to the pool at the end of
 * KeInitPhys(), but the second stage needs it, and so does the test that checks the frame table.
 */
#define SYS_RAM_MAP_MAX     64
static struct boot_memory_entry sys_ram_map[SYS_RAM_MAP_MAX];
static size_t sys_ram_map_count;

struct phys_page* KeGetPhysPageFromIndex(size_t index) {
    return sys_pp_table + index;
}

struct phys_page* KeGetPhysPage(size_t addr) {
    return KeGetPhysPageFromIndex(addr / PAGE_SIZE);
}

static size_t KeGetPhysIndex(struct phys_page* pp) {
    return (size_t) (pp - sys_pp_table);
}

size_t KeGetPhysAddr(struct phys_page* pp) {
    return KeGetPhysIndex(pp) * PAGE_SIZE;
}

struct phys_page* KeGetFirstPhysPage(void) {
    return KeGetPhysPageFromIndex(0);
}

struct phys_page* KeGetNextPhysPage(struct phys_page* pp) {
    struct phys_page* last_valid = KeGetPhysPageFromIndex(atomic_load(&sys_pp_count) - 1);
    if (pp == last_valid) {
        return NULL;
    } else {
        return pp + 1;
    }
}

export size_t KeGetTotalMemory(void) {
    return sys_total_pp * PAGE_SIZE;
}

export size_t KeGetFreeMemory(void) {
    return sys_free_pp * PAGE_SIZE;
}

export uint64_t KeGetInstalledMemory(void) {
    return sys_installed_bytes;
}

/* The one definition of 'KeDiscardPage() could take this page'. KeFindDiscardPage() (vmm.c) uses it too, apart from
 * the second-chance bit, which only decides the order pages go in, not whether they can. Caller holds pp->lock. */
bool KeIsPageDiscardable(const struct phys_page* pp) {
    return pp->wired == 0
        && !pp->dirty
        && pp->origin != NULL && pp->origin->is_file
        && (pp->vp != NULL || pp->chain != NULL);
}

void KeUpdateDiscardableCount(struct phys_page* pp) {
    bool now = KeIsPageDiscardable(pp);
    if (now == pp->discardable_counted) {
        return;
    }
    pp->discardable_counted = now;
    if (now) {
        ++sys_discardable_pp;
    } else {
        --sys_discardable_pp;
    }
}

/*
 * Free memory plus every page that KeDiscardPage() could free. Not exact: the dirty flag in a
 * phys_page is only brought up to date by the VMM looking at the page (a write is noted in the
 * mapping, see 'track_dirty'), so a file page that was written to since then still counts here, though
 * the discarder will find it dirty and leave it. Nothing else can make it too low.
 */
export size_t KeGetFreeMemoryIfDiscarded(void) {
    return (sys_free_pp + sys_discardable_pp) * PAGE_SIZE;
}

export bool KeIsMemoryRunningLow(void) {
    return sys_free_pp <= RUNNING_LOW_THRESHOLD;
}

export bool KeIsMemoryLow(void) {
    return sys_free_pp <= LOW_MEM_THRESHOLD;
}

/*
 * Whether a normal allocation could not be given a frame, even after the discarding that it would do: the free frames
 * and the ones that could be discarded together are under the floor. (At the floor with something to discard is
 * low, not out.) Anything that is allowed to use the bypass class is not out of memory until much later.
 */
export bool KeIsOutOfMemory(void) {
    return sys_free_pp + sys_discardable_pp < LOW_MEM_THRESHOLD;
}

/*
 * A frame is free when its count is 0, and the count only ever goes 0 -> 1 here, by compare-exchange, so two
 * CPUs can't both get the same frame. The VMM's fields in the phys_page (origin, vp, chain, lru, wired, dirty)
 * are not touched: they have to be back to their initial values before the last reference is dropped (see
 * KeDerefPhys), and are the new owner's to use from the moment it has the frame.
 */
static void KeLowerAllocHint(size_t frame) {
    size_t hint = atomic_load(&sys_alloc_hint);
    while (frame < hint && !atomic_compare_exchange_weak(&sys_alloc_hint, &hint, frame)) {
        ;
    }
}

/* Moves the hint up to 'frame', but only if it is still where the search that got here started. */
static void KeRaiseAllocHint(size_t from_hint, size_t frame) {
    size_t expected = from_hint;
    atomic_compare_exchange_strong(&sys_alloc_hint, &expected, frame);
}

/*
 * To be called with the count of frames just taken from the free pool: the part that the allocators have in common.
 *
 * Asks for memory back when the count goes under the floor. Allocations in the bypass class go on taking frames from
 * under it, so this is not asked each time (that would fill the message queue, and there is nothing more for anyone to do
 * for the second frame than for the first): only when the count crosses the floor, and now and then after that.
 */
static _Atomic uint32_t low_memory_messages_skipped;

static void KeNoteFramesTaken(size_t n) {
    size_t free_before = atomic_fetch_sub(&sys_free_pp, n);
    size_t free_after = free_before >= n ? free_before - n : 0;
    if (free_after >= LOW_MEM_THRESHOLD) {
        return;
    }
    bool crossed = free_before >= LOW_MEM_THRESHOLD || free_before < n;
    if (!crossed && (atomic_fetch_add(&low_memory_messages_skipped, 1) & 15) != 15) {
        return;
    }
    KeLogPrintf("Sending low memory...\n");
    KePostMessageIrq((struct msg) {
        .type = SYSMSG_LOWMEMORY
    });
}

/* Takes the frame if it is free (that is, it is RAM, and nobody has it). True if it's now ours, with a reference. */
static bool KeTryAcquirePhys(struct phys_page* pp) {
    if (!pp->exists || atomic_load(&pp->refs) != 0) {
        return false;
    }
    uint16_t expected = 0;
    return atomic_compare_exchange_strong(&pp->refs, &expected, 1);     /* if not, someone else just got it */
}

/* The lowest free frame at or after 'first' and before 'end' (taking it), or 0. */
static size_t KeTryAcquirePhysBetween(size_t first, size_t end) {
    for (size_t i = first; i < end; ++i) {
        if (KeTryAcquirePhys(KeGetPhysPageFromIndex(i))) {
            KeNoteFramesTaken(1);
            return i;
        }
    }
    return SIZE_MAX;
}

/*
 * The lowest free frame at or above first_frame. The search starts from the hint, if that is further on (nothing is free
 * before it), and goes over the part that it skipped if nothing was found, to be sure.
 */
static size_t KeAllocPhysFrom(size_t first_frame) {
    /* If none are free, there is nothing to find, and no need to walk all of memory to find that out. */
    if (atomic_load(&sys_free_pp) == 0) {
        return 0;
    }

    size_t count = atomic_load(&sys_pp_count);
    size_t hint = atomic_load(&sys_alloc_hint);
    size_t start = MAX(first_frame, hint);

    size_t frame = KeTryAcquirePhysBetween(start, count);
    if (frame == SIZE_MAX && start > first_frame) {
        frame = KeTryAcquirePhysBetween(first_frame, MIN(start, count));
    }
    if (frame == SIZE_MAX) {
        return 0;
    }
    if (frame >= hint) {
        if (first_frame <= hint) {
            KeRaiseAllocHint(hint, frame + 1);
        }
    } else {
        KeLowerAllocHint(frame);        /* the hint was too high */
    }
    return KeGetPhysAddr(KeGetPhysPageFromIndex(frame));
}

/*
 * Who is asking, for the floor. The class of the allocation is the higher of what the caller says and what its thread
 * is currently doing (see KeEnterMemoryBypass()): a thread that is serving a page being read in is all bypass, whatever
 * it asks for, as what it asks for (a heap block for the request, a page of its own stack) is part of reading the page.
 */
static int KeThreadMemoryClass(void) {
    struct thread* thr = KeGetCurrentThread();
    if (thr == NULL) {
        return KE_MEM_NORMAL;
    }
    if (thr->mem_emergency != 0) {
        return KE_MEM_EMERGENCY;
    }
    return thr->mem_bypass != 0 ? KE_MEM_BYPASS : KE_MEM_NORMAL;
}

static size_t KeFloorOfClass(int cls) {
    switch (cls) {
    case KE_MEM_BYPASS:     return CRITICAL_THRESHOLD;
    case KE_MEM_EMERGENCY:  return ABSOLUTE_RESERVE;
    default:                return LOW_MEM_THRESHOLD;
    }
}

static _Atomic bool sys_panicking;

/* A panic is the one thing that is allowed everything that is left, as it is the last thing that will be done. */
export void KeNoteSystemPanicking(void) {
    atomic_store(&sys_panicking, true);
}

export void KeEnterMemoryBypass(void) {
    struct thread* thr = KeGetCurrentThread();
    if (thr != NULL && thr->mem_bypass != UINT8_MAX) {
        ++thr->mem_bypass;
    }
}

export void KeLeaveMemoryBypass(void) {
    struct thread* thr = KeGetCurrentThread();
    if (thr != NULL && thr->mem_bypass != 0 && thr->mem_bypass != UINT8_MAX) {
        --thr->mem_bypass;
    }
}

export bool KeIsMemoryBypassActive(void) {
    return KeThreadMemoryClass() != KE_MEM_NORMAL;
}

export void KeEnterMemoryEmergency(void) {
    struct thread* thr = KeGetCurrentThread();
    if (thr != NULL && thr->mem_emergency != UINT8_MAX) {
        ++thr->mem_emergency;
    }
}

export void KeLeaveMemoryEmergency(void) {
    struct thread* thr = KeGetCurrentThread();
    if (thr != NULL && thr->mem_emergency != 0 && thr->mem_emergency != UINT8_MAX) {
        --thr->mem_emergency;
    }
}

/*
 * Whether this can wait for, and take, a page back from the VMM: it is in the thread that it is, with nothing that
 * stops it blocking (a spinlock, or the IRQs off for any other reason, which includes being in an interrupt). What the
 * discarding needs is only spinlocks, but not one that this holds, and an unmap_func is allowed to rely on being run
 * from somewhere that could block.
 */
static bool KeCanDiscardHere(void) {
    if (!KeIsSchedulingInitialised() || KeGetCurrentThread() == NULL) {
        return false;
    }
    /* The interrupts are on if and only if this is 0 (see irqctrl.c), so this is the same as asking them. */
    return KeGetCpu()->irq_disable_counter == 0;
}

/* Discards a few pages, to put the free count back over the floor (and the next allocation or two over it). */
static void KeReclaimForAllocation(void) {
    size_t target = LOW_MEM_THRESHOLD + ALLOC_RECLAIM_BATCH;
    for (size_t discarded = 0; discarded < ALLOC_RECLAIM_BATCH + 2; ++discarded) {
        if (atomic_load(&sys_free_pp) >= target || atomic_load(&sys_discardable_pp) == 0 || KeDiscardPage() == NULL) {
            break;
        }
    }
}

/*
 * Whether a frame may be taken now, by something of this class. At or under the floor of the normal class, a caller that
 * can wait first gives some back; if that doesn't get the count over its own floor, there is no frame for it.
 *
 * It is not a promise (another CPU can take the frame, which this can't help, but the floors have a margin of
 * frames for it), and it is not asked of the part of boot before the scheduler is up, when there is nothing to
 * discard and nothing that could be told 'no'.
 */
static bool KePermitAllocation(int cls) {
    if (!KeIsSchedulingInitialised() || atomic_load(&sys_panicking)) {
        return true;
    }
    int thread_cls = KeThreadMemoryClass();
    if (thread_cls > cls) {
        cls = thread_cls;
    }
    if (atomic_load(&sys_free_pp) <= LOW_MEM_THRESHOLD && KeCanDiscardHere()) {
        KeReclaimForAllocation();
    }
    return atomic_load(&sys_free_pp) > KeFloorOfClass(cls);
}

static size_t KeAllocPhysClass(int cls) {
    if (!KePermitAllocation(cls)) {
        return 0;
    }
    size_t phys = KeAllocPhysFrom(0);
    if (phys == 0) {
        KeLogPrintf("Could not alloc phys!\n");
    }
    return phys;
}

/* For anything that is not the bypass or emergency class (see the top of this file). Can discard first, and can fail. */
export size_t KeAllocPhys(void) {
    return KeAllocPhysClass(KE_MEM_NORMAL);
}

/* The same, for what is allowed down to CRITICAL_THRESHOLD: see the top of this file for what that is. */
export size_t KeAllocPhysBypass(void) {
    return KeAllocPhysClass(KE_MEM_BYPASS);
}

/*
 * Whether a range of frames could be handed out as one, as it is now: all are RAM that nobody has. Not a promise, as
 * it can change; it is only to find where to try. Gives the first frame that isn't, or 'end' if all are.
 */
static size_t KeTentativelyCheckRangeFree(size_t first, size_t end) {
    for (size_t i = first; i < end; ++i) {
        if (!KeGetPhysPageFromIndex(i)->exists || atomic_load(&KeGetPhysPageFromIndex(i)->refs) != 0) {
            return i;
        }
    }
    return end;
}

export size_t KeAllocPhysContiguous(
    size_t min_addr, 
    size_t max_addr, 
    size_t num_bytes,
    size_t start_alignment, 
    size_t no_cross_boundary
) {
    /* Check that they're powers of 2 (or zero). */
    bool alignment_ok = (start_alignment   & (start_alignment   - 1)) == 0;
    bool crossbnds_ok = (no_cross_boundary & (no_cross_boundary - 1)) == 0;
    if (!alignment_ok || !crossbnds_ok || num_bytes == 0 || num_bytes > SIZE_MAX - (PAGE_SIZE - 1)) {
        return 0;
    }

    size_t frames_needed = (num_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    size_t bytes = frames_needed * PAGE_SIZE;       /* the length that has to be clear, which can't wrap: it's frames */
    if (frames_needed > atomic_load(&sys_pp_count)) {
        return 0;
    }

    /*
     * The block must also not cross a boundary, and so it must fit between two of them. (This is not an upper bound
     * for the alignment: a block can start on a boundary, but it can't be bigger than the space between them.)
     */
    if (no_cross_boundary != 0 && bytes > no_cross_boundary) {
        return 0;
    }
    size_t align = MAX(start_alignment, (size_t) PAGE_SIZE);

    /* Lowest address a block can start at, and the highest it can end at (exclusive). */
    size_t count = atomic_load(&sys_pp_count);
    size_t first_addr = (min_addr + PAGE_SIZE - 1) & ~(size_t) (PAGE_SIZE - 1);
    if (first_addr < min_addr) {
        return 0;       /* wrapped: nothing is up there */
    }
    uint64_t table_end_addr = (uint64_t) count * PAGE_SIZE;
    uint64_t end_addr = max_addr == 0 ? table_end_addr : MIN((uint64_t) max_addr, table_end_addr);

    /* The search starts where the hint says (as this is lowest first, all the same), unless that's under the range. */
    size_t hint_addr = atomic_load(&sys_alloc_hint) * PAGE_SIZE;
    uint64_t start = MAX((uint64_t) first_addr, (uint64_t) hint_addr);
    bool tried_below_hint = start == first_addr;

    while (true) {
        /* Walk through the places that a block could start. */
        while (start + bytes <= end_addr) {
            /* Alignment, and (if the block would cross a boundary) the next place that doesn't. */
            uint64_t candidate = (start + align - 1) & ~(uint64_t) (align - 1);
            if (no_cross_boundary != 0 && candidate / no_cross_boundary != (candidate + bytes - 1) / no_cross_boundary) {
                candidate = (candidate + no_cross_boundary) & ~(uint64_t) (no_cross_boundary - 1);
            }
            if (candidate != start) {
                start = candidate;
                continue;       /* check what it is that it moved to, as the move could break the other rule */
            }

            size_t first_frame = (size_t) (start / PAGE_SIZE);
            size_t busy = KeTentativelyCheckRangeFree(first_frame, first_frame + frames_needed);
            if (busy != first_frame + frames_needed) {
                /* Not enough room before that one, so no start at or before it will do. */
                start = (uint64_t) (busy + 1) * PAGE_SIZE;
                continue;
            }

            /* It looks free: try to take it all. If someone gets in the way, give back what we got and look on. */
            size_t taken = 0;
            while (taken < frames_needed && KeTryAcquirePhys(KeGetPhysPageFromIndex(first_frame + taken))) {
                ++taken;
            }
            if (taken == frames_needed) {
                KeNoteFramesTaken(frames_needed);
                return first_frame * PAGE_SIZE;
            }
            for (size_t i = 0; i < taken; ++i) {
                /* Not yet counted as taken from the free pool, so no count to give back. */
                atomic_store(&KeGetPhysPageFromIndex(first_frame + i)->refs, 0);
            }
            KeLowerAllocHint(first_frame);
            start = (uint64_t) (first_frame + taken + 1) * PAGE_SIZE;
        }

        /* The hint could have been too high, so look at what it skipped before giving up. */
        if (tried_below_hint) {
            return 0;
        }
        tried_below_hint = true;
        end_addr = MIN(end_addr, (uint64_t) hint_addr + bytes - PAGE_SIZE);
        start = first_addr;
    }
}

export void KeDerefPhysContiguous(size_t phys, size_t num_bytes) {
    size_t frames = (num_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    for (size_t i = 0; i < frames; ++i) {
        KeDerefPhys(phys + i * PAGE_SIZE);
    }
}

export void KeRefPhys(size_t phys) {
    struct phys_page* pp = KeGetPhysPage(phys);

    uint16_t old = atomic_load(&pp->refs);
    do {
        assert(old != 0);               /* it's free: nobody holds it, so there is nothing to take a reference from */
        assert(old != UINT16_MAX);      /* overflow */
        if (old == 0 || old == UINT16_MAX) {
            return;
        }
    } while (!atomic_compare_exchange_weak(&pp->refs, &old, (uint16_t) (old + 1)));
}

export void KeDerefPhys(size_t phys) {
    struct phys_page* pp = KeGetPhysPage(phys);

    uint16_t old = atomic_load(&pp->refs);
    while (true) {
        assert(old != 0);               /* double free */
        if (old == 0) {
            return;
        }
        if (old > 1) {
            if (atomic_compare_exchange_weak(&pp->refs, &old, (uint16_t) (old - 1))) {
                return;
            }
            continue;
        }

        /*
         * The last reference. The frame is counted as free BEFORE it can be allocated (which is when the count
         * reaches 0), so a CPU that gets it straight away can't make the free count go below zero. If we lose
         * the race for the count, whoever beat us changed it and we start again.
         */
        atomic_fetch_add(&sys_free_pp, 1);
        if (atomic_compare_exchange_weak(&pp->refs, &old, 0)) {
            KeLowerAllocHint(KeGetPhysIndex(pp));
            return;
        }
        atomic_fetch_sub(&sys_free_pp, 1);
    }
}

/* The first frame that is out of reach of ISA DMA (16MB). */
// TODO: FIX: NON-PORTABLE
#define KE_FIRST_FRAME_ABOVE_ISA_DMA    (0x1000000 / PAGE_SIZE)

/*
 * The frames that a size_t can address are numbered 0 to this, less one. (Past that, RAM is no use to us: a
 * physical address has to fit in a size_t.)
 */
static uint64_t KeGetNumAddressablePages(void) {
    return ((uint64_t) SIZE_MAX / PAGE_SIZE) + 1;
}

/*
 * The whole frames in a piece of RAM, as [*first, *end). Not clipped to anything (that's up to the caller), but a
 * range that would go past the top of a 64 bit address is cut there. False if there are none, or it isn't RAM.
 */
static bool KeValidateAndConvertRange(const struct boot_memory_entry* e, uint64_t* first, uint64_t* end) {
    if (BOOTRAM_GET_TYPE(e->info) != BOOTRAM_TYPE_AVAILABLE) {
        return false;
    }
    uint64_t last_byte = e->length > UINT64_MAX - e->address ? UINT64_MAX : e->address + e->length;
    *first = (e->address + PAGE_SIZE - 1) / PAGE_SIZE;
    *end = last_byte / PAGE_SIZE;
    return e->address <= UINT64_MAX - (PAGE_SIZE - 1) && *first < *end;
}

/*
 * Whether this frame is RAM that is never given out: the kernel and the start of the frame table, and the three
 * pieces of low memory that the boot process is still using until the end of KeInitPhys().
 */
static bool KeIsPhysUnusable(size_t frame) {
    size_t addr = frame * PAGE_SIZE;
    
    /*
     * All these areas can't be handed out as RAM - don't want to stomp over the
     * kernel or the table of phys memory itself.
     */
    bool kernel_area = addr >= ARCH_KRNL_PHYSICAL_BASE && addr < sys_kernel_end_phys;
    bool phys_tab_area = addr >= sys_table_start_phys && addr < sys_table_end_phys;
    bool nullptr_area = addr == 0x0;
    bool special_area = ArchIsPhysicalPageReservedInBootStage1(addr);
    return kernel_area || phys_tab_area || special_area || nullptr_area;
}

/*
 * Brings the frames from 'from' up to (not including) 'to' into the frame table, if they are RAM: they are there,
 * and free. The entries have to be there, and be zeroed, already. Frames that are being kept back are counted as
 * RAM, but not made available. This is for both stages.
 */
static void KeMarkPhysRangeAsUsable(size_t from, size_t to) {
    for (size_t i = 0; i < sys_ram_map_count; ++i) {
        uint64_t first, end;
        if (!KeValidateAndConvertRange(&sys_ram_map[i], &first, &end)) {
            continue;
        }
        first = MAX(first, (uint64_t) from);
        end = MIN(end, (uint64_t) to);
        for (uint64_t j = first; j < end; ++j) {
            ++sys_total_pp;
            if (!KeIsPhysUnusable((size_t) j)) {
                ++sys_free_pp;
                KeGetPhysPageFromIndex(j)->exists = true;
            }
        }
    }
}

static void KeLogPhysTotals(void) {
    KeLogPrintf("Total RAM: %dKB\n", (int) (sys_total_pp * (PAGE_SIZE / 1024)));
    KeLogPrintf("Free  RAM: %dKB\n", (int) (sys_free_pp  * (PAGE_SIZE / 1024)));
}

/*
 * How many bytes of RAM, that the boot code has mapped (so that we can use it before the VMM is up), there are from
 * 'addr' up to the end of the RAM range it is in, or the end of what was mapped. Zero if 'addr' isn't in RAM.
 */
static size_t KeBootRamRoomAt(size_t addr) {
    uint64_t limit = ARCH_KRNL_BOOT_MAPPED_BYTES;
    for (size_t i = 0; i < sys_ram_map_count; ++i) {
        const struct boot_memory_entry* e = &sys_ram_map[i];
        if (BOOTRAM_GET_TYPE(e->info) != BOOTRAM_TYPE_AVAILABLE) {
            continue;
        }
        uint64_t end = e->length > UINT64_MAX - e->address ? UINT64_MAX : e->address + e->length;
        if (addr >= e->address && addr < end && addr < limit) {
            return (size_t) (MIN(end, limit) - addr) & ~(size_t) (PAGE_SIZE - 1);
        }
    }
    return 0;
}

pageable void KeInitPhys(struct boot_memory_entry* table, size_t count) {
    KeLogPrintf("\nInit physical memory... ");

    if (count > SYS_RAM_MAP_MAX) {
        KeLogPrintf("(only the first %d of %d RAM table entries are used) ", SYS_RAM_MAP_MAX, (int) count);
        count = SYS_RAM_MAP_MAX;
    }
    memcpy(sys_ram_map, table, count * sizeof(struct boot_memory_entry));
    sys_ram_map_count = count;

    /* Everything the firmware says is RAM, and how far up the RAM that we can use goes. */
    uint64_t frame_limit = KeGetNumAddressablePages();
    uint64_t max_frame_idx = 0;
    for (size_t i = 0; i < count; ++i) {
        uint64_t first, end;
        if (KeValidateAndConvertRange(&sys_ram_map[i], &first, &end)) {
            sys_installed_bytes += (end - first) * PAGE_SIZE;
            if (first < frame_limit) {
                max_frame_idx = MAX(max_frame_idx, MIN(end, frame_limit));
            }
        }
    }
    sys_pp_wanted = (size_t) max_frame_idx;

    /*
     * Before there is a VMM, all that can be touched is what the boot code mapped, which is the first
     * ARCH_KRNL_BOOT_MAPPED_BYTES. The table goes in RAM that is really there, and can have as many entries as fit
     * in what is left of it: that is only so many frames, and KeReinitPhys() does the rest when it is able to map
     * more.
     *
     * There are two places it can go. One is straight after the kernel, but that is only the RAM below the hole
     * from 0xA0000 to 0xFFFFF (the video memory and the BIOS's ROMs, which is not RAM: whatever is written there is
     * lost, or ends up on the screen), so there is not much room. The other is the 1MB mark, where the RAM above the
     * hole starts, and there is plenty of room there - if there is any RAM there. A machine with only the 640KB
     * has none, so we can't just assume it. Use whichever has more room (the one at 1MB, if they're equal).
     */

    // TODO: FIX: NON-PORTABLE
    extern size_t _kernel_end;
    size_t kernel_end = (((size_t) &_kernel_end) - ARCH_KRNL_MAPPING_BASE + PAGE_SIZE - 1) & ~(size_t) (PAGE_SIZE - 1);
    size_t room_low = KeBootRamRoomAt(kernel_end);
    size_t room_high = KeBootRamRoomAt(0x100000);
    size_t table_start = room_high >= room_low ? (size_t) 0x100000 : kernel_end;
    size_t room = table_start == 0x100000 ? room_high : room_low;
    size_t max_pp = room / sizeof(struct phys_page);
    if (max_pp == 0) {
        KePanic(PANIC_OUT_OF_MEMORY);
    }

    sys_pp_table = (struct phys_page*) (ARCH_KRNL_MAPPING_BASE + table_start);
    size_t initial_count = MIN(sys_pp_wanted, max_pp);
    if (initial_count < sys_pp_wanted && table_start + room < ARCH_KRNL_BOOT_MAPPED_BYTES) {
        /* The RAM the table is in stops before the end of what is mapped, so the rest of the table can't carry on from it. */
        KeLogPrintf("(some RAM can't be tracked) ");
        sys_pp_wanted = initial_count;
    }
    atomic_store(&sys_pp_count, initial_count);

    size_t table_bytes = (initial_count * sizeof(struct phys_page) + PAGE_SIZE - 1) & ~(size_t) (PAGE_SIZE - 1);
    sys_pp_mapped_end = (size_t) KeGetFirstPhysPage() + table_bytes;
    sys_kernel_end_phys = kernel_end;
    sys_table_start_phys = table_start;
    sys_table_end_phys = table_start + table_bytes;

    for (size_t i = 0; i < initial_count; ++i) {
        memset(KeGetPhysPageFromIndex(i), 0, sizeof(struct phys_page));
        KeInitSpinlock(&KeGetPhysPageFromIndex(i)->lock);
    }
    KeMarkPhysRangeAsUsable(0, initial_count);

    /* 
     * Reclaim any memory that was reserved in stage 1, but available again now.
     */
    int i = 0;
    size_t addr;
    while ((addr = ArchEnumerateBootStage1ReservedPhys(i++)) != 0) {
        sys_free_pp++;
        KeGetPhysPage(addr)->exists = true;
    }

    if (initial_count < sys_pp_wanted) {
        KeLogPrintf("(%dKB of RAM so far)\n", (int) (sys_total_pp * (PAGE_SIZE / 1024)));
    } else {
        KeLogPhysTotals();
    }
}

/*
 * The second stage. The first could only go as far as the memory that the boot code mapped, and left the table
 * as long as that allowed, with its last entry at the end of what is mapped. All that this has to do is carry on:
 * map frames straight after the table, in the same way as anything else is mapped into the kernel, up to as many
 * as the rest of the RAM needs, give them a clean entry each, and let the rest of the system see them.
 *
 * Entries are put in order, so that the table never has a hole: if memory runs out partway (it can't really, there
 * is plenty at this point), there is just a shorter table, and what is in it is what is used.
 *
 * Nothing else is able to see the new part until the count is updated, which is last. Frames are counted as free
 * before then too, as the frame release code assumes (that the count is never behind), as nothing can take them yet.
 */
pageable void KeReinitPhys(void) {
    size_t have = atomic_load(&sys_pp_count);
    size_t want = sys_pp_wanted;
    if (have >= want) {
        return;
    }

    size_t table_base = (size_t) KeGetFirstPhysPage();
    size_t max_by_space = (ARCH_KRNL_FRAME_TABLE_LIMIT - table_base) / sizeof(struct phys_page);
    if (want > max_by_space) {
        KeLogPrintf("The frame table is out of room for the RAM (%d frames, room for %d)\n", (int) want, (int) max_by_space);
        want = max_by_space;
    }

    /*
     * Map the pages that the new entries are in, straight on from the old ones. They are taken from above 16MB when
     * there is any: frames are handed out lowest first, and the table for a lot of RAM is many MB (20MB for 4GB), so
     * it would use up all of the memory that old hardware can do DMA to (the floppy controller wants a buffer
     * under 16MB), which is better kept for what needs it.
     */
    size_t need_end = (table_base + want * sizeof(struct phys_page) + PAGE_SIZE - 1) & ~(size_t) (PAGE_SIZE - 1);
    while (sys_pp_mapped_end < need_end) {
        size_t frame = KeAllocPhysFrom(KE_FIRST_FRAME_ABOVE_ISA_DMA);
        if (frame == 0) {
            frame = KeAllocPhys();
        }
        if (frame == 0) {
            break;
        }
        ArchMapKernelPageDirectly(frame, sys_pp_mapped_end);
        memset((void*) sys_pp_mapped_end, 0, PAGE_SIZE);
        sys_pp_mapped_end += PAGE_SIZE;
    }

    /* How many entries are wholly in mapped memory now. */
    size_t reach = MIN((sys_pp_mapped_end - table_base) / sizeof(struct phys_page), want);
    if (reach <= have) {
        KeLogPrintf("No memory to track any more of the RAM with\n");
        return;
    }

    for (size_t i = have; i < reach; ++i) {
        memset(KeGetPhysPageFromIndex(i), 0, sizeof(struct phys_page));
        KeInitSpinlock(&KeGetPhysPageFromIndex(i)->lock);
    }
    KeMarkPhysRangeAsUsable(have, reach);
    atomic_store(&sys_pp_count, reach);

    if (reach < sys_pp_wanted) {
        KeLogPrintf("Only %d of the %d frames of RAM could be tracked\n", (int) reach, (int) sys_pp_wanted);
    }
    uint64_t ignored = sys_installed_bytes - (uint64_t) sys_total_pp * PAGE_SIZE;
    if (ignored != 0) {
        KeLogPrintf("Installed RAM: %dKB, of which %dKB can't be used\n",
                    (int) (sys_installed_bytes / 1024), (int) (ignored / 1024));
    }
    KeLogPhysTotals();
}

/*
 * What the frame table should say about a frame, worked out from the table of RAM alone, and not the way that
 * it was made.
 */
#ifndef NDEBUG
bool KeDebugVerifyPhysTable(void) {
    bool ok = true;
    size_t count = atomic_load(&sys_pp_count);
    uint64_t limit = KeGetNumAddressablePages();
    uint64_t installed = 0;
    size_t expected_total = 0;
    size_t expected_exist = 0;
    size_t actual_exist = 0;

    for (size_t i = 0; i < sys_ram_map_count; ++i) {
        uint64_t first, end;
        if (KeValidateAndConvertRange(&sys_ram_map[i], &first, &end)) {
            installed += (end - first) * PAGE_SIZE;
        }
    }
    if (installed != sys_installed_bytes) {
        KeLogPrintf("Installed RAM is wrong (%d KB, should be %d)\n", (int) (sys_installed_bytes / 1024), (int) (installed / 1024));
        ok = false;
    }

    for (size_t j = 0; j < count; ++j) {
        bool is_ram = false;
        for (size_t i = 0; i < sys_ram_map_count && !is_ram; ++i) {
            uint64_t first, end;
            is_ram = KeValidateAndConvertRange(&sys_ram_map[i], &first, &end) && j >= first && j < end;
        }
        expected_total += is_ram;
        bool should_exist = is_ram && !KeIsPhysUnusable(j);

        /*
         * The pages of the kernel that can be discarded are in the table (see KeMarkKernelPageDiscardable()), and are
         * ordinary frames once they have been. The rest of the kernel is not, and the frame table's own memory isn't.
         */
        size_t addr = j * PAGE_SIZE;
        if (is_ram && addr >= ARCH_KRNL_PHYSICAL_BASE && addr < sys_kernel_end_phys && !(addr >= sys_table_start_phys && addr < sys_table_end_phys)) {
            should_exist = KeGetPhysPageFromIndex(j)->exists;
        }

        /*
         * Pages that were reserved in boot stage 1 should be put back in now
         * that stage 2 has been done too.
         */
        if (is_ram && ArchIsPhysicalPageReservedInBootStage1(j * PAGE_SIZE)) {     /* (takes an address, not a frame number) */
            should_exist = true;
        }
        expected_exist += should_exist;
        actual_exist += KeGetPhysPageFromIndex(j)->exists;
        if (KeGetPhysPageFromIndex(j)->exists != should_exist && ok) {
            KeLogPrintf("Frame 0x%X is %s in the frame table, but %s RAM\n", (unsigned) (j * PAGE_SIZE),
                        KeGetPhysPageFromIndex(j)->exists ? "usable" : "not usable", should_exist ? "should be" : "isn't");
            ok = false;
        }
    }

    /* The part of the table that was made first sits in memory, and so all of that has to be RAM (the hole at 0xA0000 isn't). */
    for (size_t addr = sys_table_start_phys; addr < sys_table_end_phys; addr += PAGE_SIZE) {
        bool is_ram = false;
        for (size_t i = 0; i < sys_ram_map_count && !is_ram; ++i) {
            uint64_t first, end;
            is_ram = KeValidateAndConvertRange(&sys_ram_map[i], &first, &end) && addr / PAGE_SIZE >= first && addr / PAGE_SIZE < end;
        }
        if (!is_ram) {
            KeLogPrintf("The frame table is in memory that isn't RAM, at 0x%X\n", (unsigned) addr);
            ok = false;
            break;
        }
    }

    /* Every frame that is RAM, and that a size_t can address, must have an entry. */
    for (size_t i = 0; i < sys_ram_map_count; ++i) {
        uint64_t first, end;
        if (KeValidateAndConvertRange(&sys_ram_map[i], &first, &end) && first < limit && MIN(end, limit) > count) {
            KeLogPrintf("The frame table stops at %d frames, short of the RAM at frame %d\n", (int) count, (int) (MIN(end, limit) - 1));
            ok = false;
            break;
        }
    }
    if (expected_total != sys_total_pp) {
        KeLogPrintf("Total RAM is %d frames, should be %d\n", (int) sys_total_pp, (int) expected_total);
        ok = false;
    }
    if (actual_exist != expected_exist) {
        KeLogPrintf("%d frames in use or free, should be %d\n", (int) actual_exist, (int) expected_exist);
        ok = false;
    }
    return ok;
}
#endif

#define ZEROED_PHYS_BUFFER_COUNT    2
static size_t zeroed_phys_buffer[ZEROED_PHYS_BUFFER_COUNT];
static _Atomic uint8_t please_provide_zeroed_phys = 0;

static size_t KeAllocZeroedPhysClass(int cls) {
    /* The ones kept ready are frames that are already out of the pool, so the floor has to be asked about first too. */
    if (!KePermitAllocation(cls)) {
        return 0;
    }
    for (int i = 0; i < ZEROED_PHYS_BUFFER_COUNT; ++i) {
        size_t frame = atomic_load(&zeroed_phys_buffer[i]);
        if (frame != 0) {
            size_t expected = frame;
            if (atomic_compare_exchange_strong(&zeroed_phys_buffer[i], &expected, 0)) {
                atomic_fetch_add(&please_provide_zeroed_phys, 1);
                return frame;
            }
        }
    }

    please_provide_zeroed_phys = ZEROED_PHYS_BUFFER_COUNT;
    size_t frame = KeAllocPhysFrom(0);
    if (frame == 0) {
        KeLogPrintf("Could not alloc phys!\n");
        return 0;       /* out of memory: there is no frame to zero (frame 0 is not a frame we own) */
    }
    KeZeroPhysPage(frame);
    return frame;
}

size_t KeAllocZeroedPhys(void) {
    return KeAllocZeroedPhysClass(KE_MEM_NORMAL);
}

export size_t KeAllocZeroedPhysBypass(void) {
    return KeAllocZeroedPhysClass(KE_MEM_BYPASS);
}

bool KeProvideZeroedPhys(size_t phys) {
    if (phys == 0) {
        return false;
    }
    if (please_provide_zeroed_phys == 0) {
        return false;
    }
    for (int i = 0; i < ZEROED_PHYS_BUFFER_COUNT; ++i) {
        size_t expected = 0;
        if (atomic_compare_exchange_strong(&zeroed_phys_buffer[i], &expected, phys)) {
            atomic_fetch_sub(&please_provide_zeroed_phys, 1);
            return true;
        }
    }
    please_provide_zeroed_phys = 0;
    return false;
}