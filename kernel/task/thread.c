#include <common.h>
#include <thread.h>
#include <obj.h>
#include <scheduler.h>
#include <heap.h>
#include <vmm.h>
#include <errno.h>
#include <arch.h>
#include <log.h>
#include <panic.h>
#include <kstack.h>
#include <timer.h>
#include <phys.h>
#include <assert.h>
#include <string.h>
#include <mutex.h>

/* How much address space each kernel stack gets. Only what is in use is backed by memory (see KeEnsureKernelStack). */
#define KSTACK_SIZE     (1024 * 32)
#define USTACK_SIZE     (1024 * 16)

#define KSTACK_MIN_REMAINING_ON_LOW_RECURSION     (1024 * 3)

#define KSTACK_SLACK                  512
#define KSTACK_TRIM_KEEP              (2048 + KSTACK_SLACK)

/*
 * These two take the thread and stack pointer as arguments, so that the callers (which pass their own frame) are 
 * thin, and so that the logic can be tested with any stack pointer.
 */
static int KeEnsureStackFrom(struct thread* thr, size_t sp, size_t bytes) {
    if (thr == NULL || !thr->kstack_managed) {
        /* These are the boot stacks, not an 'assertion error', so return 0. */
        return 0;
    }
    size_t base = thr->kernel_stack_base;
    if (sp <= base || sp > base + thr->kernel_stack_size) {
        return 0;         /* not on its own stack, so there is nothing we can say about what is below */
    }
    size_t needed = bytes + KSTACK_SLACK;
    if (bytes > thr->kernel_stack_size || sp - base < needed) {
        KePanic(PANIC_KERNEL_STACK_OVERFLOW);
    }
    size_t lowest = sp - needed;
    if (lowest >= thr->kstack_committed_low) {
        return 0;         /* the usual case */
    }

    /* Whole pages, down to the one that holds the lowest byte, one at a time so that what is mapped never has a gap. */
    size_t target = lowest & ~(size_t) (PAGE_SIZE - 1);
    while (thr->kstack_committed_low > target) {
        int res = KeMapKernelStackPage(thr->kstack_committed_low - PAGE_SIZE);
        if (res != 0) {
            return res;
        }
        thr->kstack_committed_low -= PAGE_SIZE;
    }
    return 0;
}

static size_t KeTrimStackFrom(struct thread* thr, size_t sp) {
    if (thr == NULL || !thr->kstack_managed) {
        return 0;
    }
    size_t base = thr->kernel_stack_base;
    size_t top = base + thr->kernel_stack_size;
    if (sp <= base || sp > top || sp < thr->kstack_committed_low || sp < base + KSTACK_TRIM_KEEP) {
        return 0;
    }

    /* The quick check: is there even a margin's worth mapped below us? Nearly every call stops here. */
    size_t spare = sp - thr->kstack_committed_low;
    if (spare <= KSTACK_TRIM_KEEP) {
        return 0;
    }

    /*
     * Memory is wanted back more when there isn't much left: then every page counts, and only the margin stays. 
     * Otherwise a page more is kept, so that a thread that goes up and down over a page boundary (every system call
     * does) isn't mapping and unmapping it each time.
     */
    size_t keep = KSTACK_TRIM_KEEP;
    if (!KeIsMemoryRunningLow()) {
        keep += PAGE_SIZE;
    }
    if (sp < base + keep) {
        return 0;
    }

    /* Whole pages that are below the keep point. The top page is never one of them, as sp is within it or below. */
    size_t cut = (sp - keep) & ~(size_t) (PAGE_SIZE - 1);
    if (cut > top - PAGE_SIZE) {
        cut = top - PAGE_SIZE;
    }
    if (cut <= thr->kstack_committed_low) {
        return 0;
    }
    size_t freed = KeUnmapKernelStackPages(thr->kstack_committed_low, cut);
    thr->kstack_committed_low = cut;
    return freed;
}

/*
 * For the stack of what is run to bring a page in (the fault handler, and what it calls for the I/O, a reload or a
 * decompression): the pages come from the part of the free pool that is kept for that, and when even those are not
 * there is nothing to do but stop, as the fault can't be failed.
 */
void KeEnsureKernelStackCritical(size_t bytes) {
    KeEnterMemoryBypass();
    int res = KeEnsureStackFrom(KeGetCurrentThread(), (size_t) __builtin_frame_address(0), bytes);
    KeLeaveMemoryBypass();
    if (res != 0) {
        KePanic(PANIC_OUT_OF_MEMORY);
    }
}

export int KeEnsureKernelStack(size_t bytes) {
    return KeEnsureStackFrom(KeGetCurrentThread(), (size_t) __builtin_frame_address(0), bytes);
}

export size_t KeTrimKernelStack(void) {
    return KeTrimStackFrom(KeGetCurrentThread(), (size_t) __builtin_frame_address(0));
}

export size_t KeGetCurrentThreadKernelStackRemaining(void) {
    struct thread* thr = KeGetCurrentThread();
    size_t stack_current = (size_t) &thr;
    return stack_current - thr->kernel_stack_base;
}

export void KeSetLastUserError(int err) {
    KeGetCurrentThread()->last_error = err;
}

static struct thread* all_threads_head = NULL;

export struct thread* KeCreateThreadEx(struct vas* vas, void(*entry)(void*), void* context, size_t kstack_size) {
    struct thread* thr = AllocHeap(sizeof(struct thread));
    if (thr == NULL) {
        return NULL;
    }
    /* Heap memory that has been used before holds 0xCC, and not every field is set below (user_stack_base is only
       set for threads with a user stack, so kernel threads had garbage there; last_error and the time totals were
       never set at all). */
    memset(thr, 0, sizeof(*thr));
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
        thr->kstack_managed = false;
        thr->kstack_committed_low = 0;

    } else {
        size_t kernel_stack_bottom;
        if (kstack_size < PAGE_SIZE) {
            /* Too small to be worth anything but the heap. These are within their one page, so nothing to manage. */
            kernel_stack_bottom = (size_t) AllocHeap(kstack_size);
            thr->kstack_managed = false;
            thr->kstack_heap = true;
        } else {
            /* Whole pages, so that the top is on a page boundary like the base. */
            kstack_size = (kstack_size + PAGE_SIZE - 1) & ~(size_t) (PAGE_SIZE - 1);
            kernel_stack_bottom = KeAllocKernelStack(kstack_size);
            thr->kstack_managed = true;
        }
        /* Both AllocHeap() and KeAllocKernelStack() can return 0 on fail. */
        if (kernel_stack_bottom == 0) {
            FreeHeap(thr);
			KeDerefObject(vas);
            return NULL;
        }
        thr->kernel_stack_size = kstack_size;
		thr->kernel_stack_base = kernel_stack_bottom;
        thr->kernel_stack_top = kernel_stack_bottom + kstack_size;
        thr->kstack_committed_low = thr->kernel_stack_top - PAGE_SIZE;      /* the top page only */
    }
    
    thr->next_ready = NULL;
    thr->flags = 0;
    thr->fpu_live = false;
    thr->fpu_state = NULL;
    /* (thr->pf_progress_hashes, thr->pf_hashes_used and thr->pf_pins are cleared by the memset above) */
    thr->pf_depth = 0;
    thr->num_pf_pins = 0;
    thr->pf_instr = 0;
    thr->mem_bypass = 0;
    thr->mem_emergency = 0;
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
    thr->process = NULL;
	KeInitStaticMutex(&thr->termination_wait_gate);
	/*
	 * The gate is held until the thread terminates (KeTerminateThread releases it), which is what makes
	 * KeWaitForThreadTermination() wait. A mutex starts out free, so without this a wait on a running thread
	 * returned at once, and the release on termination took its count below zero.
	 * Never blocks: nobody else has seen the thread yet.
	 */
	KeAcquireMutex(&thr->termination_wait_gate, TIMEOUT_INFINITE);
    
    if (vas != KeGetKernelVas()) {
		/* Set up the user stack - but we don't use it yet as all user threads start in kernel mode. */
        thr->user_stack_base = (size_t) KeAllocAnonMemory(USTACK_SIZE, VP_WRITE | VP_USER);
        if (thr->user_stack_base == 0) {
			/* Error - need to free any memory we allocated earlier for the kernel stack. */
            if (entry != NULL) {
                if (thr->kstack_managed) {
                    KeFreeKernelStack(thr->kernel_stack_base, thr->kernel_stack_size);
                } else {
                    FreeHeap((void*) thr->kernel_stack_base);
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
    /* Add the thread to the 'all threads' list. */
    thr->next_all = all_threads_head;
    all_threads_head = thr;

    /* Start the thread. */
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

indirect static void KeCleanupThread(void* _thr) {
    struct thread* thr = _thr;
    KeFpuFreeThreadState(thr);
    FreeHeap(thr);
}

/*
 * Called by the thread that deals with the system messages, on SYSMSG_THREAD_TERM. The message was sent with the scheduler
 * lock held, and that is not let go of until the thread has been switched away from for good, so by now it is not running
 * on any CPU. The one way that it can still be using its stack is that a CPU is idling on it (see KeIdleUntilRunnable():
 * the last thread to run, when nothing else was ready, stays on its stack until something is). That ends as soon as that
 * CPU has something to run, and since this is running, it is another CPU, so this can wait for it.
 */
export void KeCleanupTerminatedThread(struct thread* thr) {
	assert(thr != KeGetCurrentThread());

    KeAcquireScheduler();
    /* Remove from the all threads list. */
    struct thread* curr = all_threads_head;
    struct thread* prev = NULL;
    while (curr) {
        if (curr == thr) {
            if (curr == all_threads_head) {
                all_threads_head = all_threads_head->next_all;
            } else {
                prev->next_all = curr->next_all;
            }
            break;
        }
        prev = curr;
        curr = curr->next_all;
    }
    KeReleaseScheduler();

	while (true) {
		KeAcquireScheduler();
		bool in_use = thr->idling;
		KeReleaseScheduler();
		if (!in_use) {
			break;
		}
		KeSleepMilli(1);
	}

	KeReleaseThreadDiscardPins(thr);		/* it can't fault any more, and its frames shouldn't stay pinned */
	if (thr->process != NULL) {
		//KeRemoveTerminatedThreadFromProcess(thr);		/* this must also remove a ref from the process */
	}
	if (thr->user_stack_base != 0) {
		//KeFreeMemory(thr->user_stack_base, SIZE);		/* TODO: it is in the address space of the thread, which this is not running in */
	}

	/* The kernel stack. (The first thread's is the boot stack, which is neither of these, and is never given back.) */
	if (thr->kstack_managed) {
		KeFreeKernelStack(thr->kernel_stack_base, thr->kernel_stack_size);
	} else if (thr->kstack_heap) {
		FreeHeap((void*) thr->kernel_stack_base);
	}
	thr->kernel_stack_base = 0;
	thr->kernel_stack_top = 0;
	thr->kernel_stack_size = 0;
	thr->kstack_committed_low = 0;
	thr->kstack_managed = false;
	thr->kstack_heap = false;

	KeDerefObject(thr->vas);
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
    struct thread* thr = KeGetCurrentThread();
	KeAcquireScheduler();
	bool term = !!(thr->flags & TF_MARKED_TERMINATION);
	KeReleaseScheduler();
	if (term) {
		KeTerminateThread(thr);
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
		time = KeGetTimeSinceBoot() - thr->last_time_scheduled; 
	}
	KeReleaseScheduler();
	return time;
}

/*
 * The end of the calling thread, for a caller that already holds the scheduler lock (once: it is the release at the
 * end of this that does the switch away, and it can't if there is another one outstanding). Nothing lets go of the
 * lock until the thread is switched away from, and it doesn't come back. That is also what keeps SYSMSG_THREAD_TERM from
 * being dealt with before then: it takes the lock to get from where it was sent to the system message box, and the thread
 * that cleans up is the one that reads that box. So a caller that has done something that has to happen before the thread
 * is gone, and that the rest of the system can't be allowed to see happen too early (closing the module that the thread's
 * code is in, say), can do it under the lock first.
 */
export _Noreturn void KeTerminateCurrentThreadLocked(void) {
	struct thread* thr = KeGetCurrentThread();
	KeAssertSchedulerHeld();
	KeBlockThread();
	thr->flags &= ~TF_MARKED_TERMINATION;
	thr->state = THREAD_STATE_TERMINATED;		/* KeBlockThread sets to THREAD_STATE_BLOCKED, overwrite that */
	KePostMessageIrq((struct msg) {
		.type = SYSMSG_THREAD_TERM,
		.p_arg = thr
	});
	KeReleaseMutex(&thr->termination_wait_gate);	/* those waiting for it to terminate are woken */
	KeReleaseScheduler();

	/* Not reached: the switch away from this thread happened in the release, and nothing makes a terminated thread run again. */
	KePanic(PANIC_ASSERTION_FAILURE);
}

export int KeTerminateThread(struct thread* thr) {
	KeAcquireScheduler();
	if (thr->state == THREAD_STATE_TERMINATED) {
		KeReleaseScheduler();
		return EALREADY;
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
	KeTerminateCurrentThreadLocked();
}

/* What a thread that returns from the function it was started with calls (see thread_setup.s), instead of running off the end of its stack. */
_Noreturn void KeThreadReturned(void) {
	KeTerminateThread(KeGetCurrentThread());
	KePanic(PANIC_ASSERTION_FAILURE);
}

pageable void KeInitThread(void) { 
    KeRegisterObjectType(OBJ_THREAD, KeCleanupThread);
}

/*
 * `kernel_resume_esp` is the kernel stack pointer that the matching
 * KeProcessResumeHighSide will return to. Until then it is the new top of the
 * kernel stack, i.e. where the next user -> kernel transition (a system call from
 * the user function, an interrupt, a fault...) must start building its frame,
 * so it can't clobber the frames of the calls that are waiting for us.
 *
 * Nothing is changed unless this returns 0.
 */
int KeRegisterLowSideEntry(size_t kernel_resume_esp) {
    size_t kstack_remaining = KeGetCurrentThreadKernelStackRemaining();
	if (kstack_remaining < KSTACK_MIN_REMAINING_ON_LOW_RECURSION) {
		return ENOMEM;
	}
	struct thread* thr = KeGetCurrentThread();
    if (thr->low_side_recursion_count >= 8) {
		return EOVERFLOW;
	}
	thr->low_side_recursion_count++;
	thr->kernel_stack_top = kernel_resume_esp;
	ArchSetKernelEntryStack(kernel_resume_esp);
	return 0;
}

void KeProcessResumeHighSide(size_t old_kernel_resume_esp) {
	struct thread* thr = KeGetCurrentThread();
    if (thr->low_side_recursion_count == 0) {
        /* The `int 0x61` handler checks this before it gets here, so there is 
         * no valid stack to resume to, and nothing safe to do. */
        KePanic(PANIC_ASSERTION_FAILURE);
    }
	thr->kernel_stack_top = old_kernel_resume_esp;
	ArchSetKernelEntryStack(old_kernel_resume_esp);
	thr->low_side_recursion_count--;
}

export int KeCallOnLowSide(int(*entry)(void*), void* ctxt, int* result) {
	struct thread* thr = KeGetCurrentThread();
    if (KeGetCurrentVas() == KeGetKernelVas()) {
        /* Require that we have a user VAS - otherwise `recent_user_stack` not 
         * initialised. */
        return EINVAL;
    }
	/*
	 * The CPU's entry back from user mode (a system call, or an interrupt) pushes onto the stack below here, as
	 * does everything up to the first Ensure of the system call, so it needs to be there first.
	 */
	int err = KeEnsureKernelStack(4096);
    if (err != 0) {
        return err;
    }
	err = ArchCallOnLowSide(entry, thr->recent_user_stack, ctxt, thr);
	if (err == 0 && result != NULL) {
		*result = thr->low_side_result;
	}
	return err;
}
