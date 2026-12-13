#pragma once

#include <obj.h>

struct sem;

#define THREAD_STATE_RUNNING    0
#define THREAD_STATE_READY      1
#define THREAD_STATE_BLOCKED    2

#define PRIORITY_MAX            0
#define PRIORITY_HIGH           10
#define PRIORITY_NORMAL         128
#define PRIORITY_LOW            240
#define PRIORITY_IDLE           255

#define TF_DELAY_TERMINATE      (1 << 0)
#define TF_MARKED_TERMINATION   (1 << 1)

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
    uint8_t low_side_recursion_count;
    int low_side_result;        /* what the user function returned, set just before the resume */
    uint8_t state;
    uint8_t priority;
    bool idling;
    int block_return_val;

    struct thread* next_ready;
    struct thread* next_waiting_sem;
    struct thread* next_waiting_timer;
    void* waiting_sem_or_clot;
    uint64_t wakeup_time_ns;

    uint32_t affinity_bitmask;

    uint32_t irq_disable_counter;
    bool saved_interrupt_enabled;

    int last_error;
    int flags;

    /*
     * Added to the end, so the offsets that the assembly relies on (above) stay where they are.
     *
     * A 'managed' kernel stack is one from KeAllocKernelStack(): its address range is all reserved, but only
     * [kstack_committed_low, top) has memory behind it. See KeEnsureKernelStack().
     */
    bool kstack_managed;
    size_t kstack_committed_low;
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
void KeEnsureKernelStack(size_t bytes);
size_t KeTrimKernelStack(void);

struct thread* KeGetCurrentThread(void);
void KeBlockThread(void);
void KeUnblockThread(struct thread* thr, int retv);

void KeInitThread();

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
 * Can be used for the kernel side of system calls (or elsewhere), to ensure we 
 * don't get terminated in between allocating an object and registering it to
 * the process.
 */
void KeStartDelayTermination(void);
void KeEndDelayTermination(void);
