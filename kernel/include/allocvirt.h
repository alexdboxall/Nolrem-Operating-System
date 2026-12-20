#pragma once

#include <common.h>
#include <spinlock.h>

struct virt_range;

struct virt_arena {
    struct virt_range* free_list_head;
    struct spinlock lock;
};

int KeInitVirtArena(struct virt_arena* va, size_t start, size_t bytes);
void KeInitKernelVirtArena(void);
struct virt_arena* KeGetKernelVirtArena(void);

size_t KeAllocVirtEx(struct virt_arena* va, size_t bytes);
size_t KeAllocVirt(size_t bytes);

/*
 * The same, but (for ASLR) at a random page-aligned place in the largest free range that it fits in, not the first
 * place that it fits. 0 if there is no room. Like KeFreeVirtEx these use the VMM heap, so not on the page fault path.
 */
size_t KeAllocVirtExRandom(struct virt_arena* va, size_t bytes);
size_t KeAllocVirtRandom(size_t bytes);

/* Only for the VMM heap's grow callback, which runs with the VMM heap lock held. Never uses the VMM heap. */
size_t KeAllocVirtExNoHeap(struct virt_arena* va, size_t bytes);
size_t KeAllocVirtNoHeap(size_t bytes);

/* 
 * Takes exactly this range (page aligned) out of the arena. 0, or EALREADY if any of it is taken, EINVAL, ENOMEM.
 * Nothing is taken unless it is 0. 
 */
int KeAllocParticularVirtRange(struct virt_arena* va, size_t start, size_t bytes);

void KeFreeVirtEx(struct virt_arena* va, size_t start_addr, size_t bytes);
void KeFreeVirt(size_t start_addr, size_t bytes);