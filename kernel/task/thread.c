#include <common.h>
#include <thread.h>
#include <obj.h>
#include <scheduler.h>
#include <heap.h>
#include <vmm.h>
#include <errno.h>
#include <arch.h>
#include <log.h>

#define KSTACK_SIZE     (1024 * 8)
#define USTACK_SIZE     (1024 * 16)

#define KSTACK_MIN_REMAINING_ON_LOW_RECURSION     (1024 * 4)

export size_t KeGetCurrentThreadKernelStackRemaining(void) {
    struct thread* thr = KeGetCurrentThread();
    size_t stack_current = (size_t) &thr;
    return stack_current - thr->kernel_stack_base;
}

export void KeSetLastUserError(int err) {
    KeGetCurrentThread()->last_error = err;
}

export struct thread* KeCreateThreadEx(struct vas* vas, void(*entry)(void*), void* context, size_t kstack_size) {
    struct thread* thr = AllocHeap(sizeof(struct thread));
    if (thr == NULL) {
        return NULL;
    }
    KeInitObject(thr, OBJ_THREAD);

	KeRefObject(vas);
    thr->vas = vas;

    if (entry == NULL) {
        /*
         * The first kernel task continues to use its own special stack.
         * Luckily, it won't ever be terminated, so we don't need to worry about
         * cleanup of the not-through-the-VMM stack. 
         * 
         * Set to dummy values so if one day we get a crash related to this, we
         * can tell the reason.
         */
        thr->kernel_stack_top = 0xBEEFBEAD;
        thr->kernel_stack_size = ArchGetBootThreadStackSize();
		thr->kernel_stack_base = ArchGetBootThreadStackBase();

    } else {
        thr->kernel_stack_size = kstack_size;
        size_t kernel_stack_bottom;
        if (kstack_size < PAGE_SIZE) {
            kernel_stack_bottom = (size_t) AllocHeap(thr->kernel_stack_size);
        } else {
            kernel_stack_bottom = (size_t) KeAllocAnonMemory(thr->kernel_stack_size, VP_WRITE);
        }
        if (kernel_stack_bottom == 0) {
            FreeHeap(thr);
			KeDerefObject(vas);
            return NULL;
        }
		thr->kernel_stack_base = kernel_stack_bottom;
        thr->kernel_stack_top = kernel_stack_bottom + thr->kernel_stack_size;
    }
    
    thr->next_ready = NULL;
    thr->flags = 0;
	thr->last_time_scheduled = 0;
    thr->next_waiting_timer = NULL;
    thr->next_waiting_sem = NULL;
    thr->waiting_sem_or_clot = NULL;
	thr->quanta = 10;
    thr->priority = PRIORITY_NORMAL;
    thr->low_side_recursion_count = 0;
    thr->block_return_val = 0;
    thr->wakeup_time_ns = 0;
    thr->affinity_bitmask = -1;     /* all processors */
    thr->idling = false;
    thr->irq_disable_counter = 2;   /* BeginThread does TWO pops to IF state */
    thr->saved_interrupt_enabled = true;
	KeInitStaticMutex(&thr->termination_wait_gate);
    
    if (vas != KeGetKernelVas()) {
		/* Set up the user stack - but we don't use it yet as all user threads start in kernel mode. */
        thr->user_stack_base = (size_t) KeAllocAnonMemory(USTACK_SIZE, VP_WRITE | VP_USER);
        if (thr->user_stack_base == 0) {
			/* Error - need to free any memory we allocated earlier for the kernel stack. */
            if (entry != NULL) {
                size_t kernel_stack_bottom = thr->kernel_stack_top - thr->kernel_stack_size;
                if (thr->kernel_stack_size < PAGE_SIZE) {
                    FreeHeap((void*) kernel_stack_bottom);
                } else {
                    KeFreeMemory((void*) kernel_stack_bottom, thr->kernel_stack_size);
                }
            }
            FreeHeap(thr);
			KeDerefObject(vas);
            return NULL;
        }
    }
	thr->stack_pointer = thr->kernel_stack_top;
    thr->recent_user_stack = thr->user_stack_base + USTACK_SIZE;

    if (entry != NULL) {
        /* Skip for initial kernel thread, we're not really entering it. */
        ArchSetupNewThreadEntry(thr, entry, context);
    }
    KeAcquireScheduler();
    KeUnblockThread(thr, 0);
    KeReleaseScheduler();

    return thr;
}

export struct thread* KeCreateThread(struct vas* vas, void(*entry)(void*), void* context) {
    return KeCreateThreadEx(vas, entry, context, KSTACK_SIZE);
}

export uint8_t KeGetThreadPriority(struct thread* thr) {
    KeAcquireScheduler();
    uint8_t retv = thr->priority;
    KeReleaseScheduler();
    return retv;
}

export void KeSetThreadPriority(struct thread* thr, uint8_t priority) {
    KeAcquireScheduler();
    thr->priority = priority;
    KeReleaseScheduler();
}

static void KeCleanupThread(void* _thr) {
    struct thread* thr = _thr;
    FreeHeap(thr);
}

/* called by mainloop thr on SYSMSG_THREAD_TERM */
void KeCleanupTerminatedThread(struct thread* thr) {
	assert(thr != KeGetCurrentThread());
	if (thr->process != NULL) {
		KeRemoveTerminatedThreadFromProcess(thr);		/* this must also remove a ref from the process */
	}
	KeDerefObject(thr->vas);
	if (thr->user_stack_base != 0) {
		KeFreeMemory(thr->user_stack_base);
	}
	/* TODO: bye-bye kernel stack too */
	KeDerefObject(thr);		/* the one added on KeCreateThread */
}

export int KeWaitForThreadTermination(struct thread* thr, int64_t timeout) {
	/* caller needs to already own a ref to `thr`. which it must, otherwise how did it get `thr`? */
	
	/* we've got the ref now, so the thread can't be 'deleted', but it might have terminated */
	int res = KeAcquireMutex(&thr->termination_wait_gate, timeout);
	if (res == 0) {
		/* The thread terminated, or was already terminated! Release so someone else can pass the gate. */
		KeReleaseMutex(&thr->termination_wait_gate);
		return 0;
	} else {
		return res;
	}
}

/* Threads must call this to process other threads telling us to terminate, at a point that is safe. */
/* Tbf, most kernel threads will never terminate. Generally, it's probably just going to be called at
 * the end of syscall handling, as users cause kernel to block due to a syscall (e.g. read()), so at end
 * of syscall it can check this instead of going back to user. 
 *
 * Can probably also call this on SwitchToThread on the incoming thread *IF AND ONLY IF* that thread is going
 * to resume in user mode. This way, the user never runs code after being requested to terminate, but the kernel
 * will continue anything it was up to in kernel mode.
 */
export void KeCheckProcessRemoteTermination(void) {
	KeAcquireScheduler();
	bool term = !!(thr->flags & TF_MARKED_TERMINATION);
	KeReleaseScheduler();
	if (term) {
		KeTerminateThread(KeGetCurrentThread());
	}
}

export uint64_t KeGetThreadInactivityTime(struct thread* thr) {
	if (thr == KeGetCurrentThread()) {
		return 0;
	}
	KeAcquireScheduler();
	uint64_t time;
	if (thr->state == THREAD_STATE_RUNNING) {
		time = 0;
	} else {
		time = KeGetTimeSinceBoot() - last_time_scheduled; 
	}
	KeReleaseScheduler();
	return time;
}

export int KeTerminateThread(struct thread* thr) {
	KeAcquireScheduler();
	if (thr->state == THREAD_STATE_TERMINATED) {
		KeReleaseScheduler();
		return EALREADY;
	}
	if (thr->flags & TF_DELAY_TERMINATE) {
		thr->flags |= TF_MARKED_TERMINATION;
		KeReleaseScheduler();
		return 0;
	}
	if (thr != KeGetCurrentThread()) {
		/* It might be blocked in the kernel for kernel stuff. We can't just rip that out and terminate non-gracefully.
		 * Instead, force wake it, and then next time it is 'safe' it will check the TF_MARKED_TERMINATION flag and stop. */
		if (thr->state == THREAD_STATE_BLOCKED) {
			KeUnblockThread(thr, EINTR);
		}
		thr->flags |= TF_MARKED_TERMINATION;
		KeReleaseScheduler();
		return 0;
	}
	KeBlockThread();
	thr->flags &= ~TF_MARKED_TERMINATION;
	thr->state = THREAD_STATE_TERMINATED;		/* KeBlockThread sets to THREAD_STATE_BLOCKED, overwrite that */ 
	/* send SYSMSG_THREAD_TERM */
	KeReleaseMutex(&thr->termination_wait_gate);
												/* TODO: if this reaches 0, somehow can we do the cleanup outside the scheduler lock? the problem is after KeReleaseScheduler the thread
												   is terminated. maybe could push to a queue and someone else does it? */
	KeReleaseScheduler();
	return 0;
}

void KeStartDelayTermination(void) {
    KeAcquireScheduler();
    /* TODO: probably some process-side things too once that's implemented */
    struct thread* thr = KeGetCurrentThread();
    KeRefObject(thr);
    thr->flags |= TF_DELAY_TERMINATE;
    KeReleaseScheduler();
}

void KeEndDelayTermination(void) {
     KeAcquireScheduler();
    /* TODO: probably some process-side things too once that's implemented */
    struct thread* thr = KeGetCurrentThread();
    thr->flags &= ~TF_DELAY_TERMINATE;
    bool terminate_now = !!(thr->flags & TF_MARKED_TERMINATION);
    KeDerefObject(thr);			/* added by KeStartDelayTermination */
    KeReleaseScheduler();
	if (terminate_now) {
		KeTerminateThread();
	}
}

pageable void KeInitThread(void) { 
    KeRegisterObjectType(OBJ_THREAD, KeCleanupThread);
}

int KeRegisterLowSideEntry(size_t kernel_resume_esp) {
    size_t kstack_remaining = KeGetCurrentThreadKernelStackRemaining();
	if (kstack_remaining < KSTACK_MIN_REMAINING_ON_LOW_RECURSION) {
		return ENOMEM;
	}
	struct thread* thr = KeGetCurrentThread();
    if (thr->low_side_recursion_count < 8) {
		thr->low_side_recursion_count++;
	} else {
		return EOVERFLOW;
	}
	thr->kernel_stack_top = kernel_resume_esp;
	return 0;
}

void KeProcessResumeHighSide(size_t old_kernel_resume_esp) {
	struct thread* thr = KeGetCurrentThread();
    if (thr->low_side_recursion_count == 0) {
        // TODO: panic
        return;
    }
	thr->kernel_stack_top = old_kernel_resume_esp;
	thr->low_side_recursion_count--;
}

int KeCallOnLowSide(void(*entry)(void*), void* ctxt) {
	struct thread* thr = KeGetCurrentThread();
    if (KeGetCurrentVas() == KeGetKernelVas()) {
        /* Require that we have a user VAS - otherwise `recent_user_stack` not 
         * initialised. */
        return EINVAL;
    }
	return ArchCallOnLowSide(entry, thr->recent_user_stack, ctxt, thr);
}
