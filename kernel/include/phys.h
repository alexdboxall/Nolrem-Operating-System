#pragma once

#include <stddef.h>
#include <arch.h>

struct boot_memory_entry;

/*
 * Two stages. KeInitPhys() runs before there is a VMM to ask for memory, so the table of frames it makes has to
 * fit in the part of memory that the boot code mapped (ARCH_KRNL_BOOT_MAPPED_BYTES, including the kernel), and that
 * is only enough to track so much RAM (a few hundred MB). It also keeps a copy of the table of RAM from the bootloader.
 *
 * KeReinitPhys() is called once the kernel's address space is up (and the first stage has given it frames to use).
 * It picks up where the first left off: it maps more memory straight after the end of the frame table, and
 * puts the rest of the RAM into it, up to the most that a size_t can address. It has to be called before the pageable
 * parts of the kernel are discarded. Anything beyond that is counted in KeGetInstalledMemory(), but is never used.
 */
void KeInitPhys(struct boot_memory_entry* table, size_t count);
void KeReinitPhys(void);

struct phys_page;

/*
 * Physical frames are reference counted, by a count of their own (not the object manager's) that lives in
 * the frame's phys_page. Anything is welcome to allocate frames and manage them itself (the VMM does for
 * the pages it hands out, but the page table allocator, drivers' DMA buffers, kernel stacks and so on
 * go straight to this).
 *
 *  - KeAllocPhys():  returns the address of a free frame with one reference (the caller's), or 0 if there
 *                    is none to spare (see 'The floor', below). The contents are NOT cleared.
 *  - KeRefPhys():    adds a reference to a frame that is currently allocated.
 *  - KeDerefPhys():  drops one. The frame goes back to the free pool when the last one goes.
 *
 * The count is atomic and nothing here takes a lock, so all three can be called from anywhere, including
 * with a phys_page's spinlock held. Referencing or dereferencing a frame that is free is a bug (asserted).
 *
 * There's no 'pinned' here: whether a frame is allowed to be taken back while something is using it is up
 * to its owner. The VMM's version of it is struct phys_page's 'wired' count, and the VMM simply doesn't
 * drop its reference to a frame while it is wired.
 */
size_t KeAllocPhys(void);
size_t KeAllocPhysContiguous(size_t min_addr, size_t max_addr, size_t num_bytes,
                                    size_t start_alignment, size_t no_cross_boundary);

/* Gives back a block from KeAllocPhysContiguous(), with the same number of bytes that it was asked for. */
void KeDerefPhysContiguous(size_t phys, size_t num_bytes);
void KeRefPhys(size_t phys);
void KeDerefPhys(size_t phys);

/* Like KeAllocPhys(), but the frame is zeroed. A few are kept ready, so this is usually quick. */
size_t KeAllocZeroedPhys(void);

/*
 * The floor.
 *
 * KeAllocPhys() and KeAllocZeroedPhys() are for everything that can be told 'no': they won't take the frames that are kept
 * for what has to work for memory to be given back. Once there are LOW_MEM_THRESHOLD (phys.c) frames free or fewer, the
 * allocation first discards a few pages (if it is in a thread that can wait, and not holding a spinlock: otherwise it
 * only looks at the count), and if that leaves the count above the floor it takes a frame, and if not it returns 0. The
 * caller must be ready for that: a thread, a mutex or a stack that can't be made is a failure to return, not a panic.
 *
 * The 'bypass' class is allowed below that, down to CRITICAL_THRESHOLD, and is for what is done to read a clean page of a
 * file back in: the fault handler's own frame for the page, the page tables and the heap that the VMM keeps for itself, and
 * everything that the I/O for the read allocates, wherever it is done. Only that, as a frame that it takes is back in the
 * pool whenever its page is discarded. Below that is the 'emergency' class, for the hard error that tells the user (see
 * KeHardError()), and the last few frames of all are not given out, but to a panic.
 *
 *  - KeAllocPhysBypass(), KeAllocZeroedPhysBypass(): the same, for the bypass class.
 *  - KeEnterMemoryBypass(), KeLeaveMemoryBypass(): for the current thread, makes everything that it allocates (frames, and
 *      so heap, stack pages, and the faults that take them) the bypass class until the matching Leave. They nest. This is
 *      for a thread that is working on a read of a page, and so the worker threads of a filesystem or a disk start it
 *      when a request has AIO_FLAG_ON_CRITICAL_PAGING_PATH (aio.h), and end it when they are done with the request.
 *  - KeEnterMemoryEmergency(), KeLeaveMemoryEmergency(): the same for the emergency class.
 *  - KeIsMemoryBypassActive(): whether the current thread is in either.
 */
size_t KeAllocPhysBypass(void);
size_t KeAllocZeroedPhysBypass(void);
void KeEnterMemoryBypass(void);
void KeLeaveMemoryBypass(void);
void KeEnterMemoryEmergency(void);
void KeLeaveMemoryEmergency(void);
bool KeIsMemoryBypassActive(void);

/* A panic is about to be shown: from now on any frame that is left may be taken. */
void KeNoteSystemPanicking(void);

/* Offers a zeroed frame (that the caller holds the only reference to) to the pool of ready ones. True if taken. */
bool KeProvideZeroedPhys(size_t phys);

/* The entry for the frame that starts at this physical address, or for this frame number (the address / PAGE_SIZE). */
struct phys_page* KeGetPhysPage(size_t addr);
struct phys_page* KeGetPhysPageFromIndex(size_t index);
size_t KeGetPhysAddr(struct phys_page* pp);
struct phys_page* KeGetFirstPhysPage(void);
struct phys_page* KeGetNextPhysPage(struct phys_page* pp);

/*
 * Total and free, in bytes, of the RAM that the kernel is able to use: that is all that the firmware said is RAM and
 * that has an address that fits in a size_t (the frame table has an entry for every frame of it). It can never
 * wrap, because it is the memory in a 32 bit address space less frame 0.
 */
size_t KeGetTotalMemory(void);
size_t KeGetFreeMemory(void);

/*
 * All the RAM that the firmware listed, wherever it is, even where the kernel can't make use of it (above the
 * most that a size_t addresses). So it can be more than KeGetTotalMemory(), and needs 64 bits.
 */
uint64_t KeGetInstalledMemory(void);

/*
 * How much would be free if every page KeDiscardPage() is able to discard were
 * discarded right now: KeGetFreeMemory() plus the discardable pages. Constant time.
 * It is an estimate, and can only be too high, never too low: a page written through its
 * mapping looks clean until the next time the VMM looks at it (see phys.c).
 */
size_t KeGetFreeMemoryIfDiscarded(void);

/* Whether KeDiscardPage() is able to discard the page (file backed, mapped, not wired, not dirty). Hold pp->lock. */
bool KeIsPageDiscardable(const struct phys_page* pp);

/*
 * Keeps the count behind KeGetFreeMemoryIfDiscarded() right. Call it, with pp->lock held, after
 * anything that can change whether the page is discardable: its wire count, its dirty flag, its
 * origin, or whether anything maps it. (vmm.c does this at the end of every such change.)
 */
void KeUpdateDiscardableCount(struct phys_page* pp);
/*
 * Debug: checks every frame's entry against the RAM table from the bootloader, to see that exactly the frames that
 * are RAM are there, that all the RAM that a size_t can address is in the frame table, and that the totals add up.
 * Logs what it finds, and returns false if anything is wrong.
 */
bool KeDebugVerifyPhysTable(void);       /* (debug builds only) */

bool KeIsMemoryRunningLow(void);      /* start thinking about tossing caches */
bool KeIsMemoryLow(void);             /* at the floor: discarding now, toss everything possible */
bool KeIsOutOfMemory(void);         /* stop servicing any user allocs: the free frames and the ones that could be discarded are under the floor */
