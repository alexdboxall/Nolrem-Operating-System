#include <spinlock.h>
#include <common.h>
#include <arch.h>
#include <interrupt.h>

export void KeAcquireSpinlock(struct spinlock* lock) {
    KeAcquireIrqPrevent();
    while (atomic_flag_test_and_set_explicit(&lock->lock, memory_order_acquire)) {
        ArchIndicateSpinLoop();
    }
}

export bool KeTryAcquireSpinlock(struct spinlock* lock) {
    KeAcquireIrqPrevent();
    bool acquired = !atomic_flag_test_and_set_explicit(&lock->lock, memory_order_acquire);
    if (!acquired) {
        KeReleaseIrqPrevent();
    }
    return acquired;
}