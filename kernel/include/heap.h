#pragma once

#include <stddef.h>
#include <heapex.h>

void* AllocHeap(size_t bytes);
void* KeAllocHeapEx(size_t bytes, int flags);

void* KeAllocPermanentHeap(size_t bytes);
void FreeHeap(void* ptr);
void* ReallocHeap(void* ptr, size_t new_size);
int KeYieldToHeap(void* ptr, size_t used_len, size_t block_len, void** new_data);
size_t GetAllocationSize(void* ptr);
size_t KeGetHeapAllocatedAmount(void);
void KePurgeFreeAreasFromHeap(void);

void KeInitBootstrapHeap(void);

char* KeStrdup(const char* str);
