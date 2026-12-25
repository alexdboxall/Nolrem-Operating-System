#include <common.h>
#include <scheduler.h>
#include <thread.h>
#include <spinlock.h>
#include <vmm.h>
#include <string.h>
#include <errno.h>
#include <arch.h>
#include <panic.h>
#include <log.h>
#include <arch.h>
#include <msgbox.h>
#include <timer.h>
#include <interrupt.h>
#include <cpu.h>
#include <stdatomic.h>

/*
 * REQUIRES in <thread.h>:
 *     bool idling;
 * inside `struct thread`. It must be initialised to false in KeCreateThread
 * (and is protected by `sched_lock`).
 *
 * `idling` means: some CPU is parked in `KeIdleUntilRunnable` on this thread's
 * stack. While it is set the thread must NEVER be put on the ready queue (or
 * any other CPU could start running it on top of the idling CPU). If it gets
 * unblocked it is just marked READY, and the idling CPU resumes it itself.
 */

static _Atomic uint32_t something_unblocked_seq = 0;
static struct spinlock sched_lock;
static int sched_prevent_count = 0;
static bool sched_postponed = false;
static struct thread* sched_postponed_thr = NULL;

/*
 * The ready queue: one FIFO per priority level, plus a bitmap saying which of them are not empty, so that picking
 * the best thread is a single bit scan rather than a walk of the whole queue. The level is the top nibble of the
 * thread's priority (so 16 levels); threads in the same level take turns, whatever the bottom nibble says. The
 * full priority is still what the preemption check and the quanta calculation use.
 *
 * A thread goes on the queue for the priority it has when it is added; changing its priority while it waits takes
 * effect the next time it is added.
 */
#define READY_LEVELS            16
#define READY_LEVEL_OF(thr)     ((thr)->priority >> 4)
static struct thread* ready_head[READY_LEVELS];
static struct thread* ready_tail[READY_LEVELS];
static uint32_t ready_bitmap = 0;               /* bit N is set if level N has any threads */
static int ready_count = 0;                     /* threads on the queue, of any level and affinity */
static struct thread* current_thread = NULL;
static bool sched_init = false;
static bool has_defer_msg = 0;

/* Can't do _Atomic here, as i486 doesn't support a 64-bit XADD */
static uint64_t system_time_charged = 0;
static uint64_t idle_time_charged = 0;

export uint64_t KeGetTimeSpentInSystem(void) {
    KeAcquireScheduler();
    uint64_t retv = system_time_charged;
    KeReleaseScheduler();
    return retv;
}

export uint64_t KeGetTimeSpentInIdle(void) {
    KeAcquireScheduler();
    uint64_t retv = idle_time_charged;
    KeReleaseScheduler();
    return retv;
}

/* Used so the low priority bg task can be more aggro when it's been running for a while */
volatile uint64_t last_task_switch_time = 0;

bool KeIsSchedulingInitialised(void) {
    return sched_init;
}

export struct thread* KeGetCurrentThread(void) {
    return current_thread;
}

export void KeAcquireScheduler(void) {
    KeAcquireIrqPrevent();
    KeAcquireSpinlock(&sched_lock);
    sched_prevent_count++;
    KeReleaseSpinlock(&sched_lock);
}

void KeAssertSchedulerHeld(void) {
    if (sched_prevent_count == 0 && !sched_lock.lock) {
        KePanic(PANIC_ASSERTION_FAILURE);
    }
}

static bool KeCanThreadRunOnThisCpu(struct thread* thr) {
    int cpu_num = ArchGetCpuNum();
    return !!(thr->affinity_bitmask & (1ULL << cpu_num));
}

/*
 * Remove and return the best thread on the ready queue that is allowed to run on this CPU (the lowest level
 * first, and the one that has waited longest within it), or NULL if there is none. Scheduler lock must be held.
 *
 * Without the priority order, an idle priority thread that is ahead in the queue gets the CPU before a thread that
 * was just woken to do real work, and it can keep it for a whole timer tick.
 */
static struct thread* KeFindNextThread(void) {
    uint32_t bits = ready_bitmap;
    while (bits != 0) {
        int level = __builtin_ctz(bits);
        bits &= bits - 1;

        /* Nearly always the first one; later ones only if it is pinned to another CPU. */
        struct thread* prev = NULL;
        struct thread* thr = ready_head[level];
        while (thr != NULL && !KeCanThreadRunOnThisCpu(thr)) {
            prev = thr;
            thr = thr->next_ready;
        }
        if (thr == NULL) {
            continue;
        }

        /* Unlink `thr`. */
        if (prev == NULL) {
            ready_head[level] = thr->next_ready;
        } else {
            prev->next_ready = thr->next_ready;
        }
        if (thr == ready_tail[level]) {
            /* `prev` is NULL if `thr` was the only element. */
            ready_tail[level] = prev;
        }
        if (ready_head[level] == NULL) {
            ready_bitmap &= ~(1U << level);
        }
        --ready_count;
        thr->next_ready = NULL;
        return thr;
    }
    return NULL;
}

static void KeAddToBackOfReadyQueue(struct thread* thr) {
    KeAssertSchedulerHeld();
    thr->state = THREAD_STATE_READY;
    thr->next_ready = NULL;
    int level = READY_LEVEL_OF(thr);
    if (ready_tail[level] != NULL) {
        ready_tail[level]->next_ready = thr;
    }
    ready_tail[level] = thr;
    if (ready_head[level] == NULL) {
        ready_head[level] = thr;
    }
    ready_bitmap |= 1U << level;
    ++ready_count;
}

/* Is this CPU currently parked in the idle loop (on current_thread's stack)? */
static bool KeIsCurrentThreadIdling(void) {
    return sched_init && current_thread != NULL && current_thread->idling;
}

void KeSwitchToThread(struct thread* thr);

#define QUANTA_NS     2097152 //(2.09ns)               // 2500000 (2.5ms)

static void KeChargeQuanta(struct thread* thr, int num, bool request_reschedule) {
    KeAssertSchedulerHeld();
    if (num > 64) {
        num = 64;
    }
    thr->quanta -= num;
    if (thr->quanta <= 0) {
        if (thr->quanta < -32) {
            thr->quanta = -32;
        }
        if (request_reschedule) {
            sched_postponed = true;
        }
    }
}

static void KeChargeThread(struct thread* thr, uint64_t ns, bool request_reschedule) {
    KeAssertSchedulerHeld();
    thr->total_time += ns;

    uint64_t total = ns + thr->time_since_last_quanta_charge;
    int quanta = total / QUANTA_NS;
    uint64_t remainder = total % QUANTA_NS;
    if (quanta > 0) {
        if ((remainder >> 32) != 0) remainder = 0xFFFFFFFFU;
        thr->time_since_last_quanta_charge = remainder;
        KeChargeQuanta(thr, quanta, request_reschedule);
    }
}

void KeChargeToFromNow(int who, struct thread* elsethr, bool lock) {
    static uint64_t timeof_last_charge = 0;
    static int prev_who = -1;
    static struct thread* prev_else_thr = NULL;

    uint64_t time_elapsed;
    uint64_t time = KeGetTimeSinceBoot();
    if (lock) KeAcquireScheduler();
    if (timeof_last_charge == 0) {
        time_elapsed = 0;
    } else {
        time_elapsed = time - timeof_last_charge;
    }
    timeof_last_charge = time;
    if (prev_who != -1) {
        if (prev_who == CHARGE_TO_IDLE) {
            idle_time_charged += time_elapsed;
        } else if (prev_who == CHARGE_TO_KERNEL) {
            system_time_charged += time_elapsed;
        } else if (prev_else_thr != NULL) {
            KeChargeThread(prev_else_thr, time_elapsed, lock);
        }
    }
    if (who == CHARGE_TO_CURRENT) {
        elsethr = KeGetCurrentThread();
    }
    prev_who = who;
    if (prev_else_thr != NULL) {
        KeDerefObject(prev_else_thr);
    }
    prev_else_thr = elsethr;
    if (prev_else_thr != NULL) {
        KeRefObject(prev_else_thr);
    }
    if (lock) KeReleaseScheduler();
}

export void KeReleaseScheduler(void) {
    if (ArchAreInterruptsEnabled()) {
        KeLogPrintf("A\n");
        KePanic(PANIC_FUCK_ME);
    }
    KeAcquireSpinlock(&sched_lock);
    bool zero = (--sched_prevent_count) == 0;
    if (zero && sched_postponed) {
        sched_postponed = false;
        struct thread* thr = sched_postponed_thr;
        sched_postponed_thr = NULL;
        if (KeIsCurrentThreadIdling()) {
            /* We are an IRQ that landed inside the idle loop, running on the
             * idling thread's stack. Do NOT switch from here: the idle loop
             * does the picking. Just make sure anything postponed is visible
             * to it, and kick it so it re-checks. */
            if (thr != NULL) {
                KeAddToBackOfReadyQueue(thr);
                ++something_unblocked_seq;
            }
        } else {
            KeSwitchToThread(thr);
        }
    }
    KeReleaseSpinlock(&sched_lock);
    KeReleaseIrqPrevent();
}

struct msg irq_msg_queue[32];

// Both bitmaps start at 0 (all slots free, no slots filled)
_Atomic uint32_t irq_msg_claimed = 0;
_Atomic uint32_t irq_msg_filled = 0;

static int KeEnqueueIrqMessage(struct msg msg) {
    uint32_t current = atomic_load_explicit(&irq_msg_claimed, memory_order_relaxed);
    
    while (true) {
        if (current == UINT32_MAX) {
            return ENOBUFS; // Queue completely full
        }
        
        // Find the first zero bit (free slot)
        int bit_index = __builtin_ctz(~current);
        if (bit_index >= 32) return ENOBUFS; // Safety boundary check
        
        uint32_t desired = current | (1U << bit_index);
        
        // Attempt to atomically claim/reserve this specific bit
        if (atomic_compare_exchange_weak_explicit(&irq_msg_claimed, &current, desired,
                                                 memory_order_relaxed,
                                                 memory_order_relaxed)) {
            // 1. We successfully claimed slot 'bit_index'. Nobody else can touch it.
            irq_msg_queue[bit_index] = msg;
            
            // 2. Safely publish to consumers that data is ready.
            // memory_order_release ensures the payload write finishes BEFORE the bit flips.
            atomic_fetch_or_explicit(&irq_msg_filled, (1U << bit_index), memory_order_release);
            return 0;
        }
        // If CAS failed, 'current' is automatically updated with the new snapshot; loop tries again.
    }
}

static int KeDequeueIrqMessage(struct msg* msg_out) {
    if (msg_out == NULL) {
        return EINVAL;
    }
    
    uint32_t current = atomic_load_explicit(&irq_msg_filled, memory_order_relaxed);
    
    while (true) {
        if (current == 0) {
            return EAGAIN; // Queue completely empty
        }
        
        // Find the first set bit (available slot)
        // Note: Using ctz (Count Trailing Zeros) to match the producer's order.
        int bit_index = __builtin_ctz(current);
        if (bit_index >= 32) return EAGAIN;
        
        uint32_t desired = current & ~(1U << bit_index);
        
        // Attempt to atomically claim this filled slot for reading
        // memory_order_acquire ensures we don't read the array until we successfully win this bit
        if (atomic_compare_exchange_weak_explicit(&irq_msg_filled, &current, desired,
                                                 memory_order_acquire,
                                                 memory_order_relaxed)) {
            // 1. We successfully claimed this filled slot. Copy data out.
            *msg_out = irq_msg_queue[bit_index];
            
            // 2. Free up the slot in the 'claimed' bitmap so producers can reuse it.
            // memory_order_release ensures the read finishes BEFORE the slot is re-opened.
            atomic_fetch_and_explicit(&irq_msg_claimed, ~(1U << bit_index), memory_order_release);
            return 0;
        }
        // If CAS failed, someone else grabbed this message; 'current' updates, loop retries.
    }
}

export void KePostMessageIrq(struct msg msg) {
    KeEnqueueIrqMessage(msg);
    has_defer_msg = true;
}

void KeProcessIrqPostMessage(void) {
    static struct msg prev_mouse_msg;
    static bool has_prev_mouse_msg = true;
    struct msgbox* sysbox = KeGetSystemMessageBox();
    if (has_defer_msg) {
        KeAcquireScheduler();
        has_defer_msg = false;
        struct msg defer_msg;
        while (KeDequeueIrqMessage(&defer_msg) == 0) {
            if (defer_msg.type == SYSMSG_MOUSEEVENT && has_prev_mouse_msg) {
                KeTryReplaceOrAdd(
                    sysbox, 
                    (const void*) &prev_mouse_msg,
                    (const void*) &defer_msg, 
                    TIMEOUT_INSTANT
                );
                
            } else {
                KePostMessage(sysbox, &defer_msg, TIMEOUT_INSTANT);
            }
            if (defer_msg.type == SYSMSG_MOUSEEVENT) {
                prev_mouse_msg = defer_msg;
                has_prev_mouse_msg = true;
            }
        }
        KeReleaseScheduler();
    }
}

static pageable void KeSetupInitialThread(void) {
    struct thread* thr = KeFindNextThread();
    current_thread = thr;
    current_thread->state = THREAD_STATE_RUNNING;
}

export void KeBeginNewThread(void) {
    bool zero = sched_prevent_count == 0;
    KeReleaseSpinlock(&sched_lock);
    if (zero) {
        KeReleaseIrqPrevent();
    } else {
        KeLogPrintf("B\n");
        KePanic(PANIC_FUCK_ME);
    }
}

struct process;
struct process* _Atomic fg_process;

export void KeSetForegroundProcess(struct process* prcs) {
    fg_process = prcs;
}

bool KeIsForegroundThread(struct thread* thr) {
    /* Race conditions doesn't matter so much, just used to give extra quanta */
    return fg_process == thr->process && thr->process != NULL;
}

/*
 * Idle this CPU on the (BLOCKED) current thread's own stack until something is
 * runnable. Costs no extra stack.
 *
 * Called with `sched_lock` held and interrupts off; returns the same way.
 * Returns either:
 *   - `current_thread` (it was unblocked while we idled; it is NOT on the
 *     ready queue, because KeUnblockThread never queues an idling thread), or
 *   - a thread freshly removed from the ready queue.
 */
static struct thread* KeIdleUntilRunnable(void) {
    struct thread* idler = current_thread;
    struct thread* thr;

    KeChargeToFromNow(CHARGE_TO_IDLE, NULL, false);

    idler->idling = true;
    while (true) {
        /* Read under the lock, after our last KeFindNextThread: any unblock
         * after this point must take the lock, so it will bump the seq. */
        uint32_t og_seq = something_unblocked_seq;
        KeReleaseSpinlock(&sched_lock);
        ArchEnableInterrupts();
        do {
            ArchIdle();
        } while (something_unblocked_seq == og_seq);
        ArchDisableInterrupts();
        KeAcquireSpinlock(&sched_lock);

        /* Prefer resuming ourselves: we're already off the queue, so no queue
         * fixup is needed, and no other CPU can have touched us. */
        if (idler->state == THREAD_STATE_READY) {
            thr = idler;
            break;
        }
        thr = KeFindNextThread();
        if (thr != NULL) {
            break;
        }
    }
    idler->idling = false;
    return thr;
}

/*
Priority		Quanta	MAX(5, ..	ms
0	MAX	26	26	54.34
10	HIGH	25	25	52.25
32		22	22	45.98
64		18	18	37.62
96		14	14	29.26
128	NORMAL	10	10	20.9
160		6	6	12.54
192		2	5	10.45
224		-2	5	10.45
240	LOW	-4	5	10.45
255		-5	5	10.45
*/
static int8_t KeCalculateQuanta(struct thread* thr) {
    if (thr->quanta <= 0) {
        /* We keep track of 'how negative' it went (i.e. it got a bigger share last time), so it will get less to account for that this time. */
        int amount = MAX(5, 26 - (thr->priority >> 3));
        if (KeIsForegroundThread(thr)) {
            amount <<= 1;
        }
        return MAX(1, thr->quanta + amount);
    } else {
        return thr->quanta;
    }
}

/* 
 * If `thr` is NULL, it will REMOVE the first element from the ready list and
 * run that.
 * 
 * If `thr` is NON-NULL, then it ought to already NOT BE on the list, and it
 * will switch to it.
 */
void KeSwitchToThread(struct thread* thr) {
    if (!sched_init) {
        return;
    }
    if (ArchAreInterruptsEnabled() || sched_prevent_count > 0 || sched_lock.lock != 1) {
        KePanic(PANIC_FUCK_ME);
    }
    if (current_thread->state == THREAD_STATE_RUNNING) {
        if (ready_count == 0 && thr == NULL) {
            /* Nothing else is available to run, so keep running. */
            return;
        }
        KeAddToBackOfReadyQueue(current_thread);
    }
    if (thr == NULL) {
        thr = KeFindNextThread();
        if (thr == NULL) {
            if (current_thread->state != THREAD_STATE_BLOCKED && current_thread->state != THREAD_STATE_TERMINATED) {
                /* Should be unreachable: if the current thread was RUNNING it
                 * was just queued, and it can obviously run on this CPU, so
                 * KeFindNextThread would at worst have returned it. We can't
                 * idle on a stack that's sitting on the ready queue. */
                KeLogPrintf("KeSwitchToThread: current thread in unexpected state\n");
                KePanic(PANIC_FUCK_ME);
            }
            thr = KeIdleUntilRunnable();
        }
        /* This is allowed: either we were blocked then woken (e.g. by a timer)
         * before we got around to switching away, or we were RUNNING and every
         * other queued thread is pinned to other CPUs, so we just keep going. */
        if (thr == current_thread) {
            thr->state = THREAD_STATE_RUNNING;
            thr->next_ready = NULL;
            return;
        }
    } else {
        if (!KeCanThreadRunOnThisCpu(thr)) {
            KeLogPrintf("KeSwitchToThread: called with a thread with wrong affinity\n");
            KePanic(PANIC_FUCK_ME);
        }
    }

    struct thread* old_thr = current_thread;
    current_thread = thr;
    current_thread->state = THREAD_STATE_RUNNING;
    current_thread->next_ready = NULL;

    last_task_switch_time = KeGetTimeSinceBoot();

    /* We set this to be the time the last thread ended its timeslice. This way it's the actual inactivity time,
     * not the time since it was last started. If the task is currently running, KeGetThreadInactivity forces
     * the return of 0 anyway, so while it is running it reads correctly as 0, and then afterward it reads from
     * when it stopped.
     */
    old_thr->last_time_scheduled = last_task_switch_time;

    struct vas* vas = thr->vas;
    if (vas == KeGetKernelVas()) {
        KeChargeToFromNow(CHARGE_TO_KERNEL, NULL, false);
    } else {
        KeChargeToFromNow(CHARGE_TO_CURRENT, NULL, false);
    }
    //KeSwitchVas(vas);

    thr->quanta = KeCalculateQuanta(thr);
    
    struct cpu_data* cpu = KeGetCpu();
    old_thr->irq_disable_counter     = cpu->irq_disable_counter;   /* per-thread copies in struct thread */
    old_thr->saved_interrupt_enabled = cpu->saved_interrupt_enabled;
    cpu->irq_disable_counter         = thr->irq_disable_counter;
    cpu->saved_interrupt_enabled     = thr->saved_interrupt_enabled;

    /* Before the switch, and with the scheduler lock held: once that is gone another CPU can run the old thread. */
    KeFpuSwitchOut(old_thr);

    ArchSwitchThread(old_thr, current_thread);

    /* NOTHING GOES HERE! We need the tail of the call chain to be as
     * little and invariant as possible, so new tasks can replicate it okay in 
     * `KeBeginNewThread` */
}

export void KeBlockThread(void) {
    // Scheduler lock must already be held!
    struct thread* thr = KeGetCurrentThread();
    KeChargeQuanta(thr, 1, false);        /* so that a thread that blocks a lot does still lose quanta */
    thr->state = THREAD_STATE_BLOCKED;
    thr->block_return_val = 0;

    /*
     * A thread that sleeps has no use for the frames that it pinned to get an instruction through, and neither the
     * history of the faults (it would find the same ones in it each time it woke up and went through the same code).
     * Unless it is asleep in the middle of one: that is the fault waiting for its disk read, which is exactly when the
     * frames that it has already got need to stay.
     */
    if (thr->pf_depth == 0) {
        KeReleaseThreadDiscardPins(thr);
        thr->pf_instr = 0;
#ifndef NDEBUG
        if (thr->pf_hashes_used) {
            memset(thr->pf_progress_hashes, 0, sizeof(thr->pf_progress_hashes));
            thr->pf_hashes_used = false;
        }
#endif
    }
    KeSchedule();
}

static bool KeShouldPreempt(struct thread* thr) {
    if (!sched_init) {
        return false;
    }
    if (KeGetCurrentThread()->state != THREAD_STATE_RUNNING) {
        /* Current is blocked / on its way out: there is nothing to preempt, 
         * so the woken thread should just be queued. */
        return false;
    }
    if (!KeCanThreadRunOnThisCpu(thr)) {
        /* Can't switch to it from here; queue it for a CPU that can. */
        return false;
    }
    return ready_count == 0 || thr->priority < KeGetCurrentThread()->priority;
}

/*
 * The RETV values here... 
 * 1 or more means an ERRNO code
 * 0 or negative means that it is semaphore number -N that returned. 
 */
void KeUnblockThread(struct thread* thr, int retv) {
    KeAssertSchedulerHeld();
    if (thr->waiting_sem_or_clot != NULL) {
        KeCancelSems(thr);
    }
    if (thr->wakeup_time_ns != 0) {
        KeCancelTimer(thr);
    }
    thr->block_return_val = retv;
    thr->next_ready = NULL;
    thr->state = THREAD_STATE_READY;

    /* TODO: may need some sort of IPI thing in the future somewhere in this
     * func to wake other idling CPUs.
     */
    if (thr->idling) {
        /* A CPU is parked on this thread's stack. Queueing it would let another
         * CPU run it on top of the idler, so leave it off the queue; it is now
         * marked READY and the idling CPU will notice and resume it. */
        ++something_unblocked_seq;
        return;
    }

    if (KeShouldPreempt(thr)) {
        sched_postponed = true;
        if (sched_postponed_thr == NULL) {
            sched_postponed_thr = thr;
        } else if (thr->priority < sched_postponed_thr->priority) {
            /* Replace `sched_postponed_thr` with something even higher
             * priority, so put the old `sched_postponed_thr` on the queue so it
             * isn't dropped completely! */
            KeAddToBackOfReadyQueue(sched_postponed_thr);
            sched_postponed_thr = thr;
        } else {
            KeAddToBackOfReadyQueue(thr);
        }
    } else {
        KeAddToBackOfReadyQueue(thr);
    }
    ++something_unblocked_seq;
}

export void KeSchedule(void) {
    KeAcquireScheduler();
    sched_postponed = true;
    KeReleaseScheduler();
}

pageable void KeInitScheduler(void) {
    sched_prevent_count = 0;
    KeInitSpinlock(&sched_lock);
    KeCreateThread(KeGetKernelVas(), NULL, NULL);
    sched_init = true;
    KeSetupInitialThread();
}
