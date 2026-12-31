#include <timer.h>
#include <common.h>
#include <spinlock.h>
#include <scheduler.h>
#include <thread.h>
#include <errno.h>
#include <stdatomic.h>

struct spinlock timer_spinlock;
static uint64_t ns_since_boot = 1;      /* protected by timer_spinlock, the writer's copy */
static uint64_t next_wakeup_ns = 0;
static struct thread* first_waiting_timer = NULL;

/*
 * The time as read by everything else, which is far more often than it changes (every PIT tick). It is a copy of
 * `ns_since_boot` in two halves, which is protected by a sequence count (a 'seqlock') and not by timer_spinlock, so that
 * reading it takes no lock, turns no interrupts off and writes to nothing that another CPU is reading.
 *
 * The count is odd while KeAdvanceTimer() is changing the halves. A reader takes the count before and after reading
 * them, and if it was odd, or isn't the same, it has seen a half-updated value (or one half of an old value and one half
 * of the new, which would be a jump of up to 4 seconds), and so it tries again. It is a 64-bit value that an i486 can only
 * read in two parts: there is no CMPXCHG8B, and using the FPU for it isn't an option.
 *
 * There is only ever one writer at a time (it is under timer_spinlock, with the interrupts off, so it can't be
 * interrupted or preempted in the middle), which is why the reader can't wait for long.
 * Nothing in between the two increments may call KeGetTimeSinceBoot().
 * On x86 the acquire and release fences are only for the compiler.
 */
static _Atomic uint32_t time_seq = 0;
static _Atomic uint32_t time_lo = 1;        /* matches ns_since_boot */
static _Atomic uint32_t time_hi = 0;

export uint64_t KeGetTimeSinceBoot(void) {
    uint32_t seq1, seq2, lo, hi;
    do {
        seq1 = atomic_load_explicit(&time_seq, memory_order_acquire);
        lo = atomic_load_explicit(&time_lo, memory_order_relaxed);
        hi = atomic_load_explicit(&time_hi, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        seq2 = atomic_load_explicit(&time_seq, memory_order_relaxed);
    } while ((seq1 & 1) || seq1 != seq2);
    return ((uint64_t) hi << 32) | lo;
}

/*
 * The bottom 32 bits of KeGetTimeSinceBoot(): a single load, so there is nothing to retry. It wraps every 4.29 seconds,
 * so it is only for differences shorter than that, or for things that only want some bits that change (a random seed).
 */
export __attribute__((always_inline)) inline uint32_t KeGetTimeSinceBootLow32(void) {
    return atomic_load_explicit(&time_lo, memory_order_relaxed);
}

/* Must be called with timer_spinlock held, and is the only thing that changes the time. */
static void KePublishTime(void) {
    uint32_t seq = atomic_load_explicit(&time_seq, memory_order_relaxed);
    atomic_store_explicit(&time_seq, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&time_lo, (uint32_t) ns_since_boot, memory_order_relaxed);
    atomic_store_explicit(&time_hi, (uint32_t) (ns_since_boot >> 32), memory_order_relaxed);
    atomic_store_explicit(&time_seq, seq + 2, memory_order_release);
}

static void KeDoWakeups(uint64_t ns) {
    while (first_waiting_timer != NULL) {
        struct thread* thr = first_waiting_timer;
        if (ns >= thr->wakeup_time_ns) {
            thr->wakeup_time_ns = 0;
            first_waiting_timer = thr->next_waiting_timer;
            KeUnblockThread(thr, ETIMEDOUT);
        } else {
            next_wakeup_ns = thr->wakeup_time_ns;
            return;
        }     
    }
    next_wakeup_ns = 0;
}

void KeAdvanceTimer(uint64_t ns) {
    KeAcquireScheduler();
    KeAcquireSpinlock(&timer_spinlock);
    ns_since_boot += ns;
    KePublishTime();
    if (next_wakeup_ns != 0 && next_wakeup_ns <= ns_since_boot) {
        KeDoWakeups(ns_since_boot);
    }
    KeReleaseSpinlock(&timer_spinlock);
    KeReleaseScheduler();
}

void KeCancelTimer(struct thread* thr) {
    // Scheduler lock must already be held!

    if (thr->wakeup_time_ns == 0) {
        /* Already cancelled, i.e. KeDoWakeups woke it, so KeCancelTimer as part
         * of KeUnblockThread doesn't need to do anything. */
        return;
    }
    
    if (first_waiting_timer == thr) {
        first_waiting_timer = thr->next_waiting_timer;
    } else {
        struct thread* prev = first_waiting_timer;
        while (prev != NULL && prev->next_waiting_timer != thr) {
            prev = prev->next_waiting_timer;
        }
        if (prev != NULL) prev->next_waiting_timer = thr->next_waiting_timer;
    }

    thr->next_waiting_timer = NULL;
    thr->wakeup_time_ns = 0;

    KeAcquireSpinlock(&timer_spinlock); 
    next_wakeup_ns = first_waiting_timer == NULL ? 0 : first_waiting_timer->wakeup_time_ns;
    KeReleaseSpinlock(&timer_spinlock);
}

bool KeAddThreadToSleepQueue(bool relative, uint64_t ns, bool need_sched_lock) {
    if (need_sched_lock) KeAcquireScheduler();

    KeAcquireSpinlock(&timer_spinlock); 
    /* Convert to absolute. */
    if (relative) {
        ns += ns_since_boot;
    }
    bool past = ns <= ns_since_boot;
    if (past) {
        KeReleaseSpinlock(&timer_spinlock);
        if (need_sched_lock) KeReleaseScheduler();
        return false;
    }
    if (next_wakeup_ns == 0 || ns < next_wakeup_ns) {
        next_wakeup_ns = ns;
    }
    KeReleaseSpinlock(&timer_spinlock);

    struct thread* thr = KeGetCurrentThread();
    thr->wakeup_time_ns = ns;
    if (first_waiting_timer == NULL || ns < first_waiting_timer->wakeup_time_ns) {
        thr->next_waiting_timer = first_waiting_timer;
        first_waiting_timer = thr;
    } else {
        struct thread* prev = first_waiting_timer;
        while (prev->next_waiting_timer != NULL && prev->next_waiting_timer->wakeup_time_ns <= ns) {
            prev = prev->next_waiting_timer;
        }  
        thr->next_waiting_timer = prev->next_waiting_timer;
        prev->next_waiting_timer = thr;
    }

    KeBlockThread();
    if (need_sched_lock) KeReleaseScheduler();
    return true;
}

pageable void KeInitTimer(void) {
    KeInitSpinlock(&timer_spinlock);
}

export void KeSleepUntil(uint64_t ns) {
    KeAddThreadToSleepQueue(false, ns, true);
}

export void KeSleepNano(uint64_t ns) {
    KeAddThreadToSleepQueue(true, ns, true);
}

export void KeSleepMilli(uint64_t ms) {
    KeAddThreadToSleepQueue(true, ms * 1000000, true);
}
