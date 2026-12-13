#pragma once

#include <stddef.h>
#include <stdbool.h>

/*
 * Kernel stacks.
 *
 * A stack's address range is reserved all at once, but only the part of it that is in use has memory behind it. The 
 * mapped part is always the top of the stack down to some lowest page, with no gaps. That part is grown by
 * KeEnsureKernelStack() and shrunk by KeTrimKernelStack() (thread.h), which do it with calls to this.
 *
 * These pages are not known to the VMM: no virt_page, no origin, and no page fault will fill them in. An x86 fault
 * in kernel mode pushes its frame at the stack pointer, so one taken with the stack pointer in an unmapped page
 * can't be handled at all (it is a double fault). The stack has to be mapped before it is used.
 */

/*
 * Reserves 'bytes' (a whole number of pages, at least one) and maps the top page. Returns the lowest address of
 * the range, or 0 if there was no room. Running out of physical memory is a panic, as it is for the rest of this.
 */
size_t KeAllocKernelStack(size_t bytes);

/* Gives back everything that is mapped in the range, and the range itself. Not for a stack that is in use. */
void KeFreeKernelStack(size_t base, size_t bytes);

/* Maps the page at 'virt' (page aligned) with a new zeroed frame. It must not be mapped already. */
void KeMapKernelStackPage(size_t virt);

/* Unmaps and frees [from, to), both page aligned. Pages in it that aren't mapped are skipped. Returns how many were. */
size_t KeUnmapKernelStackPages(size_t from, size_t to);
