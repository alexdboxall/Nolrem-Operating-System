#include <common.h>
#include <thread.h>
#include <obj.h>
#include <process.h>
#include <avl.h>
#include <scheduler.h>
#include <heap.h>
#include <vmm.h>
#include <errno.h>
#include <arch.h>
#include <log.h>
#include <assert.h>

/* 0 is reserved */
_Atomic int next_pid = 1;

export struct process* KeCreateProcess() {
    struct process* prcs = AllocHeap(sizeof(struct process));
    if (prcs == NULL) {
        return NULL;
    }
    KeInitObject(prcs, OBJ_PROCESS);
    KeInitSpinlock(&prcs->handle_lock);
    prcs->handles = NULL;
    prcs->process_id = next_pid++;  /* _Atomic */
    prcs->handle_count = 0;
    prcs->handles_closed = false;
    prcs->user_ptr = NULL;
    prcs->wm_app = NULL;
    return prcs;
}

export struct process* KeGetCurrentProcessAndRef(void) {
    KeAcquireScheduler();
    struct process* prcs = KeGetCurrentThread()->process;
    KeRefObject(prcs);
    KeReleaseScheduler();
    return prcs;
}

export int KeSetCurrentProcessApp(void* app) {
    struct process* prcs = KeGetCurrentThread()->process;      /* the thread's own, which it can't lose while it runs */
    if (prcs == NULL) {
        return EACCES;
    }

    /* Taken now, and given back if this doesn't go ahead, so that nothing is freed with the lock held. */
    KeRefObject(app);

    int err = 0;
    KeAcquireSpinlock(&prcs->handle_lock);
    if (prcs->handles_closed) {
        err = EGONE;
    } else if (prcs->wm_app != NULL) {
        err = EALREADY;
    } else {
        prcs->wm_app = app;
    }
    KeReleaseSpinlock(&prcs->handle_lock);

    if (err != 0) {
        KeDerefObject(app);
    }
    return err;
}

export void KeClearCurrentProcessApp(void* app) {
    struct process* prcs = KeGetCurrentThread()->process;
    if (prcs == NULL) {
        return;
    }

    bool ours = false;
    KeAcquireSpinlock(&prcs->handle_lock);
    if (app != NULL && prcs->wm_app == app) {
        prcs->wm_app = NULL;
        ours = true;
    }
    KeReleaseSpinlock(&prcs->handle_lock);

    if (ours) {
        KeDerefObject(app);
    }
}

export void* KeGetCurrentProcessApp(void) {
    struct process* prcs = KeGetCurrentThread()->process;
    if (prcs == NULL) {
        return NULL;
    }
    KeAcquireSpinlock(&prcs->handle_lock);
    void* app = prcs->wm_app;
    KeReleaseSpinlock(&prcs->handle_lock);
    return app;
}

export int KeStartProcess(struct process* process) {
    (void) process;
    return ENOSYS;
}

export int KeAddHandleToProcess(struct process* process, struct user_obj_ref* ref) {
    /* Taken now, and given back if this doesn't go ahead, so that nothing needs undoing with the locks held.
       They are what the tree and `ref->process` own. */
    KeRefObject(process);
    KeRefObject(ref);

    int err = 0;
    KeAcquireSpinlock(&process->handle_lock);
    if (process->handles_closed) {
        err = EGONE;
    } else {
        KeAcquireSpinlock(&ref->lock);
        if (ref->process != NULL || ref->permanent) {
            err = EINVAL;
        } else {
            ref->process = process;
        }
        KeReleaseSpinlock(&ref->lock);

        if (err == 0) {
            bool inserted = AvlInsert(&process->handles, &ref->node, (uintptr_t) ref);
            assert(inserted);       /* it can't already be there, as it isn't in a process */
            (void) inserted;
            process->handle_count++;
        }
    }
    KeReleaseSpinlock(&process->handle_lock);

    if (err != 0) {
        KeDerefObject(ref);
        KeDerefObject(process);
    }
    return err;
}

export struct user_obj_ref* KeValidateHandleInProcess(struct process* process, void* handle) {
    struct user_obj_ref* ref = NULL;

    KeAcquireSpinlock(&process->handle_lock);
    struct avl_node* node = AvlFind(process->handles, (uintptr_t) handle);
    if (node != NULL) {
        ref = KeUserRefFromNode(node);
        /* The tree holds a reference to it, so it can't be freed while it is in there and we have the lock. */
        KeRefObject(ref);
    }
    KeReleaseSpinlock(&process->handle_lock);

    if (ref == NULL) {
        /* Not one of this process's, but it can still be one of the permanent handles. */
        ref = KeFindPermanentHandle(handle);
    }
    return ref;
}

export void KeRemoveHandleFromProcess(struct user_obj_ref* ref) {
    /* Whoever clears `ref->process` has the reference to the process that it stood for. */
    KeAcquireSpinlock(&ref->lock);
    struct process* process = ref->process;
    ref->process = NULL;
    KeReleaseSpinlock(&ref->lock);

    if (process == NULL) {
        return;
    }

    /* Whoever takes it out of the tree has the tree's reference to the handle. This finds nothing if the process is
       closing its handles, which has already taken the whole tree, and then it has that reference. */
    KeAcquireSpinlock(&process->handle_lock);
    struct avl_node* node = AvlRemove(&process->handles, (uintptr_t) ref);
    if (node != NULL) {
        process->handle_count--;
    }
    KeReleaseSpinlock(&process->handle_lock);

    if (node != NULL) {
        KeDerefObject(ref);
    }
    KeDerefObject(process);
}

/* Ends one handle, for KeCloseProcessHandles(). That is the last user Deref() (which is KeUserDeref() in
   userref.c), done by the process on behalf of its threads, and then what KeRemoveHandleFromProcess() does. */
indirect static void CloseHandle(struct avl_node* node, void* context) {
    struct process* process = context;
    struct user_obj_ref* ref = KeUserRefFromNode(node);      /* safe: the tree's reference to it is ours now */

    void* real = NULL;
    bool owns_user_ref = false;
    bool owns_process_ref = false;

    KeAcquireSpinlock(&ref->lock);
    if (!ref->user_gone) {
        ref->user_gone = 1;
        ref->user_ref = 0;
        real = ref->real_obj;
        ref->real_obj = NULL;
        owns_user_ref = true;       /* if it is already gone, whoever got it there is giving this back */
    }
    if (ref->process == process) {
        ref->process = NULL;
        owns_process_ref = true;    /* otherwise it has been cleared, and whoever did that is giving it back */
    }
    KeReleaseSpinlock(&ref->lock);

    if (real != NULL) {
        KeDerefObject(real);
    }
    if (owns_user_ref) {
        KeDerefObject(ref);         /* usermode's */
    }
    KeDerefObject(ref);             /* the tree's, which may be the last */
    if (owns_process_ref) {
        KeDerefObject(process);     /* not the last: the caller has one */
    }
}

export void KeCloseProcessHandles(struct process* process) {
    KeAcquireSpinlock(&process->handle_lock);
    struct avl_node* root = process->handles;
    process->handles = NULL;
    process->handle_count = 0;
    bool already = process->handles_closed;
    process->handles_closed = true;
    KeReleaseSpinlock(&process->handle_lock);

    if (already) {
        return;
    }
    AvlDestroy(root, CloseHandle, process);
}

export size_t KeGetProcessHandleCount(struct process* process) {
    KeAcquireSpinlock(&process->handle_lock);
    size_t count = process->handle_count;
    KeReleaseSpinlock(&process->handle_lock);
    return count;
}

indirect static void KeCleanupProcess(void* _p) {
    struct process* prcs = _p;

    /* The last reference to it is gone, and every handle in it holds one, so there are none left in it. */
    assert(prcs->handle_count == 0 && prcs->handles == NULL);

    /* Nothing can be using the application now (no thread of the process is left to ask for it), and this is the
       reference that KeSetCurrentProcessApp() took. The application's handle, if it is still open, held another. */
    if (prcs->wm_app != NULL) {
        KeDerefObject(prcs->wm_app);
    }
    KeFreeHeap(prcs);
}

pageable void KeInitProcess(void) {
    KeRegisterObjectType(OBJ_PROCESS, KeCleanupProcess);
}
