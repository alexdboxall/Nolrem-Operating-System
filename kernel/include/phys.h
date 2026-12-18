#pragma once

#include <stddef.h>
#include <arch.h>

struct boot_memory_entry;

void KeInitPhys(struct boot_memory_entry* table, size_t count);

struct phys_page;

/*
 * Physical frames are reference counted, by a count of their own (not the object manager's) that lives in
 * the frame's phys_page. Anything is welcome to allocate frames and manage them itself (the VMM does for
 * the pages it hands out, but the page table allocator, drivers' DMA buffers, kernel stacks and so on
 * go straight to this).
 *
 *  - KeAllocPhys():  returns the address of a free frame with one reference (the caller's), or 0 if there
 *                    is none. The contents are NOT cleared.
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
void KeRefPhys(size_t phys);
void KeDerefPhys(size_t phys);

/* Like KeAllocPhys(), but the frame is zeroed. A few are kept ready, so this is usually quick. */
size_t KeAllocZeroedPhys(void);

/* Offers a zeroed frame (that the caller holds the only reference to) to the pool of ready ones. True if taken. */
bool KeProvideZeroedPhys(size_t phys);

struct phys_page* KeGetPhysPage(size_t addr);
size_t KeGetPhysAddr(struct phys_page* pp);
struct phys_page* KeGetFirstPhysPage(void);
struct phys_page* KeGetNextPhysPage(struct phys_page* pp);

size_t KeGetTotalMemory(void);
size_t KeGetFreeMemory(void);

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

/* Debug: re-derives the count from every page and checks it against the running one. False means a missed update. */
bool KeVerifyDiscardableCount(void);

bool KeIsMemoryRunningLow(void);      /* start thinking about tossing caches */
bool KeIsMemoryLow(void);             /* discarding now, toss everything possible */
bool KeIsOutOfMemory(void);         /* stop servicing any user allocs */
