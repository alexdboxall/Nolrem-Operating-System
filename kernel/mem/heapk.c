#include <common.h>
#include <panic.h>
#include <log.h>
#include <string.h>
#include <heapex.h>
#include <spinlock.h>
#include <phys.h>
#include <arch.h>
#include <vmm.h>
#include <scheduler.h>          // KeIsSchedulingInitialised

#define ALIGN       (sizeof(size_t))    // must be power of 2

static uint8_t bootstrap_heap[PAGE_SIZE];
static bool given_bootstrap_heap = false;
static struct spinlock heap_lock;
static struct heap kernel_heap;

export void* KeAllocHeapEx(size_t bytes, int flags) {
    if (bytes == 0) {
        return NULL;
    }
    KeAcquireSpinlock(&heap_lock);
    /* (What is serving the reading in of a page can't be told no: see KeEnterMemoryBypass().) */
    bool may_request = !(flags & HEAP_NO_REQUEST_MEM);
    if (KeIsOutOfMemory() && KeIsSchedulingInitialised() && !KeIsMemoryBypassActive() && may_request) {
        KeReleaseSpinlock(&heap_lock);
        return NULL;
    }
    bytes = (bytes + ALIGN - 1) & ~(ALIGN - 1);
    void* retv = AllocHeapEx(&kernel_heap, bytes, flags);
    KeReleaseSpinlock(&heap_lock);
    return retv;
}

export void* KeAllocHeap(size_t bytes) {
    return KeAllocHeapEx(bytes, 0);
}

export void* KeAllocPermanentHeap(size_t bytes) {
    static size_t sum = 0;
    sum += bytes;
    KeLogPrintf("Alloc 0x%X bytes permanently... sum = 0x%X\n", bytes, sum);
    return KeAllocHeap(bytes);
}

export size_t KeGetAllocationSize(void* ptr) {
    return GetAllocationSizeEx(&kernel_heap, ptr);
}

export void KePurgeFreeAreasFromHeap(void) {
    KeAcquireSpinlock(&heap_lock);
    PurgeFreeAreasFromHeapEx(&kernel_heap);
    KeReleaseSpinlock(&heap_lock);
}

export void* KeReallocHeap(void* ptr, size_t new_size) {
    if (ptr == NULL) {
        return KeAllocHeap(new_size);
    }
    if (new_size == 0) {
        KeFreeHeap(ptr);
        return NULL;
    }

    KeAcquireSpinlock(&heap_lock);
    void* retv = ReallocHeapEx(&kernel_heap, ptr, new_size);
    KeReleaseSpinlock(&heap_lock);
    return retv;
}

export int KeYieldToHeap(void* ptr, size_t used_len, size_t block_len, void** new_data) {
    KeAcquireSpinlock(&heap_lock);
    int res = YieldToHeapEx(&kernel_heap, ptr, used_len, block_len, new_data);
    KeReleaseSpinlock(&heap_lock);
    return res;
}

export void KeFreeHeap(void* ptr) {
    if (ptr == NULL) {
        return;
    }

#ifndef NDEBUG
    size_t s = KeGetAllocationSize(ptr);
    memset(ptr, 0xCC, s);
#endif

    KeAcquireSpinlock(&heap_lock);
    FreeHeapEx(&kernel_heap, ptr);
    KeReleaseSpinlock(&heap_lock);
}

indirect void KeHeapReturnMemory(void* ptr, size_t size) {
    if ((uintptr_t) ptr == (uintptr_t) bootstrap_heap) {
        return;
    }
    size_t addr = (size_t) ptr;
    if ((addr & (PAGE_SIZE - 1)) != 0) {
        return;
    }
    if ((size & (PAGE_SIZE - 1)) != 0) {
        return;
    }
    KeLogPrintf("Returning: ptr=0x%X, size=0x%X\n", ptr, size);
    KeFreeMemory(ptr, size);
}

indirect void* KeHeapRequestMemory(size_t* size) {
    if (!given_bootstrap_heap) {
        given_bootstrap_heap = true;
        *size = sizeof(bootstrap_heap);
        return bootstrap_heap;
    }
    void* retv = KeAllocAnonMemory(*size, VP_WRITE);
    *size = (*size + PAGE_SIZE - 1) & (~(PAGE_SIZE - 1));
    return retv;
}

pageable void KeInitBootstrapHeap(void) {
    memset(bootstrap_heap, 0xEE, sizeof(bootstrap_heap));
    KeInitSpinlock(&heap_lock);
    InitHeapEx(&kernel_heap, KeHeapRequestMemory, KeHeapReturnMemory);
}

size_t KeGetHeapAllocatedAmount(void) {
    KeAcquireSpinlock(&heap_lock);
    size_t retv = kernel_heap.outstanding_allocated_memory;
    KeReleaseSpinlock(&heap_lock);
    return retv;
}
