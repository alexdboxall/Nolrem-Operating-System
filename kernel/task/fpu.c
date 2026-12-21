/*
 * Switching floating point (and SIMD) state between threads. This is the part that doesn't depend on the
 * architecture: what the registers are and how they are saved is in the Arch...() functions (arch.h).
 *
 * The rules are:
 *
 *  - A thread gets no state of its own until the first time it uses the registers. Most threads never do, and
 *    for those it costs nothing but a pointer that is NULL.
 *
 *  - The CPU is made to fault on use of the registers (the "trap") whenever the running thread doesn't have its
 *    state in them. So the trap is clear exactly when the running thread has 'fpu_live' set. Coming into a
 *    thread needs no work at all, and the first use faults and arrives in KeHandleFpuUnavailable().
 *
 *  - Going out of a thread that is live saves its registers to its area, and turns the trap back on. A thread
 *    that didn't touch them since it came in is never saved or loaded, so not touching them again is free.
 *    (It can't be loaded when it comes in instead, as there is no telling that it is going to use them. What it
 *    costs a thread that uses them every time slice is the fault, which is little next to the save.)
 *
 *  - There is no 'owner' left in the registers after a switch: the state is always saved at the switch, while
 *    the scheduler lock stops another CPU picking the thread up. So a thread is free to run on any CPU.
 *
 * Code in ring 0 isn't expected to use the registers at all, and one that does has to say so first with
 * KeSetKernelFpuAllowed(). Otherwise a fault from it is a bug: it would be changing the state of whichever thread
 * (or interrupt) happened to be using them. Interrupt handlers must never allow it.
 */

#include <common.h>
#include <thread.h>
#include <arch.h>
#include <heap.h>
#include <panic.h>
#include <log.h>
#include <assert.h>

/*
 * Called from the scheduler as it leaves a thread (with the scheduler lock held and interrupts off), before the
 * stack is changed.
 */
void KeFpuSwitchOut(struct thread* old_thr) {
    if (!old_thr->fpu_live) {
        return;
    }
    ArchFpuSave(old_thr->fpu_state);
    old_thr->fpu_live = false;
    ArchFpuTrapOnUse(true);
}

/*
 * The thread that is running has used the registers, and the trap went off. Gives it its state, if it is the first
 * time, and puts that in the registers. Runs with interrupts off, from the exception.
 *
 * Returns false if there is no such thing as the registers on this CPU, in which case it's an invalid instruction
 * as far as anyone is concerned and the caller has to deal with that.
 */
bool KeHandleFpuUnavailable(bool from_kernel) {
    if (!ArchFpuSupported()) {
        return false;
    }

    struct thread* thr = KeGetCurrentThread();
    if (from_kernel && !(thr->flags & TF_ALLOW_KERNEL_FPU)) {
        KeLogPrintf("FPU used in the kernel, by a thread that hasn't asked to\n");
        KePanic(PANIC_FPU_IN_KERNEL);
    }

    if (thr->fpu_live) {
        /* Should not be possible, as the trap is only on when it isn't. Don't leave it that way though. */
        ArchFpuTrapOnUse(false);
        return true;
    }

    if (thr->fpu_state == NULL) {
        /*
         * Done with the trap still on, as this is able to wait (and then a thread that is not live may be what
         * runs). KeFpuSwitchOut() leaves it on for anything that isn't live, so it is right whenever we get back.
         */
        void* area = AllocHeap(ArchFpuStateSize());
        if (area == NULL) {
            /* TODO: kill the thread (process) instead of the machine, when there is a way to. */
            KePanic(PANIC_OUT_OF_MEMORY);
        }
        ArchFpuInitState(area);
        thr->fpu_state = area;
    }

    ArchFpuTrapOnUse(false);
    ArchFpuLoad(thr->fpu_state);
    thr->fpu_live = true;
    return true;
}

/* Gives back a thread's state, when the thread itself is being freed (so it is not live: it was switched out). */
void KeFpuFreeThreadState(struct thread* thr) {
    assert(!thr->fpu_live);
    if (thr->fpu_state != NULL) {
        FreeHeap(thr->fpu_state);
        thr->fpu_state = NULL;
    }
}

/*
 * Lets the current thread use the FPU (or SIMD) from kernel mode, which is otherwise a fatal error. That is for
 * the very rare case that something in the kernel really does want it; the thread's state is then handled like a
 * user thread's. Never to be used in an interrupt handler, or with the scheduler lock held, or in a thread that
 * could be using the registers when an interrupt comes in that does so too.
 */
void KeSetKernelFpuAllowed(bool allowed) {
    struct thread* thr = KeGetCurrentThread();
    if (allowed) {
        thr->flags |= TF_ALLOW_KERNEL_FPU;
    } else {
        thr->flags &= ~TF_ALLOW_KERNEL_FPU;
    }
}
