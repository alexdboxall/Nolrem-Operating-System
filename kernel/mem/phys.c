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

/* At or below this number of physical pages, we start discarding. */
#define LOW_MEM_THRESHOLD   16

/* At or below this number of physical pages, we start stop servicing the user. */
#define CRITICAL_THRESHOLD  12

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

/* How many entries sys_pp_table has (every frame below this address * PAGE_SIZE has one). */
static size_t sys_pp_count;

struct phys_page* KeGetPhysPage(size_t addr) {
    return sys_pp_table + (addr / PAGE_SIZE);
}

size_t KeGetPhysAddr(struct phys_page* pp) {
    return ((size_t) (pp - sys_pp_table)) * PAGE_SIZE;
}

struct phys_page* KeGetFirstPhysPage(void) {
    return sys_pp_table;
}

struct phys_page* KeGetNextPhysPage(struct phys_page* pp) {
    struct phys_page* last_valid = sys_pp_table + sys_pp_count - 1;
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
 * phys_page is only brought up to date by the VMM looking at the page (the hardware sets its own
 * dirty bit in the mapping), so a file page that was written to since then still counts here, though
 * the discarder will find it dirty and leave it. Nothing else can make it too low.
 */
export size_t KeGetFreeMemoryIfDiscarded(void) {
    return (sys_free_pp + sys_discardable_pp) * PAGE_SIZE;
}

bool KeVerifyDiscardableCount(void) {
    size_t expected = 0;
    bool ok = true;
    for (struct phys_page* pp = KeGetFirstPhysPage(); pp != NULL; pp = KeGetNextPhysPage(pp)) {
        KeAcquireSpinlock(&pp->lock);
        bool now = KeIsPageDiscardable(pp);
        if (now != (bool) pp->discardable_counted) {
            KeLogPrintf("Discardable count is wrong for the page at 0x%X\n", KeGetPhysAddr(pp));
            ok = false;
        }
        expected += now;
        KeReleaseSpinlock(&pp->lock);
    }
    if (expected != sys_discardable_pp) {
        KeLogPrintf("Discardable count is %d, should be %d\n", (int) sys_discardable_pp, (int) expected);
        ok = false;
    }
    return ok;
}

export bool KeIsMemoryRunningLow(void) {
    return sys_free_pp <= LOW_MEM_THRESHOLD * 2;
}

export bool KeIsMemoryLow(void) {
    return sys_free_pp <= LOW_MEM_THRESHOLD;
}

export bool KeIsOutOfMemory(void) {
    return sys_free_pp <= CRITICAL_THRESHOLD;
}

/*
 * The entry for a frame that this can hand out or take back, or NULL if 'phys' isn't one (not page aligned,
 * past the end of the table, or not RAM).
 */
static struct phys_page* KeGetOwnablePhysPage(size_t phys) {
    size_t index = phys / PAGE_SIZE;
    if (phys % PAGE_SIZE != 0 || index >= sys_pp_count || !sys_pp_table[index].exists) {
        return NULL;
    }
    return &sys_pp_table[index];
}

/*
 * A frame is free when its count is 0, and the count only ever goes 0 -> 1 here, by compare-exchange, so two
 * CPUs can't both get the same frame. The VMM's fields in the phys_page (origin, vp, chain, lru, wired, dirty)
 * are not touched: they have to be back to their initial values before the last reference is dropped (see
 * KeDerefPhys), and are the new owner's to use from the moment it has the frame.
 */
export size_t KeAllocPhys(void) {
    for (struct phys_page* curr = KeGetFirstPhysPage(); curr != NULL; curr = KeGetNextPhysPage(curr)) {
        if (!curr->exists || atomic_load(&curr->refs) != 0) {
            continue;
        }
        uint16_t expected = 0;
        if (!atomic_compare_exchange_strong(&curr->refs, &expected, 1)) {
            continue;       /* someone else just got it */
        }

        size_t free_before = atomic_fetch_sub(&sys_free_pp, 1);
        if (free_before <= LOW_MEM_THRESHOLD) {
            KeLogPrintf("Sending low memory...\n");
            KePostMessageIrq((struct msg) {
                .type = SYSMSG_LOWMEMORY
            });
        }
        return KeGetPhysAddr(curr);
    }
    KeLogPrintf("Could not alloc phys!\n");
    return 0;
}

export void KeRefPhys(size_t phys) {
    struct phys_page* pp = KeGetOwnablePhysPage(phys);
    assert(pp != NULL);                 /* not a frame at all */
    if (pp == NULL) {
        return;
    }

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
    struct phys_page* pp = KeGetOwnablePhysPage(phys);
    assert(pp != NULL);                 /* not a frame at all */
    if (pp == NULL) {
        return;
    }

    uint16_t old = atomic_load(&pp->refs);
    for (;;) {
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
            return;
        }
        atomic_fetch_sub(&sys_free_pp, 1);
    }
}

pageable void KeInitPhys(struct boot_memory_entry* table, size_t count) {
    KeLogPrintf("\nInit physical memory... ");
    size_t total_phys_pages = 0;
    size_t max_phys_page_idx = 0;

    for (size_t i = 0; i < count; ++i) {
        struct boot_memory_entry entry = table[i];
        size_t page_start = (entry.address + PAGE_SIZE - 1) / PAGE_SIZE;
        size_t page_end = (entry.address + entry.length) / PAGE_SIZE;
    
        if (BOOTRAM_GET_TYPE(entry.info) == BOOTRAM_TYPE_AVAILABLE) {         
            total_phys_pages += page_end - page_start;
            max_phys_page_idx = MAX(max_phys_page_idx, page_end);
        }
    }

    extern size_t _kernel_end;
    size_t max_id_mapped = 1024 * 4096;
	size_t max_kernel_addr = (((size_t) &_kernel_end) - 0xC0000000 + 0xFFF) & ~0xFFF;
    size_t max_pp = (max_id_mapped - max_kernel_addr) / sizeof(struct phys_page);

    sys_pp_table = (struct phys_page*) (0xC0000000 + max_kernel_addr);
    sys_pp_count = MIN(max_phys_page_idx, max_pp);

    size_t max_addr_used_now = max_kernel_addr
            + ((sys_pp_count * sizeof(struct phys_page) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1)); 

    for (size_t i = 0; i < sys_pp_count; ++i) {
        memset(&sys_pp_table[i], 0, sizeof(struct phys_page));
        KeInitSpinlock(&sys_pp_table[i].lock);
    }

    for (size_t i = 0; i < count; ++i) {
        struct boot_memory_entry entry = table[i];
        size_t page_start = (entry.address + PAGE_SIZE - 1) / PAGE_SIZE;
        size_t page_end = (entry.address + entry.length) / PAGE_SIZE;
    
        if (BOOTRAM_GET_TYPE(entry.info) == BOOTRAM_TYPE_AVAILABLE) {     
            sys_total_pp += page_end - page_start;
    
            for (size_t j = page_start; j < page_end; ++j) {
                if (j * PAGE_SIZE >= 0x10000 && j * PAGE_SIZE < max_addr_used_now) {
                    continue;
                }
                if (j * PAGE_SIZE == 0x0000 || j * PAGE_SIZE == 0xA000 || j * PAGE_SIZE == 0xC000) {
                    // 0 has IVT/BIOS stuff
                    // 0xA000 has the kernel boot info table
                    // 0xC000 has the RAM data in it
                    
                    // TODO: a more stable way of getting this info!!
                    continue;
                }
                if (j < sys_pp_count) {
                    ++sys_free_pp;
                    KeLogPrintf("Phys page at 0x%X usable!\n", j * PAGE_SIZE);
                    sys_pp_table[j].exists = true;
                }
            }
        }
    }

    /* Now we've used the RAM data table at 0xC000, we can use that now too. 
     * We're also the last thing to use the kernel boot table, so that can be
     * reclaimed as well.
     */
    sys_free_pp += 2;
    KeLogPrintf("Phys page at 0x%X usable!\n", 0xA000);
    KeLogPrintf("Phys page at 0x%X usable!\n", 0xC000);
    sys_pp_table[0xA000 / PAGE_SIZE].exists = true;
    sys_pp_table[0xC000 / PAGE_SIZE].exists = true;

    KeLogPrintf("Total RAM: %dKB\n", sys_total_pp * PAGE_SIZE / 1024);
    KeLogPrintf("Free  RAM: %dKB\n", sys_free_pp  * PAGE_SIZE / 1024);
}

#define ZEROED_PHYS_BUFFER_COUNT    2
static size_t zeroed_phys_buffer[ZEROED_PHYS_BUFFER_COUNT];
static _Atomic uint8_t please_provide_zeroed_phys = 0;

size_t KeAllocZeroedPhys(void) {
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
    size_t frame = KeAllocPhys();
    if (frame == 0) {
        return 0;       /* out of memory: there is no frame to zero (frame 0 is not a frame we own) */
    }
    KeZeroPhysPage(frame);
    return frame;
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