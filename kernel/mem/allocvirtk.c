#include <common.h>
#include <spinlock.h>
#include <arch.h>
#include <allocvirt.h>
#include <heap.h>
#include <panic.h>

static struct virt_arena krnl_va;

pageable void KeInitKernelVirtArena(void) {
    /* Without its free range the kernel arena can never allocate anything. */
    if (KeInitVirtArena(&krnl_va, ARCH_KRNL_VIRT_RANGE_BASE, ARCH_KRNL_VIRT_RANGE_BYTES) != 0) {
        KePanic(PANIC_OUT_OF_MEMORY);
    }
}

export size_t KeAllocVirt(size_t bytes) {
    return KeAllocVirtEx(&krnl_va, bytes);
}

export size_t KeAllocVirtRandom(size_t bytes) {
    return KeAllocVirtExRandom(&krnl_va, bytes);
}

export size_t KeAllocVirtNoHeap(size_t bytes) {
    return KeAllocVirtExNoHeap(&krnl_va, bytes);
}

export void KeFreeVirt(size_t start, size_t bytes) {
    KeFreeVirtEx(&krnl_va, start, bytes);
}

struct virt_arena* KeGetKernelVirtArena(void) {
    return &krnl_va;
}