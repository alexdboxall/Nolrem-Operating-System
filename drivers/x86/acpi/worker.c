#include "glue.h"
#include <common.h>
#include <heap.h>
#include <sem.h>
#include <spinlock.h>
#include <thread.h>
#include <scheduler.h>
#include <vmm.h>
#include <timer.h>
#include <interrupt.h>
#include <log.h>
#include <mutex.h>
#include <errno.h>
#include <stdatomic.h>
#include <module.h>
#include <panic.h>
#include <machine/x86.h>

/*
 * The worker thread: where ACPICA's interrupt handler (the SCI) and everything it asks to have run later (AcpiOsExecute(),
 * which is the GPE methods and the Notify() handlers) is run.
 *
 * ACPICA has no idea what an IRQL is, and its handlers take its locks, evaluate AML (which waits for things, and takes
 * page faults), and so on. None of that can be done from a real interrupt handler. So what the interrupt handler does is
 * as little as it can: it masks the line (the SCI is level triggered, so it would just come straight back, until ACPICA has
 * been in to clear what caused it), notes which line it was, and wakes this thread, which runs ACPICA's handler and then
 * unmasks the line.
 *
 * Nothing in this file is pageable. The interrupt handler can't wait for a page to come in, and nor can anything that has
 * a spinlock (queue_lock and pic_lock keep interrupts off), and the first function of a thread can't until it has called
 * KeBeginNewThread(). What is left is small, so it is all kept (as are the memcpy() and so on in clib.c, which this
 * calls). Everything that these call out to, which is ACPICA, runs on the worker thread with no lock of the kernel held,
 * and may be paged in.
 */

struct work_item {
    struct work_item* next;
    ACPI_OSD_EXEC_CALLBACK function;
    void* context;
};

struct sci_handler {
    ACPI_OSD_HANDLER handler;
    void* context;
};

#define IRQ_COUNT   16      /* the 8259s: that is all that the kernel has */

static struct sem* wake;                    /* a binary event: taken means "nothing to do" */
static struct thread* worker_thread;
static struct spinlock queue_lock;          /* the queue, and the table of handlers */
static struct work_item* queue_head;
static struct work_item* queue_tail;
static struct sci_handler sci_handlers[IRQ_COUNT];
static _Atomic uint16_t pending_irqs;
static _Atomic bool worker_running;
static _Atomic bool worker_stop;
static struct spinlock pic_lock;

int AcpicaEnterStack(void) {
    return KeEnsureKernelStack(ACPICA_STACK_NEEDED);
}

bool AcpicaIsWorkerThread(void) {
    return KeGetCurrentThread() == worker_thread;
}

/* ---- the interrupt line ---- */

static void PicSetMasked(int irq, bool masked) {
    uint16_t port = irq >= 8 ? 0xA1 : 0x21;
    uint8_t bit = (uint8_t) (1 << (irq & 7));

    /* A read and then a write: the lock keeps interrupts off, so that the interrupt handler can't come in between. */
    KeAcquireSpinlock(&pic_lock);
    uint8_t mask = inb(port);
    outb(port, masked ? (mask | bit) : (mask & ~bit));
    KeReleaseSpinlock(&pic_lock);
}

indirect static void AcpicaIrqCatcher(struct x86_regs* regs) {
    int irq = (int) regs->int_no - PIC_IRQ_BASE;
    if (irq < 0 || irq >= IRQ_COUNT) {
        return;
    }
    PicSetMasked(irq, true);
    atomic_fetch_or(&pending_irqs, (uint16_t) (1 << irq));

    /* If it says that it is already woken (EOVERFLOW), that's fine, as the thread has not yet looked. */
    KeReleaseSemChecked(wake);
}

ACPI_STATUS AcpicaAddSciHandler(UINT32 irq, ACPI_OSD_HANDLER handler, void* context) {
    if (irq >= IRQ_COUNT || handler == NULL) {
        return AE_BAD_PARAMETER;
    }

    KeAcquireSpinlock(&queue_lock);
    if (sci_handlers[irq].handler != NULL) {
        KeReleaseSpinlock(&queue_lock);
        return AE_ALREADY_EXISTS;
    }
    sci_handlers[irq].handler = handler;
    sci_handlers[irq].context = context;
    KeReleaseSpinlock(&queue_lock);

    KeRegisterInterruptHandler((int) irq, AcpicaIrqCatcher);
    PicSetMasked((int) irq, false);
    return AE_OK;
}

ACPI_STATUS AcpicaRemoveSciHandler(UINT32 irq, ACPI_OSD_HANDLER handler) {
    if (irq >= IRQ_COUNT || handler == NULL) {
        return AE_BAD_PARAMETER;
    }

    KeAcquireSpinlock(&queue_lock);
    if (sci_handlers[irq].handler == NULL) {
        KeReleaseSpinlock(&queue_lock);
        return AE_NOT_EXIST;
    }
    if (sci_handlers[irq].handler != handler) {
        KeReleaseSpinlock(&queue_lock);
        return AE_BAD_PARAMETER;
    }
    sci_handlers[irq].handler = NULL;
    sci_handlers[irq].context = NULL;
    KeReleaseSpinlock(&queue_lock);

    PicSetMasked((int) irq, true);
    KeRegisterInterruptHandler((int) irq, NULL);
    return AE_OK;
}

/* ---- deferred work ---- */

bool AcpicaQueueWork(ACPI_OSD_EXEC_CALLBACK function, void* context) {
    struct work_item* item = AllocHeap(sizeof(struct work_item));
    if (item == NULL) {
        return false;
    }
    item->next = NULL;
    item->function = function;
    item->context = context;

    KeAcquireSpinlock(&queue_lock);
    if (queue_tail == NULL) {
        queue_head = item;
    } else {
        queue_tail->next = item;
    }
    queue_tail = item;
    KeReleaseSpinlock(&queue_lock);

    KeReleaseSemChecked(wake);
    return true;
}

static struct work_item* PopWork(void) {
    KeAcquireSpinlock(&queue_lock);
    struct work_item* item = queue_head;
    if (item != NULL) {
        queue_head = item->next;
        if (queue_head == NULL) {
            queue_tail = NULL;
        }
    }
    KeReleaseSpinlock(&queue_lock);
    return item;
}

static bool IsIdle(void) {
    KeAcquireSpinlock(&queue_lock);
    bool empty = queue_head == NULL;
    KeReleaseSpinlock(&queue_lock);
    return empty && atomic_load(&pending_irqs) == 0 && !atomic_load(&worker_running);
}

void AcpicaWaitUntilIdle(void) {
    /*
     * From the worker itself this could never finish (whatever it is waiting on can't run until it returns), and it is
     * not what ACPICA is after in that case anyway.
     */
    if (AcpicaIsWorkerThread()) {
        return;
    }
    while (!IsIdle()) {
        KeSleepMilli(1);
    }
}

struct acpi_start_status {
    struct mutex* mtx;
    int res;
};

indirect static void AcpicaWorkerEntry(void* _ctxt) {
    KeBeginNewThread();

    struct acpi_start_status* init_ctxt = (void*) _ctxt;

    int res = AcpicaEnterStack();

    /*
     * If it failed, this thread ends here, and what it started from is about to be closed by whoever is waiting for
     * the mutex. The scheduler lock keeps them from running until this thread is gone (the release wakes them, but
     * can't switch to them while it is held, and KeTerminateThread() lets go of it only by switching away), so
     * that they can't close the module while this is still in it.
     */
    KeAcquireScheduler();
    init_ctxt->res = res;
    KeReleaseMutex(init_ctxt->mtx);
    if (res != 0) {
        KeTerminateCurrentThreadLocked();               /* doesn't return */
    }
    KeReleaseScheduler();

    while (true) {
        KeAcquireSem(wake, TIMEOUT_INFINITE);
        if (atomic_load(&worker_stop)) {
            KeTerminateThread(KeGetCurrentThread());        /* doesn't return */
        }
        atomic_store(&worker_running, true);

        while (true) {
            uint16_t irqs = atomic_exchange(&pending_irqs, 0);
            struct work_item* item = PopWork();
            if (irqs == 0 && item == NULL) {
                break;
            }

            for (int irq = 0; irq < IRQ_COUNT; ++irq) {
                if (!(irqs & (1 << irq))) {
                    continue;
                }

                KeAcquireSpinlock(&queue_lock);
                struct sci_handler h = sci_handlers[irq];
                KeReleaseSpinlock(&queue_lock);

                if (h.handler != NULL) {
                    h.handler(h.context);
                    /* ACPICA has cleared what it was; now it can raise it again. (If it was removed meanwhile, it stays off.) */
                    KeAcquireSpinlock(&queue_lock);
                    bool still_ours = sci_handlers[irq].handler == h.handler;
                    KeReleaseSpinlock(&queue_lock);
                    if (still_ours) {
                        PicSetMasked(irq, false);
                    }
                }
            }

            if (item != NULL) {
                item->function(item->context);
                FreeHeap(item);
            }
        }

        atomic_store(&worker_running, false);
    }
}

bool AcpicaStartWorker(void) {
    KeInitSpinlock(&queue_lock);
    KeInitSpinlock(&pic_lock);

    /* One unit, already taken: the thread waits for someone to give it back. */
    wake = KeCreateSem(1, 1);
    if (wake == NULL) {
        KeLogPrintf("acpi: no memory for the worker\n");
        return false;
    }

    struct mutex* init_mtx = KeCreateMutex();
    if (init_mtx == NULL) {
        KeDerefObject(wake);
        return false;
    }

    int res = KeAcquireMutex(init_mtx, TIMEOUT_INFINITE);
    if (res != 0) {
        KeDerefObject(wake);
        KeDerefObject(init_mtx);
        return false;
    }

    struct acpi_start_status worker_status;
    worker_status.mtx = init_mtx;

    struct thread* thr = KeCreateThreadEx(KeGetKernelVas(), AcpicaWorkerEntry, &worker_status, ACPICA_STACK_SIZE);
    if (thr == NULL) {
        KeLogPrintf("acpi: couldn't start the worker thread\n");
        KeDerefObject(wake);
        KeDerefObject(init_mtx);
        return false;
    }

    /* Wait for worker to release it. */
    res = KeAcquireMutex(init_mtx, TIMEOUT_INFINITE);
    if (res != 0) {
        /* 
         * Not sure how this failed - we'll just leak `init_mtx` for simplicity.
         */
        KeDerefObject(wake);
        return false;
    }

    KeDerefObject(init_mtx);
    if (worker_status.res != 0) {
        KeLogPrintf("acpi: worker thread couldn't start properly\n");
        KeDerefObject(wake);
        return false;
    }

    KeRefObject(thr);       /* for AcpicaStopWorker(): the thread's own is given up by the cleanup after it terminates */
    worker_thread = thr;
    return true;
}

void AcpicaStopWorker(void) {
    if (worker_thread == NULL) {
        return;
    }
    atomic_store(&worker_stop, true);
    KeReleaseSemChecked(wake);
    /* The thread lets go of the gate as it is switched away from for the last time, so after this it is no longer in the module. */
    KeWaitForThreadTermination(worker_thread, TIMEOUT_INFINITE);
    KeDerefObject(worker_thread);
    worker_thread = NULL;
}

_Noreturn void AcpicaUnloadAndTerminate(void) {
    /*
     * The request is made, and the thread ends, without the scheduler lock being let go of in between: what closes the
     * module (which can be any time after the request, and it is the module's code that this is running) can't run
     * until this thread has been switched away from for the last time (see KeTerminateThread()).
     */
    KeAcquireScheduler();
    KeRequestModuleUnload((const void*) AcpicaUnloadAndTerminate);
    KeTerminateCurrentThreadLocked();
}
