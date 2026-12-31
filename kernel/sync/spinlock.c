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


/* 
 Bit 31 = active writer
 Bits 16-30 = pending writers
 Bits 0-15  = active readers 
 */

export void KeInitReadWriteSpinlock(struct rw_spinlock* lock) {
    atomic_store(&lock->lock, 0); 
}

export void KeReleaseReadSpinlock(struct rw_spinlock* lock) {
    atomic_fetch_sub_explicit(&lock->lock, 1, memory_order_release);
    KeReleaseIrqPrevent();
}

export void KeReleaseWriteSpinlock(struct rw_spinlock* lock) {
    atomic_fetch_and_explicit(&lock->lock, 0x7FFFFFFF, memory_order_release);
    KeReleaseIrqPrevent();
}

export void KeAcquireReadSpinlock(struct rw_spinlock* lock) {
    KeAcquireIrqPrevent();
    while (true) {
        uint32_t val = atomic_load(&lock->lock);
        if (val & 0xFFFF0000U) {
            /* Active writer or pending writers? */
            ArchIndicateSpinLoop();
            continue;
        }

        /* We have a chance - now need to do it atomically.*/

        /* Our proposed world the same writer situation, and one more 
         * reader (us). */
        uint32_t proposed = val + 1;
        if (atomic_compare_exchange_strong(&lock->lock, &val, proposed)) {
            break;
        }
        
        /* Something changed, try again. */
    }
}

export void KeAcquireWriteSpinlock(struct rw_spinlock* lock) {
    KeAcquireIrqPrevent();

    /* Register as pending writer. */
    atomic_fetch_add_explicit(&lock->lock, 0x10000, memory_order_acquire);

    while (true) {
        uint32_t val = atomic_load(&lock->lock);
        if (val & 0x8000FFFFU) {
            /* Active writer or active readers? */
            ArchIndicateSpinLoop();
            continue;
        }

        /* We have a chance - now need to do it atomically.*/

        /* Our proposed world that we have the active writer bit, and the
         * pending writers decreased by one (us). It's safe to use + here
         * instead of |, as we know from the check above the high bit of 
         * `val` is clear. */
        uint32_t proposed = val + (0x80000000U - 0x10000);
        if (atomic_compare_exchange_strong(&lock->lock, &val, proposed)) {
            break;
        }
        
        /* Something changed, try again. */
    }
}
