#include <obj.h>
#include <thread.h>
#include <spinlock.h>
#include <common.h>
#include <mutex.h>
#include <arch.h>
#include <string.h>
#include <vmm.h>
#include <prof.h>
#include <errno.h>
#include <phys.h>
#include <allocvirt.h>
#include <panic.h>
#include <harderror.h>
#include <assert.h>
#include <log.h>
#include <heapex.h>
#include <heap.h>
#include <scheduler.h>
#include <vfs.h>
#include <aio.h>
#include <fcntl.h>

/*
 * A fault should converge in a couple of trips at most. Anything beyond this
 * means a retry path exists that can never make progress, which used to hang
 * the machine in silence. Fail loudly instead.
 */
#define VMM_MAX_FAULT_RETRIES   16

static struct page_origin* KeCreatePageOrigin(struct file* file, size_t file_offset,
                                            const struct virt_loader* loader,
                                            size_t phys, bool fixed);
static void KeReleaseVirtPage(struct vas* vas, size_t virt);

void KeLockVas(struct vas* vas) {
    KeAcquireMutex(vas->lock, TIMEOUT_INFINITE);
}

void KeUnlockVas(struct vas* vas) {
    KeReleaseMutex(vas->lock);
}

/*
 * Use the VMM heap for anything that needs to be done at 'AllocHeap' time.
 * i.e. everything EXCEPT for allocating new VAS, and allocating new VA.
 * (Which are done at process allocation, not memory request time).
 *
 * So use VMM heap for: virt_page, page_origin, links/chains, mappings
 */
struct heap vmm_special_heap;
static uint8_t vmm_heap_bootstrap_page[1024];
static bool used_vmm_bootstrap_page = false;

indirect void* VmmSpecialHeapGetMemory(size_t* bytes) {
    if (!used_vmm_bootstrap_page) {
        assert(*bytes <= sizeof(vmm_heap_bootstrap_page));
        used_vmm_bootstrap_page = true;
        *bytes = sizeof(vmm_heap_bootstrap_page);
        return vmm_heap_bootstrap_page;

    } else {
        /* We are called from inside AllocHeapEx, so vmm_heap_lock is held: this must not use the VMM heap
         * (KeAllocVirt would free an arena node into it if it used a range up exactly, and deadlock). */
        size_t virt = KeAllocVirtNoHeap(*bytes);
        if (virt == 0) {
            return NULL;        /* the heap treats this as 'no memory' */
        }
        size_t pages = (*bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        for (size_t i = 0; i < pages; ++i) {
            size_t frame = KeAllocPhysBypass();     /* what the fault handler allocates from: see KeAllocPhysBypass() */
            if (frame == 0) {
                /* We are on the fault path, so there is nothing to wait for or fail back to. Mapping frame 0 instead
                 * would corrupt whatever lives there. */
                KePanic(PANIC_OUT_OF_MEMORY);
            }
            ArchMapKernelPageDirectly(frame, virt + i * PAGE_SIZE);
        }
        *bytes = pages * PAGE_SIZE;
        return (void*) virt;
    }
}

struct spinlock vmm_heap_lock;
void* KeAllocVmmHeap(size_t bytes) {
    KeAcquireSpinlock(&vmm_heap_lock);
    void* retv = AllocHeapEx(&vmm_special_heap, bytes, 0);
    KeReleaseSpinlock(&vmm_heap_lock);
    return retv;
}

void KeFreeVmmHeap(void* ptr) {
    KeAcquireSpinlock(&vmm_heap_lock);
    FreeHeapEx(&vmm_special_heap, ptr);
    KeReleaseSpinlock(&vmm_heap_lock);
}

/*
 * Returns the slot in the mapping tables that owns 'virt', or NULL if it is
 * unreachable (out of range, or the intermediate tables don't exist and we
 * weren't asked to create them, or creating them failed).
 *
 * Caller must hold vas->lock.
 */
static struct virt_page** KeGetVirtualPageSlot(struct vas* vas, size_t virt, bool create) {
    size_t index = virt / PAGE_SIZE;

    size_t level_3 = index % MAPPINGS_PER_LEVEL;
    index /= MAPPINGS_PER_LEVEL;
    size_t level_2 = index % MAPPINGS_PER_LEVEL;
    index /= MAPPINGS_PER_LEVEL;
    size_t level_1 = index;

    /*
     * Three levels of 128 covers 8GB. On 32-bit level_1 can only reach 63, so
     * this never fires; on 64-bit it absolutely would, and used to be a silent
     * out-of-bounds read straight off the end of vas->mappings.
     */
    if (level_1 >= MAPPINGS_PER_LEVEL) {
        return NULL;
    }

    struct virt_page*** table = vas->mappings[level_1];
    if (table == NULL) {
        if (!create) {
            return NULL;
        }
        table = KeAllocVmmHeap(MAPPINGS_PER_LEVEL * sizeof(struct virt_page**));
        if (table == NULL) {
            return NULL;
        }
        memset(table, 0, MAPPINGS_PER_LEVEL * sizeof(struct virt_page**));
        vas->mappings[level_1] = table;
    }

    struct virt_page** table2 = table[level_2];
    if (table2 == NULL) {
        if (!create) {
            return NULL;
        }
        table2 = KeAllocVmmHeap(MAPPINGS_PER_LEVEL * sizeof(struct virt_page*));
        if (table2 == NULL) {
            return NULL;
        }
        memset(table2, 0, MAPPINGS_PER_LEVEL * sizeof(struct virt_page*));
        table[level_2] = table2;
    }

    return &table2[level_3];
}

export struct virt_page* KeGetVirtualPageFromVirt(struct vas* vas, size_t virt) {
    struct virt_page** slot = KeGetVirtualPageSlot(vas, virt, false);
    return slot == NULL ? NULL : *slot;
}

static struct vas* current_vas = NULL;
static struct vas* kernel_vas = NULL;

export struct vas* KeGetKernelVas(void) {
    return current_vas == NULL ? NULL : kernel_vas;
}

export struct vas* KeGetCurrentVas(void) {
    return current_vas;
}

static bool virt_initialised = false;

pageable bool KeIsVirtInitialised(void) {
    return virt_initialised;
}

export pageable struct vas* KeCreateVas(void) {
    struct vas* vas = AllocHeap(sizeof(struct vas));
    if (vas == NULL) {
        return NULL;
    }
    KeInitObject(vas, OBJ_VAS);

    vas->lock = KeCreateMutex();
    vas->va = AllocHeap(sizeof(struct virt_arena));
    vas->mappings = KeAllocVmmHeap(MAPPINGS_PER_LEVEL * sizeof(struct virt_page***));

    /* The arena is set up last, so that if the others failed there is nothing to undo for it
     * (it allocates its first free range, which we have no way to give back). */
    int res = ENOMEM;
    if (vas->lock != NULL && vas->va != NULL && vas->mappings != NULL) {
        /* The size, not the end address. */
        res = KeInitVirtArena(vas->va, ARCH_USER_AREA_BASE, ARCH_USER_KALIAS_BASE - ARCH_USER_AREA_BASE);
    }

    if (res != 0) {
        if (vas->mappings != NULL) KeFreeVmmHeap(vas->mappings);
        if (vas->va != NULL)       FreeHeap(vas->va);
        if (vas->lock != NULL)     KeDerefObject(vas->lock);
        FreeHeap(vas);
        return NULL;
    }
    memset(vas->mappings, 0, MAPPINGS_PER_LEVEL * sizeof(struct virt_page***));
    ArchInitVas(vas, false);
    return vas;
}

pageable void KeCreateInitialVas(void) {
    struct vas* vas = KeAllocPermanentHeap(sizeof(struct vas));
    assert(vas != NULL);
    KeInitObject(vas, OBJ_VAS);

    vas->va = KeGetKernelVirtArena();
    vas->lock = KeCreateMutex();
    vas->mappings = KeAllocVmmHeap(MAPPINGS_PER_LEVEL * sizeof(struct virt_page***));
    assert(vas->lock != NULL && vas->mappings != NULL);
    memset(vas->mappings, 0, MAPPINGS_PER_LEVEL * sizeof(struct virt_page***));

    kernel_vas = vas;
    current_vas = vas;
    ArchInitVas(vas, true);

    virt_initialised = true;
}

/*
 * 'loader' is copied into the origin (file pages only) and may be NULL, which
 * gives a zeroed loader, i.e. the default read and no unmap hook.
 */
static struct page_origin* KeCreatePageOrigin(struct file* file, size_t file_offset,
                                            const struct virt_loader* loader,
                                            size_t phys, bool fixed) {

    struct page_origin* po = KeAllocVmmHeap(
        file == NULL ? SIZEOF_PAGE_ORIGIN_ANON : SIZEOF_PAGE_ORIGIN_FILE
    );
    if (po == NULL) {
        return NULL;
    }
    KeInitStaticMutex(&po->mtx);
    KeInitObject(po, OBJ_PAGE_ORIGIN);
    po->is_file = file != NULL;
    po->phys = phys;
    po->fixed = fixed;
    if (po->is_file) {
        po->file = file;
        po->file_offset = file_offset;
        if (loader != NULL) {
            po->loader = *loader;
        } else {
            memset(&po->loader, 0, sizeof(po->loader));
        }
        KeRefObject(file);
    }
    return po;
}

static int KeKernelPageReload(size_t frame, struct virt_loader* vr, struct page_origin* po);

/*
 * The origins of the pageable pages of the kernel that usermode runs (what is between __start_pageablekuser and
 * __end_pageablekuser), for KeCreateKernelAliasOrigins(). NULL for one that wasn't made discardable.
 */
static struct page_origin** kuser_origins;
static size_t kuser_origins_virt;
static size_t kuser_origins_count;

static struct page_origin* KeMarkKernelPageDiscardable(size_t existing_virt, size_t existing_phys, struct file* file, size_t file_offset) {
    struct virt_page* vp = KeAllocVmmHeap(sizeof(struct virt_page));
    if (vp == NULL) {
        KePanic(PANIC_OUT_OF_MEMORY);       /* boot time: no way to carry on without it */
    }
    struct vas* vas = KeGetKernelVas();
    KeInitObject(vp, OBJ_PAGE_VIRT);
    vp->vas = vas;
    vp->virt = existing_virt;
    vp->executable = 1;
    vp->write = false;
    vp->user = false;
    vp->accessed = 0;
    vp->busy = 0;
    vp->dirty = 0;
    vp->track_dirty = 0;        /* it is never written (see 'write' above), and ArchPatchKernelCode() goes round the mapping */
    vp->present = 1;
    vp->fixed = false;
    vp->phys = existing_phys;

    struct phys_page* pp = KeGetPhysPage(existing_phys);
    pp->vp = vp;
    pp->chain = NULL;

    /*
     * The kernel's frames aren't in the pool (see KeIsPhysUnusable()), so this one has no reference and doesn't exist as
     * far as the allocator goes. But once it is discardable the VMM drops "its" reference when the page is thrown away
     * (see KeDiscardPage()), and that is what gives the frame back, so it needs to have one to drop. (Without it
     * the discard was a double free, and in a release build the frame was just lost.) After that it is like any other.
     */
    pp->exists = true;
    atomic_store(&pp->refs, 1);

    KeLogPrintf("Page VIRT=0x%X, PHYS=0x%X is now discardable.\n", existing_virt, existing_phys);
    KeRefObject(vp);
    KeRefObject(vas);
    /* 
     * If the architecture changes the kernel's code after it is loaded (see ArchPatchKernelCode(), which only some CPUs
     * need), it is read back with those changes, and the loader needs to know where the page is. Otherwise the file has
     * what is wanted, and the default will do.
     */
    struct virt_loader loader;
    memset(&loader, 0, sizeof(loader));
    if (ArchPatchesIndirectEntries()) {
        loader.reload_func = KeKernelPageReload;
        loader.context_s = existing_virt;
    }
    pp->origin = KeCreatePageOrigin(file, file_offset, &loader, existing_phys, false);
    if (pp->origin == NULL) {
        KePanic(PANIC_OUT_OF_MEMORY);
    }
    KeLogPrintf("Origin set!\n");
    KeUpdateDiscardableCount(pp);       /* boot time, so nothing else can be looking at this page */
    KeLockVas(vp->vas);
    struct virt_page** slot = KeGetVirtualPageSlot(vas, existing_virt, true);
    if (slot == NULL || *slot != NULL) {
        KePanic(PANIC_FUCK_ME);
    }
    *slot = vp;
    KeUnlockVas(vp->vas);

    /*
     * Anything written to the page before now (ArchPatchKernelCode() does, to the code of the kernel as it starts) has 
     * left it marked dirty, and a dirty page is never discarded, as there is nowhere to save it. It is the same as the file 
     * would give (KeMakeKernelRangeDiscardable() has just checked), so it is clean.
     */
    ArchReadVirtDirtyAndAccessed(vp);
    vp->dirty = 0;
    vp->accessed = 0;
    KeLogPrintf("Done.\n");
    return pp->origin;
}

#define KERNEL_EXECUTABLE_PATH      "drv0:/SYSTEM/KERNEL.EXE"
#define KERNEL_COMPARE_PAGES        16          /* how many pages of the file are read in at once to check them */

static int KeReadKernelFileBytes(struct file* file, size_t offset, void* buffer, size_t bytes) {
    struct aio aio;
    struct transfer tr = KeCreateKernelTransfer(buffer, bytes, offset, TRANSFER_READ);
    KeCreateIO(&aio, file, tr, NULL, NULL);
    int res = KeReadFile(&aio);
    if (res == 0) {
        res = KeWaitIO(&aio, TIMEOUT_INFINITE);
    }
    return res;
}

/*
 * Makes the pages from `start` up to `end` (the range of a pageable section of the kernel) discardable, to be
 * read back from the kernel's file when they are wanted again.
 *
 * It is a page that gets thrown away and then read in from wherever we say, so a wrong offset or the wrong
 * file would turn into code that is garbage some time later, in whatever uses it. So before a page is made 
 * discardable, what the file has for it is read and compared with what is in memory. A page that is 
 * different, or that can't be checked, stays where it is and keeps its memory for good.
 */
static pageable void KeMakeKernelRangeDiscardable(struct file* kernel_file, size_t start, size_t end, bool allow_user) {
    size_t first_page = start / PAGE_SIZE;
    size_t end_page = (end + PAGE_SIZE - 1) / PAGE_SIZE;
    if (first_page >= end_page) {
        return;
    }
    size_t pages = end_page - first_page;
    if (allow_user) {
        /* Zeroed, as a page that isn't made discardable is left as NULL. */
        kuser_origins = KeAllocPermanentHeap(pages * sizeof(struct page_origin*));
        if (kuser_origins != NULL) {
            memset(kuser_origins, 0, pages * sizeof(struct page_origin*));
            kuser_origins_virt = first_page * PAGE_SIZE;
            kuser_origins_count = pages;
        }
    }
    size_t file_offset;
    int res = ArchLocateInExecutable(kernel_file, first_page * PAGE_SIZE, pages * PAGE_SIZE, &file_offset);
    if (res != 0) {
        KeLogPrintf("Pageable kernel pages (0x%X - 0x%X) are not in %s (error %d), so they will stay in memory.\n", 
                    start, end, KERNEL_EXECUTABLE_PATH, res);
        return;
    }

    uint8_t* buffer = AllocHeap(KERNEL_COMPARE_PAGES * PAGE_SIZE);
    if (buffer == NULL) {
        KeLogPrintf("No memory to check the pageable kernel pages with, so they will stay in memory.\n");
        return;
    }

    size_t made = 0;
    for (size_t done = 0; done < pages; done += KERNEL_COMPARE_PAGES) {
        size_t chunk = pages - done < KERNEL_COMPARE_PAGES ? pages - done : KERNEL_COMPARE_PAGES;
        res = KeReadKernelFileBytes(kernel_file, file_offset + done * PAGE_SIZE, buffer, chunk * PAGE_SIZE);
        if (res != 0) {
            KeLogPrintf("Couldn't read %s (error %d), so some pageable kernel pages will stay in memory.\n", 
                        KERNEL_EXECUTABLE_PATH, res);
            break;
        }
        for (size_t i = 0; i < chunk; ++i) {
            size_t page = first_page + done + i;
            /* (The page in memory has been through ArchPatchKernelCode(), so what the file has has to be too.) */
            ArchPatchKernelCode(buffer + i * PAGE_SIZE, page * PAGE_SIZE, PAGE_SIZE);
            if (memcmp(buffer + i * PAGE_SIZE, (void*) (page * PAGE_SIZE), PAGE_SIZE) != 0) {
                KeLogPrintf("Kernel page 0x%X is not what %s has, so it will stay in memory.\n", 
                            page * PAGE_SIZE, KERNEL_EXECUTABLE_PATH);
                continue;
            }
            struct page_origin* origin = KeMarkKernelPageDiscardable(page * PAGE_SIZE, page * PAGE_SIZE - ARCH_KRNL_MAPPING_BASE,
                                                                     kernel_file, file_offset + (done + i) * PAGE_SIZE);
            if (allow_user && kuser_origins != NULL) {
                KeRefObject(origin);                /* kept for good (it is for the pages of the kernel) */
                kuser_origins[page - first_page] = origin;
            }
            ++made;
        }
    }
    FreeHeap(buffer);
    KeLogPrintf("%d of %d pages of 0x%X - 0x%X can be discarded.\n", (int) made, (int) pages, start, end);
}

void KeMarkPageableSegmentsDiscardable(void) {
    extern char __start_pageable[];
    extern char __end_pageable[];
    extern char __start_pageablekuser[];
    extern char __end_pageablekuser[];

    struct file* kernel_file;
    int res = KeOpenFile(KERNEL_EXECUTABLE_PATH, O_RDONLY, 0, &kernel_file);
    if (res != 0) {
        KeLogPrintf("Couldn't open %s (error %d), so no kernel pages can be discarded.\n", KERNEL_EXECUTABLE_PATH, res);
        return;
    }

    KeMakeKernelRangeDiscardable(kernel_file, (size_t) __start_pageable, (size_t) __end_pageable, false);
    KeMakeKernelRangeDiscardable(kernel_file, (size_t) __start_pageablekuser, (size_t) __end_pageablekuser, true);

    /* Each page that was made discardable has a reference of its own. */
    KeDerefObject(kernel_file);
}

/*
 * NOTE: 'fixed' is new. A fixed mapping carries a valid physical address from
 * birth, has no backing file, and must never be routed through the phys_page
 * dedup machinery. Previously KeAllocFixedMemory() produced an origin that the
 * fault handler could never satisfy, and it spun on 'goto retry' forever.
 */
/*
 * Makes the page at 'virt' that is loaded from the origin 'po'. This takes over the caller's
 * reference to 'po' (it is given back if there is no page made), so for an origin that is used 
 * by other pages too, take a reference for it first.
 */
static struct virt_page* KeCreateVirtPageOnOrigin(struct vas* vas, size_t virt, int flags,
                                                struct page_origin* po, bool fixed) {

    if ((!!(flags & VP_WRITE)) && (!!(flags & VP_EXEC))) {
        KeDerefObject(po);
        return NULL;
    }
    struct virt_page* vp = KeAllocVmmHeap(sizeof(struct virt_page));
    if (vp == NULL) {
        KeDerefObject(po);
        return NULL;
    }

    KeInitObject(vp, OBJ_PAGE_VIRT);

    vp->vas = vas;              /* back-pointer, deliberately unreferenced */
    vp->virt = virt;

    vp->executable = !!(flags & VP_EXEC);
    vp->write = !!(flags & VP_WRITE);
    vp->user = !!(flags & VP_USER);

    vp->accessed = 0;
    vp->busy = 0;
    vp->dirty = 0;
    vp->present = 0;
    vp->fixed = fixed;
    /*
     * A writable page of a file is the one kind where it matters that the kernel knows it has been written (a dirty
     * page can't be discarded: there is nowhere to put it). An anonymous page never is discarded, so the page table is
     * left to let it be written straight away, and it doesn't cost a fault to make it dirty.
     */
    vp->track_dirty = vp->write && !fixed && po->is_file;
    vp->origin = po;            /* aliases vp->phys - set one or the other */

    KeLockVas(vas);

    struct virt_page** slot = KeGetVirtualPageSlot(vas, virt, true);

    if (slot == NULL || *slot != NULL) {
        /* Unmappable address, out of heap, or something is already here. */
        KeUnlockVas(vas);
        KeDerefObject(vp);        /* KeCleanupVirtPage drops the origin for us */
        return NULL;
    }
    *slot = vp;
    KeUnlockVas(vas);
    return vp;
}

static struct virt_page* KeCreateVirtPage(struct vas* vas, size_t virt, int flags,
                                        struct file* file, size_t file_offset,
                                        const struct virt_loader* loader,
                                        size_t phys, bool fixed) {

    if ((!!(flags & VP_WRITE)) && (!!(flags & VP_EXEC))) {
        return NULL;
    }
    struct page_origin* po = KeCreatePageOrigin(file, file_offset, loader, phys, fixed);
    if (po == NULL) {
        return NULL;
    }
    return KeCreateVirtPageOnOrigin(vas, virt, flags, po, fixed);
}

/*
 * Rips 'count' pages starting at 'base' back out of the mapping tables. Only
 * safe on pages that have never been mapped in - i.e. the partial-failure
 * unwind below. A real unmap path has to evict from the phys_page first.
 */
static void KeUnwindVirtPages(struct vas* vas, size_t base, size_t count) {
    KeLockVas(vas);
    for (size_t i = 0; i < count; ++i) {
        struct virt_page** slot = KeGetVirtualPageSlot(vas, base + i * PAGE_SIZE, false);
        if (slot == NULL || *slot == NULL) {
            continue;
        }
        struct virt_page* vp = *slot;
        assert(!vp->present && vp->busy == 0);
        *slot = NULL;
        KeDerefObject(vp);
    }
    KeUnlockVas(vas);
}

/*
 * The Alloc*Memory() family used to reserve 'bytes' of virtual space but only
 * ever create a single virt_page. Everything past the first page faulted into
 * a NULL lookup.
 */
static void* KeAllocMemoryRange(struct file* file, size_t file_offset, size_t phys,
                              size_t bytes, int flags,
                              const struct virt_loader* loader, bool fixed) {
    if (bytes == 0) {
        return NULL;
    }

    struct vas* vas = KeGetCurrentVas();
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;

    size_t base = KeAllocVirt(pages * PAGE_SIZE);
    if (base == 0) {
        return NULL;
    }

    for (size_t i = 0; i < pages; ++i) {
        struct virt_page* vp = KeCreateVirtPage(
            vas,
            base + i * PAGE_SIZE,
            flags,
            file,
            file != NULL ? file_offset + i * PAGE_SIZE : 0,
            loader,
            phys != 0 ? phys + i * PAGE_SIZE : 0,
            fixed
        );
        if (vp == NULL) {
            KeUnwindVirtPages(vas, base, i);
            KeFreeVirt(base, pages * PAGE_SIZE);
            return NULL;
        }
    }

    return (void*) base;
}

export void* KeAllocFixedMemory(size_t phys, size_t bytes, int flags) {
    return KeAllocMemoryRange(NULL, 0, phys, bytes, flags, NULL, true);
}

export void* KeAllocAnonMemory(size_t bytes, int flags) {
    return KeAllocMemoryRange(NULL, 0, 0, bytes, flags, NULL, false);
}

export void* KeAllocFileMemory(struct file* file, size_t file_offset, size_t bytes,
                             int flags, const struct virt_loader* loader) {
    return KeAllocMemoryRange(file, file_offset, 0, bytes, flags, loader, false);
}

/*
 * The pages of a file that are (or can become) the same in every address space that has them, such as
 * the code of a library. Every page that is mapped from an origin shares its frame, so the page has to be loaded 
 * the same way each time (as it is here, by 'loader', which every origin gets a copy of), and not be written to.
 * Page 'i' is from 'file_offset' + 'i' * PAGE_SIZE.
 *
 * Gives an array of 'pages' origins, each with a reference that is for the owner of the array: free with 
 * KeFreeFileOrigins(). NULL if there is no memory.
 */
export struct page_origin** KeCreateFileOrigins(struct file* file, size_t file_offset, size_t pages,
                                                const struct virt_loader* loader) {
    if (file == NULL || pages == 0) {
        return NULL;
    }
    struct page_origin** origins = AllocHeap(pages * sizeof(struct page_origin*));
    if (origins == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < pages; ++i) {
        origins[i] = KeCreatePageOrigin(file, file_offset + i * PAGE_SIZE, loader, 0, false);
        if (origins[i] == NULL) {
            KeFreeFileOrigins(origins, i);
            return NULL;
        }
    }
    return origins;
}

export void KeFreeFileOrigins(struct page_origin** origins, size_t pages) {
    if (origins == NULL) {
        return;
    }
    for (size_t i = 0; i < pages; ++i) {
        KeDerefObject(origins[i]);
    }
    FreeHeap(origins);
}

/*
 * Maps 'pages' pages in 'vas' at 'virt' (page aligned, and the caller has reserved the address space), from 
 * origins that are already there. The pages are loaded when they are used. Returns 0 or ENOMEM (and nothing is 
 * mapped), or EINVAL for something that is already mapped, or for the flags. 
 *
 * Unmap with KeUnmapMemoryAt().
 */
export int KeMapOriginsAt(struct vas* vas, size_t virt, struct page_origin** origins, size_t pages, int flags) {
    if ((virt & (PAGE_SIZE - 1)) != 0 || ((flags & VP_WRITE) && (flags & VP_EXEC))) {
        return EINVAL;
    }
    for (size_t i = 0; i < pages; ++i) {
        KeRefObject(origins[i]);
        struct virt_page* vp = KeCreateVirtPageOnOrigin(vas, virt + i * PAGE_SIZE, flags, origins[i], false);
        if (vp == NULL) {
            KeUnwindVirtPages(vas, virt, i);
            return ENOMEM;
        }
    }
    return 0;
}

/* 
 * The same, for pages of the file that are only this address space's, each with an origin of its own. 
 * As with KeAllocFileMemory(), the file is read in by 'loader' (or in the usual way if NULL), and what is
 * written to isn't written back.
 */
export int KeMapFileMemoryAt(struct vas* vas, size_t virt, struct file* file, size_t file_offset, size_t bytes,
                             int flags, const struct virt_loader* loader) {
    if (file == NULL || bytes == 0 || (virt & (PAGE_SIZE - 1)) != 0 || ((flags & VP_WRITE) && (flags & VP_EXEC))) {
        return EINVAL;
    }
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    for (size_t i = 0; i < pages; ++i) {
        struct virt_page* vp = KeCreateVirtPage(vas, virt + i * PAGE_SIZE, flags, file, file_offset + i * PAGE_SIZE, 
                                                loader, 0, false);
        if (vp == NULL) {
            KeUnwindVirtPages(vas, virt, i);
            return ENOMEM;
        }
    }
    return 0;
}

/* 
 * Takes away what KeMapOriginsAt() or KeMapFileMemoryAt() mapped (all of it, with the same size). Unlike KeFreeMemory(),
 * it works in any address space, and leaves the address space it was in to its owner.
 */
export void KeUnmapMemoryAt(struct vas* vas, size_t virt, size_t bytes) {
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    for (size_t i = 0; i < pages; ++i) {
        KeReleaseVirtPage(vas, virt + i * PAGE_SIZE);
    }
}

export bool KeIsVirtRangeUnmapped(struct vas* vas, size_t virt, size_t bytes) {
    bool free = true;
    KeLockVas(vas);
    for (size_t at = virt; free && at < virt + bytes; at += PAGE_SIZE) {
        struct virt_page** slot = KeGetVirtualPageSlot(vas, at, false);
        free = slot == NULL || *slot == NULL;
    }
    KeUnlockVas(vas);
    return free;
}

/*
 * A page of the kernel that usermode may run is in one of two places. One that is pageable (pageableuserexec) is made
 * discardable at boot, and has the origin that does that, which is what a user mapping has to use to be the same
 * frame, and to follow it when it goes and comes back. The rest are always there, and are mapped as they are, as a fixed
 * page (which the VMM never takes away, as it doesn't own the frame).
 */
export struct page_origin** KeCreateKernelAliasOrigins(size_t kvirt, size_t pages) {
    if (pages == 0 || (kvirt & (PAGE_SIZE - 1)) != 0 || kvirt < ARCH_KRNL_MAPPING_BASE) {
        return NULL;
    }
    struct page_origin** origins = AllocHeap(pages * sizeof(struct page_origin*));
    if (origins == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < pages; ++i) {
        size_t kva = kvirt + i * PAGE_SIZE;
        struct page_origin* po = NULL;
        if (kuser_origins != NULL && kva >= kuser_origins_virt && kva < kuser_origins_virt + kuser_origins_count * PAGE_SIZE) {
            po = kuser_origins[(kva - kuser_origins_virt) / PAGE_SIZE];
            if (po != NULL) {
                KeRefObject(po);
            }
        }
        if (po == NULL) {
            po = KeCreatePageOrigin(NULL, 0, NULL, kva - ARCH_KRNL_MAPPING_BASE, true);
        }
        if (po == NULL) {
            KeFreeFileOrigins(origins, i);
            return NULL;
        }
        origins[i] = po;
    }
    return origins;
}

static void KeSynchroniseVirt(struct virt_page* vp) {
    ArchSyncVirt(vp->vas, vp);
}

indirect static void KeCleanupPageOrigin(void* _po) {
    struct page_origin* po = _po;
    if (po->is_file) {
        KeDerefObject(po->file);
    }
    KeDestroyStaticMutex(&po->mtx);
    KeFreeVmmHeap(po);
}

indirect static void KeCleanupVas(void* _vas) {
    struct vas* vas = _vas;

    /*
     * TODO: actual cleanup.
     *
     * Whoever writes this: virt_pages hold a back-pointer to their vas with no
     * reference (deliberately - see vmm.h), so this cannot simply free the
     * tables. Every page has to be evicted from its phys_page (dropping the
     * phys_page's references to both the vas and the vp) BEFORE the mapping
     * tables go away, or KeSynchroniseVirt() will follow vp->vas into freed
     * memory. Also needs to free: both intermediate table levels, ->mappings,
     * ->lock, ->va, and the arch_data ArchInitVas() set up.
     */

    FreeHeap(vas);
}

indirect static void KeCleanupVirtPage(void* _vp) {
    struct virt_page* vp = _vp;

    /*
     * Reaching here while still registered on a phys_page would leave a
     * dangling pp->vp / chain entry. Nothing should ever deref us to zero in
     * that state - the phys_page holds a reference precisely to stop it.
     */
    assert(vp->busy == 0);

    if (!vp->present) {
        KeDerefObject(vp->origin);
    }
    KeFreeVmmHeap(vp);
}

pageable void KeInitVmm(void) {
    KeRegisterObjectType(OBJ_PAGE_ORIGIN, KeCleanupPageOrigin);
    KeRegisterObjectType(OBJ_VAS, KeCleanupVas);
    KeRegisterObjectType(OBJ_PAGE_VIRT, KeCleanupVirtPage);
    KeInitSpinlock(&vmm_heap_lock);
    InitHeapEx(&vmm_special_heap, VmmSpecialHeapGetMemory, NULL);
}


/* Caller must hold pp->lock. */
void KeCallOnVirtualUsers(struct phys_page* pp, void(*func)(struct phys_page*, struct virt_page*)) {
    if (pp->vp != NULL) {
        struct vas* vas = pp->vp->vas;      /* the pp's reference on the vp keeps it there */
        KeLockVas(vas);
        func(pp, pp->vp);
        KeUnlockVas(vas);
    }
    struct vas_chain* chain = pp->chain;
    while (chain != NULL) {
        KeLockVas(chain->vas);
        func(pp, chain->vp);
        KeUnlockVas(chain->vas);
        chain = chain->next;
    }
}


/*
 * The accessed/dirty bits have to be harvested HERE, while the PTE still
 * exists. KeSynchroniseVirt() below is what tears the mapping down, so anything
 * reading them afterwards (as the old UpdateLRUAndDirtyOnVirt did) was
 * sampling bits that had already been destroyed - the LRU was reading noise.
 */
indirect static void KeEnterCriticalVirt(struct phys_page* pp, struct virt_page* vp) {
    if (vp->busy++ == 0) {
        ArchReadVirtDirtyAndAccessed(vp);
        pp->dirty |= vp->dirty;
        if (vp->accessed) {
            pp->lru |= 0x8000;
        }
        vp->accessed = 0;
        KeSynchroniseVirt(vp);
    }
    assert(vp->busy != 0);      /* overflow */
}

indirect static void KeLeaveCriticalVirt(struct phys_page* pp, struct virt_page* vp) {
    (void) pp;
    assert(vp->busy > 0);       /* underflow - used to wrap silently at 2 bits */
    if (--vp->busy == 0) {
        KeSynchroniseVirt(vp);
    }
}

/* Don't go calling these willy-nilly! */
/* These prevent anyone else accessing the physical page while held. */
static void KeEnterPhysPageCriticalSection(struct phys_page* pp) {
    KeAcquireSpinlock(&pp->lock);
    KeCallOnVirtualUsers(pp, KeEnterCriticalVirt);      /* may have just harvested the dirty bit */
    KeUpdateDiscardableCount(pp);
}

static void KeLeavePhysPageCriticalSection(struct phys_page* pp) {
    /* Whatever the section did (mapped it, unmapped it, detached its origin) is settled by now. */
    KeUpdateDiscardableCount(pp);
    KeCallOnVirtualUsers(pp, KeLeaveCriticalVirt);
    KeReleaseSpinlock(&pp->lock);
}

#ifndef NDEBUG
bool KeDebugIsFrameDirty(size_t phys) {
    struct phys_page* pp = KeGetPhysPage(phys);
    KeEnterPhysPageCriticalSection(pp);
    bool dirty = pp->dirty;
    KeLeavePhysPageCriticalSection(pp);
    return dirty;
}
#endif

indirect static void KeDiscardVirt(struct phys_page* pp, struct virt_page* vp) {
    /* Clear 'present' first: it is what says which arm of the union is live. */
    vp->present = 0;
    vp->origin = pp->origin;
    KeRefObject(vp->origin);
    KeSynchroniseVirt(vp);
}

/*
 * Clock hand: resumes where the last reclaim stopped. Racy updates between
 * concurrent reclaimers are harmless - the worst case is both start at the
 * same page and the second blocks on pp->lock and then fails the recheck.
 */
static struct phys_page* clock_hand = NULL;

#define LRU_REFERENCED 0x8000

/*
 * Discards a physical page if possible. If so, it will return the phys_page
 * object, with the critical section already held. If not, it will return NULL.
 *
 * Second-chance clock: the accessed bit harvested by KeEnterCriticalVirt()
 * lands in LRU_REFERENCED. A referenced page has the bit cleared and is
 * skipped; an unreferenced one is the victim. Two full sweeps are enough to
 * either find a victim or conclude there isn't one.
 */
static struct phys_page* KeFindDiscardPage(void) {
    struct phys_page* curr = clock_hand != NULL ? clock_hand : KeGetFirstPhysPage();
    int wraps = 0;

    while (curr != NULL) {
        struct phys_page* pp = curr;

        curr = KeGetNextPhysPage(pp);
        if (curr == NULL) {
            curr = KeGetFirstPhysPage();
            if (++wraps > 2) {
                break;
            }
        }

        /* Cheap pre-filter under the lock, so we only unmap real candidates. */
        KeAcquireSpinlock(&pp->lock);
        bool candidate = pp->wired == 0 && pp->soft_pins == 0        /* (pinned by a thread: see KeHandlePageFault()) */
                      && pp->origin != NULL && pp->origin->is_file
                      && (pp->vp != NULL || pp->chain != NULL);
        KeReleaseSpinlock(&pp->lock);
        if (!candidate) {
            continue;
        }

        KeEnterPhysPageCriticalSection(pp);   /* harvests accessed/dirty */
        bool usable = KeIsPageDiscardable(pp) && pp->soft_pins == 0;      /* (it can have been pinned since the check above) */

        if (usable && !(pp->lru & LRU_REFERENCED)) {
            clock_hand = curr;
            return pp;                      /* still held, as KeDiscardPage expects */
        }

        if (usable) {
            pp->lru &= ~LRU_REFERENCED;     /* second chance */
        }
        KeLeavePhysPageCriticalSection(pp);
    }

    clock_hand = curr;
    return NULL;
}

/*
 * Caller must hold pp->lock and vas->lock.
 *
 * NOTE: the chain arm is currently unreachable. KeCreateVirtPage() always mints a
 * private page_origin, so origin -> phys is 1:1 and a frame never has more than
 * one virtual user. It only comes alive once there's an origin cache keyed on
 * (file, file_offset) - until then the vas_chain allocated per fault is pure
 * waste, but the code is kept live so it's correct the day sharing lands.
 */
static void KeRegisterVasAsPhysUser(struct phys_page* pp, struct vas* vas,
                                  struct virt_page* vp, struct vas_chain** link) {
    KeRefObject(vas);
    KeRefObject(vp);

    /*
     * This page didn't get marked busy when we walked the critical section, as
     * it wasn't in the chain until now. Increment this here so when we leave
     * the critical section (with us newly added) we don't underflow.
     */
    vp->busy++;

    if (pp->vp == NULL) {
        pp->vp = vp;
        return;                 /* 'link' is untouched; caller frees it */
    }

    (*link)->vas  = vas;
    (*link)->vp   = vp;
    (*link)->next = pp->chain;
    pp->chain = *link;
    *link = NULL;               /* consumed; caller must NOT free it */
}

/*
 * Establishes a fixed mapping (MMIO and friends). No phys_page involvement, no
 * demand loading, no discard. The origin is dead the moment this returns and is
 * allowed to hit refcount zero - nothing will ever need to re-derive the
 * physical address, because a fixed page is never taken away.
 */
static bool KeHandleFixedFault(struct vas* vas, size_t virt, struct page_origin* origin) {
    size_t fixed_phys = origin->phys;

    KeLockVas(vas);
    struct virt_page* vp = KeGetVirtualPageFromVirt(vas, virt);
    if (vp == NULL || vp->present || vp->origin != origin) {
        KeUnlockVas(vas);
        return false;           /* someone else got here first; retry */
    }

    KeDerefObject(vp->origin);    /* the vp's reference; ours still holds it up */
    vp->phys = fixed_phys;
    vp->present = 1;
    KeSynchroniseVirt(vp);
    KeUnlockVas(vas);
    return true;
}

/* TODO: Rename to KeVmmMapFrame... KeVmmUnmapFrame */

/*
 * Temporary kernel mapping of a physical frame, for loaders. Unlike
 * ArchGetTemporaryPage() this doesn't pin us to a CPU, so it is safe to block
 * (e.g. on file IO) while the mapping is held.
 */
export void* VmmMapFrame(size_t frame) {
    size_t virt = KeAllocVirt(PAGE_SIZE);
    if (virt == 0) {
        return NULL;
    }
    ArchMapKernelPageDirectly(frame, virt);
    return (void*) virt;
}

export void VmmUnmapFrame(void* virt) {
    ArchReleaseTemporaryPage((size_t) virt);
    KeFreeVirt((size_t) virt, PAGE_SIZE);
}

/*
 * The default reloader: zero the frame, then read one page from the file at
 * the origin's offset. Signature matches virt_loader::reload_func so custom
 * loaders can chain to it and then post-process the frame.
 */
int KeVmmDefaultReload(size_t frame, struct virt_loader* vr, struct page_origin* po) {
    (void) vr;

    void* virt = VmmMapFrame(frame);
    if (virt == NULL) {
        return ENOMEM;
    }

    /* Account for short reads (file size doesn't align to PAGE_SIZE). */
    memset(virt, 0, PAGE_SIZE);

    struct aio aio;
    struct transfer tr = KeCreateKernelTransfer(virt, PAGE_SIZE, po->file_offset, TRANSFER_READ);
    KeCreateIO(&aio, po->file, tr, NULL, NULL);
    int res = KeReadFile(&aio);
    if (res == 0) {
        res = KeWaitIO(&aio, TIMEOUT_INFINITE);
    }
    VmmUnmapFrame(virt);

    return res;
}

/* 
 * The loader for a page of the kernel that can be discarded: the page from the file, as it was after the kernel loaded.
 * `context_s` is where the page is.
 */
indirect static int KeKernelPageReload(size_t frame, struct virt_loader* vr, struct page_origin* po) {
    int res = KeVmmDefaultReload(frame, vr, po);
    if (res != 0) {
        return res;
    }
    uint8_t* page = VmmMapFrame(frame);
    if (page == NULL) {
        return ENOMEM;
    }
    ArchPatchKernelCode(page, vr->context_s, PAGE_SIZE);
    VmmUnmapFrame(page);
    return 0;
}

/* Only call on file origins. May block; called under origin->mtx. */
static int KeLoadOriginIntoFrame(struct page_origin* origin, size_t frame) {
    PROF(origin_b, origin->file_offset, origin->loader.reload_func != NULL);
    int res;
    if (origin->loader.reload_func != NULL) {
        res = origin->loader.reload_func(frame, &origin->loader, origin);
    } else {
        res = KeVmmDefaultReload(frame, &origin->loader, origin);
    }
    PROF(origin_e, origin->file_offset, res);
    return res;
}

/*
 * The frame has been detached from 'origin' and is about to be freed, but its
 * contents are still intact. The is_file check is load-bearing: anon origins
 * are allocated without the trailing file fields, so touching ->loader on one
 * would read off the end of the allocation.
 */
static void KeUnloadOriginFromFrame(struct page_origin* origin, size_t frame) {
    if (origin->is_file && origin->loader.unmap_func != NULL) {
        origin->loader.unmap_func(frame, &origin->loader, origin);
    }
}

/*
 * Direct reclaim: the faulting thread gives memory back itself, instead of waiting for the low memory message (which has to
 * go through the system message box, and be picked up by whoever is draining it, and that is a thread that can be busy,
 * or blocked, or not there at all).
 *
 * The fault handler is a safe place to discard pages. It is thread context, it has taken no spinlock of its own, and
 * discarding doesn't wait for anything (KeDiscardPage() only takes spinlocks, and an unmap_func isn't allowed to
 * block). The origin mutex that it holds is not one that the discarder takes, and it can't be the origin of the page that
 * is taken, as that has no frame yet. Only the discarding is done here and not all of KeReclaimMemory(): the callbacks and
 * the vnode purge take locks of the filesystem and others, and the thread that faults may be holding one of them (a fault
 * can come from anything that touches pageable code or data), so those stay with the low memory message.
 *
 * It does nothing when there is nothing it can discard (what the count behind KeGetFreeMemoryIfDiscarded() says), as finding
 * that out otherwise means a walk of the whole frame table.
 */
#define DIRECT_RECLAIM_PAGES_FAILED     32      /* when there was no frame at all */
#define DIRECT_RECLAIM_MAX_ROUNDS       8       /* so that two threads taking each other's frames can't go on for ever */

static size_t KeDirectReclaim(size_t max_pages) {
    size_t discarded = 0;
    while (discarded < max_pages && KeGetFreeMemoryIfDiscarded() > KeGetFreeMemory() && KeDiscardPage() != NULL) {
        ++discarded;
    }
    return discarded;
}

/*
 * Getting an instruction through.
 *
 * An x86 instruction that faults is not carried on from there but run again from the start, and it needs all of its
 * pages at the same moment: its own bytes (which can be in two pages), and a memory operand (two, when it straddles
 * a boundary), and a REP MOVS/CMPS has two of those, a source and a destination (ARCH_WORST_CASE_MAX_PAGES_TO_PROGRESS_INSTR).
 * With little memory left, the fault for the next of those pages can take the frame of one that an earlier fault of the
 * same instruction brought in, and the instruction (or two threads, each taking the other's) goes round for ever.
 *
 * So each thread pins the frames that it faults in while it retries the same instruction (`instr`, from the same
 * EIP): pp->soft_pins, which KeFindDiscardPage() leaves alone. The pins go when the thread faults on another
 * instruction, when it sleeps (anywhere but in the fault handler, which sleeps while it waits for its disk read) and
 * when it ends. The frames that one instruction needs are then all there together when it has had its last fault.
 * A thread has room for the worst case, and past that the oldest pin is dropped.
 *
 * Only the frame is marked, not the thread that did it, so the evictor needs no way to find the threads (it goes
 * through the frames), and a frame that several threads pin is kept until all have let go.
 */

/* Takes pp->lock for itself. The pin count saturates, so one that is dropped may not have been counted: see phys_page. */
static void KeUnpinFrame(struct phys_page* pp) {
    KeAcquireSpinlock(&pp->lock);
    if (pp->soft_pins != 0) {
        --pp->soft_pins;
    }
    KeReleaseSpinlock(&pp->lock);
}

void KeReleaseThreadDiscardPins(struct thread* thr) {
    for (int i = 0; i < thr->num_pf_pins; ++i) {
        KeUnpinFrame(thr->pf_pins[i]);
    }
    thr->num_pf_pins = 0;
}

/* Makes room for one more pin. Called before pp->lock is taken for it: frames' locks are never held two at a time. */
static void KeMakeRoomForPin(struct thread* thr) {
    if (thr->num_pf_pins < ARCH_WORST_CASE_MAX_PAGES_TO_PROGRESS_INSTR) {
        return;
    }
    KeUnpinFrame(thr->pf_pins[0]);
    --thr->num_pf_pins;
    memmove(&thr->pf_pins[0], &thr->pf_pins[1], thr->num_pf_pins * sizeof(thr->pf_pins[0]));
}

/* Caller holds pp->lock, and has called KeMakeRoomForPin(). */
static void KePinFrameForThread(struct thread* thr, struct phys_page* pp) {
    for (int i = 0; i < thr->num_pf_pins; ++i) {
        if (thr->pf_pins[i] == pp) {
            return;                         /* this instruction has already got it */
        }
    }
    if (pp->soft_pins < 7) {
        ++pp->soft_pins;
    }
    thr->pf_pins[thr->num_pf_pins++] = pp;
}

/*
 * Whether the thread has now gone round and round the same cycle of faults: the last PF_LIVELOCK_CYCLES times round
 * of a cycle of up to PF_LIVELOCK_MAX_PERIOD faults, each of which is exactly like the one a cycle before it. A fault
 * that gets somewhere has something different from the one before it (the address, the instruction, or the registers
 * that REP and loops count in), so for the same ones to come round again is the state of the thread repeating, which
 * means that it will go on for ever. (Only some of them the same is not that: a loop that calls the same function
 * again with the same registers, and finds it paged out each time, is thrashing, but it is getting through.)
 *
 * That is not meant to happen at all with the pins above, so this is here to turn a hang into an error.
 */
#define PF_LIVELOCK_CYCLES      2
#define PF_LIVELOCK_MAX_PERIOD  ARCH_WORST_CASE_MAX_PAGES_TO_PROGRESS_INSTR
_Static_assert(NUM_PF_PROGRESS_HASHES >= PF_LIVELOCK_CYCLES * PF_LIVELOCK_MAX_PERIOD, "the fault history is too short for the longest cycle");

#ifndef NDEBUG
static bool KeDebugIsFaultLivelocked(struct thread* thr, uint64_t progress_hash) {
    uint32_t hash = (uint32_t) (progress_hash ^ (progress_hash >> 32));
    if (hash == 0) {
        hash = 1;                           /* 0 is an empty slot */
    }
    thr->pf_progress_hashes[thr->prog_hash_next_idx] = hash;
    thr->prog_hash_next_idx = (thr->prog_hash_next_idx + 1) % NUM_PF_PROGRESS_HASHES;
    thr->pf_hashes_used = true;

    /* recent(0) is the fault just now, recent(1) the one before it, and so on */
    #define recent(n) (thr->pf_progress_hashes[(thr->prog_hash_next_idx + NUM_PF_PROGRESS_HASHES - 1 - (n)) % NUM_PF_PROGRESS_HASHES])
    for (int period = 1; period <= PF_LIVELOCK_MAX_PERIOD; ++period) {
        bool repeats = true;
        for (int i = 0; i < (PF_LIVELOCK_CYCLES - 1) * period && repeats; ++i) {
            repeats = recent(i) == recent(i + period);
        }
        if (repeats) {
            return true;
        }
    }
    #undef recent
    return false;
}
#endif

static void KeHandlePageFaultInner(size_t virt, int fault_flags, uint64_t progress_hash, size_t instr) {
    struct vas* vas = KeGetCurrentVas();
    int retries = 0;
    int reclaim_rounds = 0;
    bool counted = false;

    /* Filling a page in can go through the filesystem, decompression or a relocation. */
    KeEnsureKernelStackCritical(2048);

retry:
    if (++retries > VMM_MAX_FAULT_RETRIES) {
        KePanic(PANIC_VMM_LIVELOCK);
    }

    KeLockVas(vas);

    /*
     * For lazy loading of global page tables, etc.
     */
    if (ArchTryHandleSpecialPageFault(virt)) {
        KeUnlockVas(vas);
        return;
    }

    struct virt_page* vp = KeGetVirtualPageFromVirt(vas, virt);
    if (vp == NULL) {
        KeUnlockVas(vas);
        /* TODO: depending on the cause/type, this could instead send SIGSEGV*/
        KePanic(PANIC_PAGE_FAULT_IN_NON_PAGED_AREA);
        //DeliverSegvOrPanic(virt, fault_flags);
        return;
    }

    if (vp->present) {
        if (vp->busy > 0) {
            /* Temporarily unmapped by someone's critical section. Back off and
             * let the instruction re-fault once they're done. */
            KeUnlockVas(vas);
            KeSchedule();
            return;
        }
        /*
         * Present and not busy. Either a stale TLB entry / another CPU already
         * serviced this (harmless, just return and re-execute), or it's a real
         * protection violation - a write to a read-only page, user touching a
         * kernel page, executing a no-execute page. The old code returned
         * unconditionally, which turned every permission fault into an infinite
         * fault loop.
         */
        bool violation = ((fault_flags & PF_WRITE) && !vp->write)
                      || ((fault_flags & PF_USER)  && !vp->user)
                      || ((fault_flags & PF_FETCH) && !vp->executable);
        if (!violation && (fault_flags & PF_WRITE) && vp->track_dirty && !vp->dirty) {
            /*
             * The first write to a page that is allowed to be written, but is read only in the page table until it has
             * been (see 'track_dirty'). This is where it becomes dirty: say so, and let the write through. The frame
             * learns it the next time it is looked at (KeEnterCriticalVirt()), and as that is under this lock, and a
             * write that comes after it waits for the page to be back (the 'busy' case above), a write can't be missed.
             *
             * Nothing else has to be told (other CPUs included): the page only ever goes from read only to writable, so
             * a stale entry on another CPU is one that faults, finds this has been done, and carries on. A page is never
             * made read only again while it is here - it can't be clean again without being thrown away.
             */
            vp->dirty = 1;
            KeSynchroniseVirt(vp);
            KeUnlockVas(vas);
            return;
        }
        KeUnlockVas(vas);
        if (violation) {
            /* TODO: depending on the cause/type, this could instead send SIGSEGV*/
            KePanic(PANIC_PAGE_FAULT_IN_NON_PAGED_AREA);
            //DeliverSegvOrPanic(virt, fault_flags);
        }
        return;
    }

    struct page_origin* origin = vp->origin;
    KeRefObject(origin);                      /* keep it alive across the unlock */

    /*
     * Whether the page is one that may be brought in from the memory that is kept back for that (see KeAllocPhysBypass()):
     * a page of a file that is mapped read only, which can never be anything but clean, so the frame that it takes is one that
     * the discarder can give back again. A page that can be written (.data, .bss, a stack, a heap) takes its frame from what
     * everything else does, as it keeps it, and a faulting thread that is serving such a read is still all bypass: that is
     * the thread's own state, see KeEnterMemoryBypass().
     */
    bool bypass_page_in = origin->is_file && !vp->write;
    KeUnlockVas(vas);

    /*
     * A fault that is going to be served (and not one of the above that just returns, which is not a thread going
     * round in circles). `instr` is 0 for the kernel faulting a page in for itself (KeWireVirtPage()), which is not
     * an instruction that is being retried.
     *
     * This is after the vas is unlocked: the pins take frames' locks, and the frame's lock is the outer one (see the
     * commit below, and KeDiscardPage()).
     */
    struct thread* thr = KeGetCurrentThread();
    if (thr != NULL && instr != 0 && !counted) {
        counted = true;                             /* once for each fault, however many times it goes round below */
        if (instr != thr->pf_instr) {
            KeReleaseThreadDiscardPins(thr);        /* on to another instruction: the last one is through */
            thr->pf_instr = instr;
        }

        (void) progress_hash;                       /* unused parameter on release*/
#ifndef NDEBUG
        if (KeDebugIsFaultLivelocked(thr, progress_hash)) {
            KeLogPrintf("Livelock: thread keeps faulting at EIP 0x%X on 0x%X\n", (unsigned) instr, (unsigned) virt);
            KeDerefObject(origin);
            int res = KeHardError(ENOMEM);
            if (res != 0) {
                /* TODO: kill the offending process instead of the machine. */
                KePanic(PANIC_OUT_OF_MEMORY);
            }

            /*
             * Otherwise, we can continue: it was told, and has had the chance to free something. Start the count
             * again so that it isn't the fault after this one that is the one that is called a livelock.
             */
            memset(thr->pf_progress_hashes, 0, sizeof(thr->pf_progress_hashes));
            goto retry;
        }
#endif
        KeMakeRoomForPin(thr);                      /* (for the frame that this fault ends in) */
    }

    if (origin->fixed) {
        bool ok = KeHandleFixedFault(vas, virt, origin);
        KeDerefObject(origin);
        if (!ok) {
            goto retry;
        }
        return;
    }

    size_t phys = origin->phys;             /* unlocked peek, rechecked below */

    if (phys == 0) {
        KeAcquireMutex(&origin->mtx, TIMEOUT_INFINITE);
        if (origin->phys == 0) {
            /*
             * The allocation makes room for itself when it has to (it discards a few pages when the free count is at the floor,
             * and takes from the part that is kept back if this is a page that is allowed to), see KeAllocPhys().
             */
            size_t frame;
            retry_enomem2:

            if (origin->is_file) {
                frame = bypass_page_in ? KeAllocPhysBypass() : KeAllocPhys();
            } else {
                frame = KeAllocZeroedPhys();
            }
            if (frame == 0 && ++reclaim_rounds <= DIRECT_RECLAIM_MAX_ROUNDS && KeDirectReclaim(DIRECT_RECLAIM_PAGES_FAILED) > 0) {
                goto retry_enomem2;
            }
            if (frame == 0) {
                KeLogPrintf("THE FRAME IS ZERO!\n");
                int res = KeHardError(ENOMEM);
                if (res == 0) {
                    goto retry_enomem2;
                }
                KeReleaseMutex(&origin->mtx);
                KeDerefObject(origin);
                /* TODO: kill the offending process instead of the machine. */
                KePanic(PANIC_OUT_OF_MEMORY);
            }

            /*
             * Fill the frame BEFORE publishing origin->phys. Nothing can reach
             * it until then, so this needs no frame lock and no other thread
             * can observe it half-initialised.
             *
             * File frames come from KeAllocPhys(), which does not zero, so the
             * loader (default or custom) must initialise the entire page.
             */
            if (origin->is_file) {
            retry_enomem1:
                if (bypass_page_in) {
                    KeEnterMemoryBypass();      /* the I/O for it (and whatever it makes a thread do) is part of it */
                }
                int res = KeLoadOriginIntoFrame(origin, frame);
                if (bypass_page_in) {
                    KeLeaveMemoryBypass();
                }
                if (res != 0) {
                    /* It isn't always memory: a disk that can't be read (EIO) comes out here as well. */
                    if (res == ENOMEM && ++reclaim_rounds <= DIRECT_RECLAIM_MAX_ROUNDS && KeDirectReclaim(DIRECT_RECLAIM_PAGES_FAILED) > 0) {
                        goto retry_enomem1;
                    }
                    KeLogPrintf("Couldn't load page 0x%X from its file (error %d)\n", (unsigned) virt, res);
                    int load_error = res;
                    res = KeHardError(load_error);
                    if (res == 0) {
                        goto retry_enomem1;
                    }
                    KeDerefPhys(frame);
                    KeReleaseMutex(&origin->mtx);
                    KeDerefObject(origin);
                    KePanic(load_error == ENOMEM ? PANIC_OUT_OF_MEMORY : PANIC_DRIVER_FAULT);  /* TODO: SIGBUS / kill process */
                }
            }

            struct phys_page* newpp = KeGetPhysPage(frame);
            KeAcquireSpinlock(&newpp->lock);
            assert(newpp->origin == NULL && newpp->vp == NULL && newpp->chain == NULL);
            newpp->origin = origin;
            KeRefObject(origin);
            newpp->dirty = 0;
            assert(newpp->wired == 0);      /* free frames have none of the VMM's state, see KeResetFrame() */
            newpp->lru = 0xFFFF;            /* fresh: don't reclaim immediately */
            KeUpdateDiscardableCount(newpp);
            KeReleaseSpinlock(&newpp->lock);

            origin->phys = frame;           /* publish last */
        }
        KeReleaseMutex(&origin->mtx);
        KeDerefObject(origin);
        goto retry;                         /* uniform re-entry through the dedup path */
    }

    /* Allocate while faulting is still permitted. */
    struct vas_chain* link = KeAllocVmmHeap(sizeof(struct vas_chain));
    if (link == NULL) {
        KeDerefObject(origin);
        KePanic(PANIC_OUT_OF_MEMORY);
    }

    struct phys_page* pp = KeGetPhysPage(phys);
    KeEnterPhysPageCriticalSection(pp);       /* phys outer - matches discard's order */
    if (pp->origin != origin) {
        KeLeavePhysPageCriticalSection(pp);
        KeFreeVmmHeap(link);
        KeDerefObject(origin);
        goto retry;
    }

    KeLockVas(vas);                           /* re-acquired inner, to commit */
    vp = KeGetVirtualPageFromVirt(vas, virt); /* revalidate - vas was unlocked */
    if (vp == NULL || vp->present || vp->origin != origin) {
        KeUnlockVas(vas);
        KeLeavePhysPageCriticalSection(pp);
        KeFreeVmmHeap(link);
        KeDerefObject(origin);
        goto retry;
    }

    /* vp->phys and vp->origin are shared in a UNION! */
    KeDerefObject(vp->origin);                /* the vp's ref; ours keeps it alive */

    vp->phys = phys;
    vp->present = 1;
    KeRegisterVasAsPhysUser(pp, vas, vp, &link);  /* under both locks - discard can't miss it */
    KeUnlockVas(vas);

    if (thr != NULL && instr != 0) {
        KePinFrameForThread(thr, pp);             /* pp->lock is held (see KeEnterPhysPageCriticalSection()) */
    }

    /*
     * Leaving takes our new user's busy count 1 -> 0, which is what actually
     * installs the PTE. The old --busy/Sync/++busy dance here only existed so
     * the handler could memcpy through vp->virt; the frame is already populated
     * by the time we get here now.
     */
    KeLeavePhysPageCriticalSection(pp);

    KeDerefObject(origin);
    if (link != NULL) {
        KeFreeVmmHeap(link);
    }
}

/*
 * `instr` is where the instruction that faulted is (its EIP), as what says whether it is another try at the same one,
 * and `progress_hash` is that and everything else that has to be the same for it to be the same fault again: see
 * KeDebugIsFaultLivelocked(). Both are per the architecture. instr == 0 is for a fault that no instruction is waiting for.
 */
void KeHandlePageFault(size_t virt, int fault_flags, uint64_t progress_hash, size_t instr) {
    struct thread* thr = KeGetCurrentThread();
    if (thr != NULL) {
        ++thr->pf_depth;        /* so that sleeping in here (for the disk) doesn't let the pins go: see KeBlockThread() */
    }
    KeHandlePageFaultInner(virt, fault_flags, progress_hash, instr);
    if (thr != NULL) {
        --thr->pf_depth;
    }
}

/*
 * Puts a frame's VMM state back to what a free frame has, so that whoever KeAllocPhys() gives it to next (the VMM
 * or anyone else) finds it clean. The caller holds pp->lock and has already dealt with what the state pointed at,
 * and goes on to drop its reference with KeDerefPhys() - this does not, as the frame can have other holders.
 */
static void KeResetFrame(struct phys_page* pp) {
    assert(pp->wired == 0);             /* the VMM doesn't give up a frame that's wired */
    pp->vp = NULL;
    pp->chain = NULL;
    pp->origin = NULL;
    pp->dirty = 0;                      /* or it would come back permanently unreclaimable: FindDiscardPage() wants !dirty */
    pp->wired = 0;
    pp->soft_pins = 0;                  /* a pin that a thread still has on it is lost, which is harmless: see KeUnpinFrame() */
    pp->lru = 0;
    KeUpdateDiscardableCount(pp);       /* now has no origin, so it stops being counted */
}

struct phys_page* KeDiscardPage(void) {
    struct phys_page* pp = KeFindDiscardPage();
    if (pp == NULL) {
        return NULL;
    }
    KeLogPrintf("Found a page to discard! 0x%X\n", KeGetPhysAddr(pp));

    /*
     * Unmap first, THEN detach. While origin->phys still points here, a
     * concurrent faulter that sees present == 0 will come to KeGetPhysPage(),
     * block on our spinlock, and find pp->origin == NULL when it gets in - so
     * it retries cleanly. Clearing origin->phys up front (as before) opened a
     * window where a faulter could allocate a replacement frame while the old
     * one was still mapped.
     */
    KeCallOnVirtualUsers(pp, KeDiscardVirt);

    assert(pp->origin->phys == KeGetPhysAddr(pp));
    pp->origin->phys = 0;

    KeCallOnVirtualUsers(pp, KeLeaveCriticalVirt);  /* busy--/re-sync, list intact */

    if (pp->vp != NULL) {
        KeDerefObject(pp->vp->vas);
        KeDerefObject(pp->vp);
    }
    pp->vp = NULL;

    struct vas_chain* curr = pp->chain;
    while (curr != NULL) {
        KeDerefObject(curr->vas);
        KeDerefObject(curr->vp);
        struct vas_chain* next = curr->next;
        KeFreeVmmHeap(curr);
        curr = next;
    }

    /* pp->lock (a spinlock) is held here, so an unmap_func must not block. */
    KeUnloadOriginFromFrame(pp->origin, KeGetPhysAddr(pp));

    KeDerefObject(pp->origin);
    KeResetFrame(pp);
    KeDerefPhys(KeGetPhysAddr(pp));     /* the VMM's reference; the frame is free unless someone else holds it too */
    KeReleaseSpinlock(&pp->lock);
    return pp;
}

void KeZeroPhysPage(size_t phys) {
    size_t r = ArchLockToCpu();
    size_t virt = ArchGetTemporaryPage(phys);
    memset((void*) virt, 0, PAGE_SIZE);
    ArchReleaseTemporaryPage(virt);
    ArchUnlockFromCpu(r);
}

static struct vas_chain* KeUnregisterVasAsPhysUser(struct phys_page* pp, struct virt_page* vp) {
    if (pp->vp == vp) {
        struct vas_chain* node = pp->chain;
        if (node != NULL) {
            pp->chain = node->next;
            pp->vp = node->vp;
        } else {
            pp->vp = NULL;
        }
        return node;
    }

    struct vas_chain** link = &pp->chain;
    while (*link != NULL && (*link)->vp != vp) {
        link = &(*link)->next;
    }
    assert(*link != NULL);      /* present + matching phys => must be registered */
    struct vas_chain* node = *link;
    *link = node->next;
    return node;
}

static void KeReleaseVirtPage(struct vas* vas, size_t virt) {
    int retries = 0;

    while (true) {
        if (++retries > VMM_MAX_FAULT_RETRIES) {
            KePanic(PANIC_VMM_LIVELOCK);
        }

        KeLockVas(vas);
        struct virt_page** slot = KeGetVirtualPageSlot(vas, virt, false);
        struct virt_page* vp = (slot == NULL) ? NULL : *slot;

        /* Double free, or a ptr/size that doesn't match the allocation. */
        assert(vp != NULL);
        if (vp == NULL) {
            KeUnlockVas(vas);
            return;
        }

        if (!vp->present) {
            /*
             * vp->origin is the live union arm; KeCleanupVirtPage drops it.
             * busy may be nonzero if a KeDiscardPage() is mid-flight on this vp;
             * that's fine, the discarder's registration still holds its own
             * reference to the vp and only drops it after busy returns to 0.
             */
            *slot = NULL;
            KeUnlockVas(vas);
            KeDerefObject(vp);                /* the slot's reference */
            return;
        }

        if (vp->fixed) {
            /*
             * Fixed pages never touch a phys_page, so nobody else ever bumps
             * busy. Use it as a "treat as unmapped" marker to make the sync
             * tear the PTE down, then put it back to 0 for KeCleanupVirtPage's
             * assert. 'present' stays 1 on purpose: the fault handler already
             * dropped the origin reference, and KeCleanupVirtPage only derefs
             * vp->origin when !present (vp->origin aliases vp->phys here!).
             */
            assert(vp->busy == 0);
            vp->busy++;
            KeSynchroniseVirt(vp);
            vp->busy--;
            *slot = NULL;
            KeUnlockVas(vas);
            KeDerefObject(vp);                /* the slot's reference */
            return;
        }

        /*
         * Present, backed by a frame. We hold vas->lock but the lock order is
         * phys outer / vas inner, so drop it, take the phys_page, and
         * revalidate. The extra reference keeps the vp alive across the gap.
         */
        size_t phys = vp->phys;
        KeRefObject(vp);
        KeUnlockVas(vas);

        struct phys_page* pp = KeGetPhysPage(phys);
        KeEnterPhysPageCriticalSection(pp);
        KeLockVas(vas);

        slot = KeGetVirtualPageSlot(vas, virt, false);
        if (slot == NULL || *slot != vp || !vp->present || vp->phys != phys) {
            /* Discarded (or discarded and refaulted) while we were waiting. */
            KeUnlockVas(vas);
            KeLeavePhysPageCriticalSection(pp);
            KeDerefObject(vp);
            continue;
        }

        assert(pp->wired == 0);             /* freeing memory someone still has wired */
        assert(vp->busy == 1);              /* ours, from the Enter above */

        /*
         * Enter already harvested accessed/dirty into pp->dirty and unmapped
         * the PTE. Drop the vp from the tables and from the phys_page's user
         * list, and take back the busy count Enter gave it: Leave won't visit
         * it any more, and we deliberately do NOT sync - it must stay unmapped.
         */
        *slot = NULL;
        vp->busy--;
        struct vas_chain* node = KeUnregisterVasAsPhysUser(pp, vp);
        KeUnlockVas(vas);

        struct page_origin* dead_origin = NULL;
        if (pp->vp == NULL && pp->chain == NULL) {
            /*
             * Last user gone. Detach the frame from its origin while still
             * under pp->lock: a concurrent faulter peeking origin->phys will
             * either see 0, or see the old value, block on our lock, and then
             * fail its (pp->origin != origin) recheck. Either way it can't
             * map the frame.
             *
             * (Dirty file-backed contents are simply dropped: there is no
             * write-back path anywhere in the VMM yet. A loader's unmap_func
             * is the place to add one for its own pages.)
             */
            dead_origin = pp->origin;
            assert(dead_origin != NULL && dead_origin->phys == phys);
            dead_origin->phys = 0;
            pp->origin = NULL;
        }
        KeLeavePhysPageCriticalSection(pp);   /* re-syncs any remaining sharers */

        /* Everything below runs with no phys_page / vas lock held. */
        if (dead_origin != NULL) {
            /*
             * The frame is detached but not yet freed, so its contents are
             * still valid for the loader. A new fault on this origin may
             * already be loading a different frame concurrently.
             */
            KeUnloadOriginFromFrame(dead_origin, phys);
            KeAcquireSpinlock(&pp->lock);
            KeResetFrame(pp);
            KeReleaseSpinlock(&pp->lock);
            KeDerefPhys(phys);                /* the VMM's reference; the frame is free unless someone else holds it too */
            KeDerefObject(dead_origin);       /* the phys_page's reference */
        }
        if (node != NULL) {
            KeFreeVmmHeap(node);
        }
        KeDerefObject(vas);                   /* registration's vas reference */
        KeDerefObject(vp);                    /* registration's vp reference */
        KeDerefObject(vp);                    /* the slot's reference */
        KeDerefObject(vp);                    /* ours, taken above - frees the vp */
        return;
    }
}

/*
 * Wires one page: faults it in if needed, then bumps the wire count on its
 * frame under pp->lock. KeFindDiscardPage() rechecks 'wired' under that same
 * lock, so once the increment lands the frame can't be discarded.
 *
 * Fixed pages (MMIO etc.) are never discarded, so they only need faulting in.
 */
static int KeWireVirtPage(struct vas* vas, size_t virt) {
    int retries = 0;

    while (true) {
        if (++retries > VMM_MAX_FAULT_RETRIES) {
            KePanic(PANIC_VMM_LIVELOCK);
        }

        KeLockVas(vas);
        struct virt_page* vp = KeGetVirtualPageFromVirt(vas, virt);
        if (vp == NULL) {
            KeUnlockVas(vas);
            return EFAULT;
        }
        if (vp->present && vp->fixed) {
            KeUnlockVas(vas);
            return 0;
        }
        if (!vp->present || vp->busy > 0) {
            /* Not resident (load it) or mid-critical-section (this backs off
             * and yields). Either way, go round again afterwards. */
            KeUnlockVas(vas);
            KeHandlePageFault(virt, 0, virt ^ retries, 0);
            continue;
        }

        /* Present: phys outer / vas inner, so drop the vas lock, take the
         * frame, and revalidate - same dance as KeReleaseVirtPage(). */
        size_t phys = vp->phys;
        KeRefObject(vp);
        KeUnlockVas(vas);

        struct phys_page* pp = KeGetPhysPage(phys);
        KeAcquireSpinlock(&pp->lock);
        KeLockVas(vas);

        if (KeGetVirtualPageFromVirt(vas, virt) != vp || !vp->present || vp->phys != phys) {
            /* Discarded (or discarded and refaulted) while we were waiting. */
            KeUnlockVas(vas);
            KeReleaseSpinlock(&pp->lock);
            KeDerefObject(vp);
            continue;
        }

        assert(pp->wired != 0xFFFF);        /* overflow */
        pp->wired++;
        KeUpdateDiscardableCount(pp);
        KeUnlockVas(vas);
        KeReleaseSpinlock(&pp->lock);
        KeDerefObject(vp);
        return 0;
    }
}

/*
 * Checks that every page overlapping [virt, virt + bytes) is mapped in the current VAS, is a user page, and (if
 * 'write') is writable. Pages that are mapped but not resident are fine: the copy will fault them in, which is
 * what the page fault handler is for.
 *
 * This is the page-permission half of validating a user pointer. The other half (the range being inside the user
 * area, and not wrapping) is done by the caller. Returns 0, or EFAULT.
 *
 * It does not stop the mapping being removed again before the caller uses it (a second thread of the same
 * process can do that), so the copy itself still has to survive a fault. See KeValidateCopy().
 */
export int KeCheckUserRange(size_t virt, size_t bytes, bool write) {
    if (bytes == 0) {
        return 0;
    }
    if (virt + bytes < virt) {
        return EFAULT;
    }

    struct vas* vas = KeGetCurrentVas();
    size_t first = virt / PAGE_SIZE;
    size_t last  = (virt + bytes - 1) / PAGE_SIZE;
    int result = 0;

    KeLockVas(vas);
    for (size_t pg = first; pg <= last; ++pg) {
        struct virt_page* vp = KeGetVirtualPageFromVirt(vas, pg * PAGE_SIZE);
        if (vp == NULL || !vp->user || (write && !vp->write)) {
            result = EFAULT;
            break;
        }
    }
    KeUnlockVas(vas);
    return result;
}

/* The page must currently be wired by the caller, so it can't have moved. */
static void KeUnwireVirtPage(struct vas* vas, size_t virt) {
    KeLockVas(vas);
    struct virt_page* vp = KeGetVirtualPageFromVirt(vas, virt);
    assert(vp != NULL && vp->present);      /* unwire without a matching wire */
    if (vp == NULL || !vp->present || vp->fixed) {
        KeUnlockVas(vas);
        return;
    }
    size_t phys = vp->phys;
    KeUnlockVas(vas);

    struct phys_page* pp = KeGetPhysPage(phys);
    KeAcquireSpinlock(&pp->lock);
    assert(pp->wired > 0);                  /* underflow */
    if (pp->wired > 0) {
        pp->wired--;
    }
    KeUpdateDiscardableCount(pp);
    KeReleaseSpinlock(&pp->lock);
}

export int KeWireVirt(void* ptr, size_t bytes) {
    if (ptr == NULL || bytes == 0) {
        return EINVAL;
    }

    struct vas* vas = KeGetCurrentVas();
    size_t first = ((size_t) ptr) / PAGE_SIZE;
    size_t last  = (((size_t) ptr) + bytes - 1) / PAGE_SIZE;

    for (size_t pg = first; pg <= last; ++pg) {
        int res = KeWireVirtPage(vas, pg * PAGE_SIZE);
        if (res != 0) {
            for (size_t done = first; done < pg; ++done) {
                KeUnwireVirtPage(vas, done * PAGE_SIZE);
            }
            return res;
        }
    }
    return 0;
}

export void KeUnwireVirt(void* ptr, size_t bytes) {
    if (ptr == NULL || bytes == 0) {
        return;
    }

    struct vas* vas = KeGetCurrentVas();
    size_t first = ((size_t) ptr) / PAGE_SIZE;
    size_t last  = (((size_t) ptr) + bytes - 1) / PAGE_SIZE;

    for (size_t pg = first; pg <= last; ++pg) {
        KeUnwireVirtPage(vas, pg * PAGE_SIZE);
    }
}

/*
 * Frees a range returned by KeAllocAnonMemory(), KeAllocFixedMemory() or
 * KeAllocFileMemory(). 'bytes' must be exactly what was passed to the Alloc.
 *
 * Physical frames owned by anon/file pages are returned to the allocator;
 * frames behind fixed mappings are left alone. Dirty file pages are dropped,
 * not written back.
 */
export void KeFreeMemory(void* ptr, size_t bytes) {
    if (ptr == NULL || bytes == 0) {
        return;
    }

    size_t base = (size_t) ptr;
    assert(base % PAGE_SIZE == 0);

    struct vas* vas = KeGetCurrentVas();
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;

    for (size_t i = 0; i < pages; ++i) {
        KeReleaseVirtPage(vas, base + i * PAGE_SIZE);
    }

    KeFreeVirt(base, pages * PAGE_SIZE);
}
