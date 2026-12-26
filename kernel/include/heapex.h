#pragma once

#include <stddef.h>
#include <spinlock.h>
#include <common.h>

#define TOTAL_NUM_FREE_LISTS 24

#define HEAP_NO_REQUEST_MEM         (1 << 0)

struct block;

struct heap {
    /**
     * Global arrays always initialise to zero (and therefore, to NULL).
     * Entries in free lists must have a user allocated size GREATER OR EQUAL TO the
     * size in free_list_block_sizes.
     */
    struct block* _head_block[TOTAL_NUM_FREE_LISTS];

    void*(*get_memory)(size_t*);
    void(*return_memory)(void*, size_t);

    struct spinlock lock;

    uint32_t _free_list_bitmap;
    size_t outstanding_allocated_memory;

    /* Linked list of chunks, via left fencepost */
    struct block* first_chunk_left_fencepost;
};


void InitHeapEx(struct heap*, void*(*get_memory)(size_t*), void(*return_memory)(void*, size_t));


void* AllocHeapEx(struct heap* heap, size_t bytes, int flags);
void FreeHeapEx(struct heap* heap, void* ptr);
void* ReallocHeapEx(struct heap* heap, void* ptr, size_t new_size);
size_t GetAllocationSizeEx(struct heap* heap, void* ptr);
void PurgeFreeAreasFromHeapEx(struct heap* heap);

/* Know what you're doing. Adds a pre-allocated block to the heap. Ought to be
 * allocated from the same source as the heap, so that PurgeFreeAreasFromHeapEx
 * doesn't choke. */
int YieldToHeapEx(struct heap* heap, void* ptr, size_t used_len, size_t block_len, void** new_data);