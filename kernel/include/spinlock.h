#pragma once

#include <stddef.h>

struct spinlock {
    _Atomic char lock;
} __attribute__((packed));

struct rw_spinlock {
    _Atomic uint32_t lock;
} __attribute__((packed));

void KeAcquireSpinlock(struct spinlock* lock);
bool KeTryAcquireSpinlock(struct spinlock* lock);

/*
 * Code that is shared between the kernel and usermode (mem/heapex.c and
 * mem/allocvirtex.c) is written against the generic names, as usermode has its
 * own versions of these. In the kernel they resolve to the Ke versions, in the
 * same way that AllocHeap() does in common.h.
 */
#include <stdatomic.h>
#if defined(COMPILE_KERNEL) || defined(COMPILE_DRIVER)
extern void KeReleaseIrqPrevent();

__attribute__((always_inline)) static inline void KeInitSpinlock(struct spinlock* lock) {
    atomic_flag_clear(&lock->lock); 
}

__attribute__((always_inline)) static inline void KeReleaseSpinlock(struct spinlock* lock) {
    atomic_flag_clear_explicit(&lock->lock, memory_order_release);
    KeReleaseIrqPrevent();
}

#define InitSpinlock(lock) KeInitSpinlock(lock)
#define AcquireSpinlock(lock) KeAcquireSpinlock(lock)
#define ReleaseSpinlock(lock) KeReleaseSpinlock(lock)
#else
__attribute__((always_inline)) static inline void InitSpinlock(struct spinlock* lock) {
    atomic_flag_clear(&lock->lock); 
}

__attribute__((always_inline)) static inline void ReleaseSpinlock(struct spinlock* lock) {
    atomic_flag_clear_explicit(&lock->lock, memory_order_release);
}

static inline void AcquireSpinlock(struct spinlock* lock) {
    while (atomic_flag_test_and_set_explicit(&lock->lock, memory_order_acquire)) {
        ArchUserIndicateSpinLoop();
    }
}

__attribute__((always_inline)) static inline bool TryAcquireSpinlock(struct spinlock* lock) {
    return !atomic_flag_test_and_set_explicit(&lock->lock, memory_order_acquire);
}

#endif
