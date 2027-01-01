#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <obj.h>
#include <spinlock.h>
#include <sys/types.h>
#include <allocvirt.h>
#include <mutex.h>
#include <cpz.h>

#define PF_PRESENT  1   /* protection violation, rather than a missing page */
#define PF_WRITE    2   /* the access was a write */
#define PF_USER     4   /* the access came from user mode */
#define PF_FETCH    8   /* the access was an instruction fetch */
struct file;
struct mutex;
struct page_origin;

/*
 * Custom loader for a file-backed page. A copy is stored by value in every
 * page_origin created by KeAllocFileMemory(), so the caller keeps no ownership
 * obligations over the struct itself. Callbacks should treat it as read-only:
 * they can run concurrently for the same origin on different frames.
 *
 * reload_func: Populate 'frame' with the page's contents. REPLACES the default
 *              file read; call VmmDefaultReload() first if you just want to
 *              post-process (e.g. relocate) what the file holds. The frame is
 *              NOT pre-zeroed - the whole page must be initialised. Runs under
 *              po->mtx and may block. Return 0 on success, errno otherwise.
 * unmap_func:  Called once the frame has been detached from its origin and is
 *              about to be freed, with the frame contents still intact. Runs
 *              with no VMM locks held when the page is released via
 *              KeFreeMemory(), but under the phys_page spinlock when reclaimed
 *              by KeDiscardPage() - it must not block in that case. Its return
 *              value is currently ignored.
 *
 * Either may be NULL (default read / nothing). Only meaningful for file pages.
 */
struct virt_loader {
    int (*reload_func)(size_t frame, struct virt_loader* vr, struct page_origin* po);
    int (*unmap_func)(size_t frame, struct virt_loader* vr, struct page_origin* po);
    size_t context_s;
    void* context_p;
};

/* TODO: could look into having this only allocate the first half for non-file
 * origins, and it allocating the whole lot on file pages - metadata reduction!*/
struct page_origin {
    struct obj_header hdr;
    uint8_t fixed       : 1;
    uint8_t is_file     : 1;
    struct mutex mtx;
    size_t phys;

    /* Only stored if it's a file-backed page. */
    struct file* file;
    size_t file_offset;
    struct virt_loader loader;
};

#define SIZEOF_PAGE_ORIGIN_ANON  (offsetof(struct page_origin, file))
#define SIZEOF_PAGE_ORIGIN_FILE  (sizeof(struct page_origin))

struct vas_chain {
    struct vas* vas;
    struct virt_page* vp;
    struct vas_chain* next;
};

struct virt_page {
    /* 
    IF PRESENT = 1 AND BUSY = 0
        Then it is present, and at PHYS
    IF PRESENT = 1 AND BUSY = 1
        Then it is TEMPORARILY non-present, as it's being exclusively held.
        It is still at 'phys' technically, but unreachable by us. Need to 
        yield and try again later.
    IF PRESENT = 0
        Then it's not here at all.
        See 'ORIGIN' for how to load it back in.
    */
    struct obj_header hdr;
    struct vas* vas;
    size_t virt;
    union {
        size_t phys;
        struct page_origin* origin;
    };
    uint8_t present  : 1;    /* nonwithstanding 'busy' */
    uint8_t write    : 1;
    uint8_t user     : 1;
    uint8_t accessed : 1;
    /*
     * Written to through this mapping, as far as the kernel has seen. For a page with 'track_dirty' that is exact: the
     * page table says read only until the first write (which faults, see KeHandlePageFault()), and this is what it
     * sets. It is never cleared while the page is resident. For any other page it is what the CPU's own dirty bit said
     * the last time it was looked at (see ArchReadVirtDirtyAndAccessed()).
     */
    uint8_t dirty    : 1;
    uint8_t executable : 1;
    uint8_t fixed    : 1;
    /*
     * 'write' is what the mapping allows, but the page table only lets it be written once 'dirty' is set: a write to a
     * clean page faults first, so it is the kernel that says the page is dirty, and not a bit that the CPU sets whenever
     * it likes (and another CPU can set again after it has been read). Only for writable pages that come from a file, as
     * they are the only ones where clean or dirty matters (see KeIsPageDiscardable()).
     */
    uint8_t track_dirty : 1;
    uint8_t busy;
} __attribute__((packed));
_Static_assert(sizeof(struct virt_page) == sizeof(struct obj_header) + sizeof(struct vas*) + 2 * sizeof(size_t) + 2,
               "the flags of a virt_page must stay in one byte");

/*
 * One per physical frame, 20 bytes (the table of them has to fit in the identity mapped part of memory, so every
 * byte here is RAM the system can't track).
 *
 * The physical memory manager (phys.c) owns 'refs', which is how many things hold the frame (0 is free), and
 * 'exists'. Everything else is the VMM's, and only means anything for a frame the VMM has taken for itself: a
 * free frame, or one that belongs to a driver, the page table allocator, a kernel stack, etc, has all of them
 * zero. The VMM puts them back to zero before it drops its reference to a frame (KeResetFrame() in vmm.c).
 */
struct phys_page {
    struct page_origin* origin;
    /*
     * The first virtual page that maps this frame, or NULL if none does (see also 'chain', for the others). Its vas is
     * vp->vas. This holds a reference on the vp and on that vas.
     */
    struct virt_page* vp;
    struct vas_chain* chain;
    uint16_t lru;
    /*
     * Wire COUNT: nonzero prevents the page being discarded (and being freed
     * via KeFreeMemory - that asserts). A count rather than a flag so
     * independent users can wire the same frame. Protected by 'lock'.
     * Doesn't fault anything in; see KeWireVirt() for that.
     *
     * This is the VMM's idea of 'locked in memory', and nothing to do with the reference count: the VMM
     * just doesn't drop its reference to a frame that's wired.
     */
    uint16_t wired;
    _Atomic uint16_t refs;                /* phys.c: references to the frame. 0 = free. Atomic, takes no lock. */
    struct spinlock lock;                 /* protects the VMM's fields */
    uint8_t exists : 1;                   /* phys.c: there's actually RAM here (set once at boot, never changes) */
    uint8_t dirty  : 1;                   /* collected from the mappings' 'dirty' in a critical section; never cleared while the frame is in use */
    uint8_t discardable_counted : 1;      /* whether this page is in the discardable count (see KeUpdateDiscardableCount) */
    /*
     * How many threads have this frame pinned to get an instruction through (see KeHandlePageFault()): while there
     * are any, it isn't discarded. Not a wire count: the pin is for a few faults, and goes when the thread moves on
     * or sleeps. Protected by 'lock'. It saturates at 7, after which a pin or two can be lost, which only ever makes
     * a frame discardable again too soon, and that is what happened before there were pins.
     */
    uint8_t soft_pins : 3;
};
_Static_assert(sizeof(void*) != 4 || sizeof(struct phys_page) == 20, "struct phys_page grew: this shrinks how much RAM the kernel can track");


#define MAPPINGS_PER_LEVEL  128

struct vas {
    struct obj_header hdr;
    void* arch_data;
    struct virt_page**** mappings;
    struct mutex* lock;
    struct virt_arena* va;
};

#define VP_WRITE    1
#define VP_USER     2
#define VP_EXEC     4

void KeInitVmm(void);

/*
 * Whether the frame at 'phys' is dirty, with what the mappings of it say gathered in first (the way the reclaimer sees
 * it). It is only there in debug builds, for the tests.
 */
bool KeDebugIsFrameDirty(size_t phys);

/* The lock on the page tables of an address space, for what looks at them (KeGetVirtualPageFromVirt()). */
void KeLockVas(struct vas* vas);
void KeUnlockVas(struct vas* vas);

struct vas* KeCreateVas(void);
void KeCreateInitialVas(void);

void* KeAllocAnonMemory(size_t bytes, int flags);
void* KeAllocFixedMemory(size_t phys, size_t bytes, int flags);
/* 'loader' may be NULL (plain demand-load from the file); it is copied. */
void* KeAllocFileMemory(struct file* file, size_t file_offset, size_t bytes,
                      int flags, const struct virt_loader* loader);
void* KeAllocCompressedFileMemory(struct cpz_image* image, size_t offset, size_t bytes, int flags);
void KeFreeMemory(void* ptr, size_t bytes);

/*
 * Mapping at an address that the caller already owns (e.g. from KeAllocVirtEx()), for things that
 * are put together page by page, like modules. They work on any address space, not just the current one.
 *
 *  - KeCreateFileOrigins() / KeFreeFileOrigins(): the origins of 'pages' pages of a file, to be shared
 *    by every address space that maps them with KeMapOriginsAt(). All of them get a copy of 'loader'.
 *    This is for pages that are the same everywhere (not written to), as each is loaded once.
 *  - KeMapFileMemoryAt(): pages of a file that are this address space's own (each with an origin of its own).
 *  - KeUnmapMemoryAt(): takes either away again (the same range that was mapped).
 */
struct page_origin** KeCreateFileOrigins(struct file* file, size_t file_offset, size_t pages,
                                         const struct virt_loader* loader);
void KeFreeFileOrigins(struct page_origin** origins, size_t pages);
int  KeMapOriginsAt(struct vas* vas, size_t virt, struct page_origin** origins, size_t pages, int flags);
int  KeMapFileMemoryAt(struct vas* vas, size_t virt, struct file* file, size_t file_offset, size_t bytes,
                       int flags, const struct virt_loader* loader);
void KeUnmapMemoryAt(struct vas* vas, size_t virt, size_t bytes);

/*
 * Whether nothing is mapped in [virt, virt + bytes) of `vas`. For where an address space isn't being allocated from
 * (e.g. the one that programs are loaded into), so nothing has reserved the range.
 */
bool KeIsVirtRangeUnmapped(struct vas* vas, size_t virt, size_t bytes);

/*
 * The origins to map, with KeMapOriginsAt() and VP_USER, to give usermode the 'userexec' pages of the kernel (the pages
 * of it that start at `kvirt`, which has to be in the part of its image that is made of them). They are the origins of the
 * frames that the kernel itself uses, so it is the same memory, and when the kernel lets go of a pageable one that is
 * let go of for the user mappings too. Free with KeFreeFileOrigins(). NULL if there is no memory.
 */
struct page_origin** KeCreateKernelAliasOrigins(size_t kvirt, size_t pages);

/*
 * Faults in every page overlapping [ptr, ptr + bytes) in the current VAS and
 * pins them in physical memory, so KeDiscardPage() can't take them, until the
 * matching KeUnwireVirt(). Calls nest (it's a count). Returns 0, or an errno
 * (and leaves nothing wired) if part of the range isn't mapped.
 *
 * May block and take page faults, so call it with no spinlocks held. Wire
 * only what you need and unwire promptly: wired pages are unreclaimable.
 * Pass KeUnwireVirt() exactly the range given to KeWireVirt().
 */
int  KeWireVirt(void* ptr, size_t bytes);
void KeUnwireVirt(void* ptr, size_t bytes);

/*
 * Whether every page of [virt, virt + bytes) in the current VAS is mapped as a user page (and writable, if 'write').
 * Returns 0 or EFAULT. Doesn't fault anything in, and the mapping can still change afterwards. Takes the VAS lock,
 * so it may block.
 */
int  KeCheckUserRange(size_t virt, size_t bytes, bool write);

/* Helpers for use inside custom loaders. */
int   VmmDefaultReload(size_t frame, struct virt_loader* vr, struct page_origin* po);
void* VmmMapFrame(size_t frame);        /* temporary kernel mapping, NULL on failure */
void  VmmUnmapFrame(void* virt);

struct thread;
void KeHandlePageFault(size_t virt, int reason, uint64_t progress_hash, size_t instr);
void KeReleaseThreadDiscardPins(struct thread* thr);
struct vas* KeGetKernelVas(void);
struct vas* KeGetCurrentVas(void); 

void KeZeroPhysPage(size_t phys);

struct phys_page* KeDiscardPage(void);

void KeMarkPageableSegmentsDiscardable(void);

struct virt_page* KeGetVirtualPageFromVirt(struct vas* vas, size_t virt);

void* KeAllocVmmHeap(size_t bytes);
void KeFreeVmmHeap(void* ptr);
