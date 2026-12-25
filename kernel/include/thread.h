#pragma once

#include <obj.h>
#include <arch.h>
#include <mutex.h>

struct sem;

#define THREAD_STATE_RUNNING    0
#define THREAD_STATE_READY      1
#define THREAD_STATE_BLOCKED    2
#define THREAD_STATE_TERMINATED 3

#define PRIORITY_MAX            0
#define PRIORITY_HIGH           10
#define PRIORITY_NORMAL         128
#define PRIORITY_LOW            240
#define PRIORITY_IDLE           255

#define TF_MARKED_TERMINATION   (1 << 0)    /* another thread has asked this one to terminate: see KeTerminateThread() */
#define TF_ALLOW_KERNEL_FPU     (1 << 1)    /* see KeSetKernelFpuAllowed() */

/* See KeHandlePageFault(): how many of a thread's last faults it remembers, to tell when it is going round in circles. */
#define NUM_PF_PROGRESS_HASHES  16

struct process;
struct phys_page;
struct thread {
    struct obj_header hdr;

    /* This data starts at offset 8 into the `struct thread`. 
     * Platform specific data relies on this. */
    size_t kernel_stack_top __attribute__ ((aligned(8)));
    size_t stack_pointer;
    struct vas* vas;
    size_t kernel_stack_size;
    size_t kernel_stack_base;    /* kernel_stack_top can move on kernel -> user -> kernel nesting (winproc support), this is the actual base, and with kernel_stack_size can give the original top */
    size_t user_stack_base;
    size_t recent_user_stack;   /* user's esp on system call entry. used to allow nested user -> kernel -> user, so that it uses the most recent u stack, not the top */
    int low_side_result;        /* what the user function returned, set just before the resume */
    uint16_t low_side_recursion_count : 5;
    uint16_t state                    : 3;
    uint16_t idling                   : 1;
    uint16_t saved_interrupt_enabled  : 1;
    uint16_t kstack_managed           : 1;
    uint16_t flags                    : 4;
    uint16_t kstack_heap              : 1;      /* the kernel stack is from the heap (a small one, which isn't managed): it is freed with FreeHeap() */
    int8_t quanta;
    uint8_t priority;
    uint64_t total_time;
    uint32_t time_since_last_quanta_charge;
    int block_return_val;
    struct thread* next_all;
    struct thread* next_ready;
    struct thread* next_waiting_sem;
    struct thread* next_waiting_timer;
    void* waiting_sem_or_clot;
    uint64_t wakeup_time_ns;
    uint32_t affinity_bitmask;
    uint32_t irq_disable_counter;
    uint64_t last_time_scheduled;
    int last_error;

    /*
     * Which part of the free pool the thread's allocations may take: see KeEnterMemoryBypass() (phys.h). The counts nest.
     * (Whether it can wait to discard something is not kept here, it is what the CPU's irq_disable_counter says.)
     */
    uint8_t mem_bypass;
    uint8_t mem_emergency;
    /*
     * A 'managed' kernel stack is one from KeAllocKernelStack(): its address range is all reserved, but only
     * [kstack_committed_low, top) has memory behind it. See KeEnsureKernelStack().
     */
    size_t kstack_committed_low;

    struct process* process;
    struct mutex termination_wait_gate;

    /*
     * Floating point and SIMD state (task/fpu.c). NULL until the thread first uses them. 'fpu_live' is whether the
     * registers of the CPU it is running on are this thread's, so the area is out of date.
     */
    void* fpu_state;
    bool fpu_live;

    /*
     * Page fault bookkeeping, only ever touched by the thread itself (apart from the pins when it is cleaned up).
     * See KeHandlePageFault() and the 'soft_pins' of struct phys_page.
     *
     *   pf_progress_hashes: folded x86GetPageFaultProgressHash() of the last faults, a ring (prog_hash_next_idx is the
     *                       next slot). pf_hashes_used says that there is anything in it.
     *   pf_instr:           the instruction that the last fault was for. Faults on the same one are its retries.
     *   pf_depth:           how many page faults the thread is in the middle of handling (they nest).
     *   pf_pins:            the frames that the thread's retries of pf_instr have faulted in, each of which has one of
     *                       its soft_pins for this thread. num_pf_pins of them.
     */
#ifndef NDEBUG
    uint32_t pf_progress_hashes[NUM_PF_PROGRESS_HASHES];
    uint8_t prog_hash_next_idx;
    bool pf_hashes_used;
#endif

    uint8_t pf_depth;
    uint8_t num_pf_pins;
    size_t pf_instr;
    struct phys_page* pf_pins[ARCH_WORST_CASE_MAX_PAGES_TO_PROGRESS_INSTR];
};

struct thread* KeCreateThreadEx(struct vas* vas, void(*entry)(void*), void* context, size_t kstack_size);
struct thread* KeCreateThread(struct vas* vas, void(*entry)(void*), void* context);
uint8_t KeGetThreadPriority(struct thread* thr);
void KeSetThreadPriority(struct thread* thr, uint8_t priority);

size_t KeGetCurrentThreadKernelStackRemaining(void);

/*
 * Kernel stacks only have memory for the part that is in use, and that part is mapped by these two, not by page
 * faults: an x86 fault in kernel mode pushes its frame on the stack, so a fault with the stack pointer in a page
 * that isn't there is a double fault. The top page is mapped when the thread is made, and that is all that most
 * threads ever use. A path that may go deeper than that has to say so first:
 *
 * KeEnsureKernelStack(bytes) makes sure that there is memory for 'bytes' of stack below the caller (plus a little
 * slack, so that it and an interrupt that arrives still have somewhere to run). It does nothing but compare two
 * numbers if there already is, so it is fine for hot paths. It panics, with a reason, if that isn't left in the
 * stack: where the alternative would be a double fault or running into someone else's memory. 
 * 
 * Call it where a path starts: a system call, a call down to user mode, anything that is known to use a lot. It
 * covers the code below it until it returns, but the caller should be well within what was there from the 
 * last time (the slack is for this function's own stack, not for the caller's use).
 *
 * KeTrimKernelStack() gives back what isn't being used. Everything below the stack pointer is dead, so it frees
 * the pages that are wholly below the caller, leaving a margin. Only whole pages go, and not the top one. It is quick
 * to see that it has nothing to do, so it can go anywhere a thread comes back up from a deep call, or goes idle.
 * (What was freed is mapped again by the next Ensure, so code after it that goes deeper than the margin has to
 * Ensure first, as it would have anyway.) It never sleeps and takes no locks that others do. Returns the number
 * of pages freed.
 *
 * Both do nothing for a stack that isn't managed: the first thread's, and the small ones from the heap.
 */
int KeEnsureKernelStack(size_t bytes);
void KeEnsureKernelStackCritical(size_t bytes);
size_t KeTrimKernelStack(void);

struct thread* KeGetCurrentThread(void);
void KeBlockThread(void);
void KeUnblockThread(struct thread* thr, int retv);

void KeInitThread();

/* Floating point and SIMD state, which a thread gets lazily. See task/fpu.c. */
void KeFpuSwitchOut(struct thread* old_thr);
bool KeHandleFpuUnavailable(bool from_kernel);
void KeFpuFreeThreadState(struct thread* thr);
void KeSetKernelFpuAllowed(bool allowed);

/*
 * Calls `entry(ctxt)` in user mode (e.g. a window procedure), on the user stack
 * of the current thread, and waits for it to return. `entry` and `ctxt` must be
 * user addresses. Only usable by threads with a user VAS.
 *
 * Returns 0 if the function was called, in which case `*result` (if not NULL) is
 * what it returned, or an errno (and `*result` is untouched) if it could not be
 * called.
 */
int KeCallOnLowSide(int(*entry)(void*), void* ctxt, int* result);

/* Called by the low side entry/exit assembly (arch/.../lowside.s) only. */
int KeRegisterLowSideEntry(size_t kernel_resume_esp);
void KeProcessResumeHighSide(size_t old_kernel_resume_esp);

/*
 * Terminating a thread.
 *
 * KeTerminateThread(KeGetCurrentThread()) ends the calling thread, and doesn't come back (a thread that returns from the
 * function that it was started with does the same). It is switched away from for the last time, and what it had that
 * can't be given back while it is still running on it (its kernel stack, above all) is the work of
 * KeCleanupTerminatedThread(), which is run by the thread that deals with the system messages when it gets
 * SYSMSG_THREAD_TERM, sent from here. Whoever has a reference to the thread (KeWaitForThreadTermination() needs one) can
 * still look at the thread object after that, but it has no stack.
 *
 * For any other thread, it can't be stopped where it is (it may be in the kernel, waiting for something, with things
 * held that only it can give back): it is marked (TF_MARKED_TERMINATION) and woken if it is waiting (the wait returns
 * EINTR), and it ends itself at the next place that it looks, which is KeCheckProcessRemoteTermination(). Returns 0, or
 * EALREADY if it has terminated already.
 */
void KeCleanupTerminatedThread(struct thread* thr);

/* Only for thread_setup.s: what a thread that has returned from its function runs. Doesn't return. */
_Noreturn void KeThreadReturned(void);

int KeTerminateThread(struct thread* thr);

/*
 * The end of the calling thread, for when the caller holds the scheduler lock (once) and has something to do under it before
 * the thread is gone: nothing else can run until the thread has been switched away from. Doesn't return.
 * KeTerminateThread() on the calling thread does not do this (it takes the lock itself, so it would not switch away
 * with the caller's hold still there, and it would come back).
 */
_Noreturn void KeTerminateCurrentThreadLocked(void);

/* Waits until `thr` has terminated (returns 0), or the timeout (an error). The caller must have a reference to it. */
int KeWaitForThreadTermination(struct thread* thr, int64_t timeout);

/*
 * For a thread to call at a point that it is safe to end it from (nothing held, and nothing half done), to see if another
 * thread has asked it to terminate. It doesn't return if so. Most of the kernel's own threads never need it.
 */
void KeCheckProcessRemoteTermination(void);
