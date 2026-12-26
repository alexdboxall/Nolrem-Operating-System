#include <obj.h>
#include <common.h>
#include <heap.h>
#include <errno.h>
#include <syscall.h>
#include <process.h>
#include <thread.h>
#include <assert.h>

#define USER_REF_MAX    0x7FFFFFFFU

/* The handles that are valid in every process, by address (for the nodes in them: the same `node` as the ones in a
   process's tree, as a handle is in at most one). They live for ever, so nothing is ever removed. */
static struct spinlock permanent_lock;
static struct avl_node* permanent_handles = NULL;

indirect static void KeCleanupUserRef(void* _ref) {
    struct user_obj_ref* ref = _ref;
    assert(ref->process == NULL);       /* it holds a reference to its process, so it can't have got here in one */
    /* Normally it has long since been given back by the last user Deref(), but a handle that is torn down some
       other way (later: its process dying) still owns the object. */
    if (ref->real_obj != NULL) {
        KeDerefObject(ref->real_obj);
    }
    KeFreeHeap(ref);
}

pageable void KeInitUserRefType(void) {
    KeInitSpinlock(&permanent_lock);
    KeRegisterObjectType(OBJ_USER_REF, KeCleanupUserRef);
}

export struct user_obj_ref* KeCreateUserRef(void* obj) {
    if (obj == NULL) {
        return NULL;
    }
    if (KeGetObjectType(obj) == OBJ_USER_REF) {
        /* A handle to a handle would be a way to hold the object that Deref() of the original can't take away. */
        KeDerefObject(obj);
        KeSetLastUserError(EINVAL);
        return NULL;
    }

    struct user_obj_ref* ref = KeAllocHeap(sizeof(struct user_obj_ref));
    if (ref == NULL) {
        KeDerefObject(obj);
        KeSetLastUserError(ENOMEM);
        return NULL;
    }
    KeInitObject(ref, OBJ_USER_REF);
    KeInitSpinlock(&ref->lock);
    ref->real_obj = obj;            /* the caller's reference becomes this one */
    ref->user_ref = 1;
    ref->user_gone = 0;
    ref->permanent = false;
    ref->process = NULL;
    ref->node.left = NULL;
    ref->node.right = NULL;
    ref->node.key = 0;
    ref->node.height = 0;

    struct process* process = KeGetCurrentThread()->process;
    if (process != NULL) {
        int err = KeAddHandleToProcess(process, ref);
        if (err != 0) {
            /* Nobody has seen it, so it can go straight away. That gives back the object, which was the caller's
               reference to give up whether or not this worked. */
            KeDerefObject(ref);
            KeSetLastUserError(err);
            return NULL;
        }
    }
    return ref;
}

export void KeMarkUserRefPermanent(struct user_obj_ref* ref) {
    assert(ref->process == NULL);
    ref->permanent = true;

    KeAcquireSpinlock(&permanent_lock);
    bool inserted = AvlInsert(&permanent_handles, &ref->node, (uintptr_t) ref);
    KeReleaseSpinlock(&permanent_lock);
    assert(inserted);
    (void) inserted;
}

export struct user_obj_ref* KeFindPermanentHandle(void* handle) {
    struct user_obj_ref* ref = NULL;

    KeAcquireSpinlock(&permanent_lock);
    struct avl_node* node = AvlFind(permanent_handles, (uintptr_t) handle);
    if (node != NULL) {
        ref = KeUserRefFromNode(node);
        KeRefObject(ref);       /* they are never freed anyway, but this is what the caller gives back */
    }
    KeReleaseSpinlock(&permanent_lock);
    return ref;
}

export int KeUserRef(struct user_obj_ref* ref) {
    if (ref->permanent) {
        return 0;
    }
    int retv = 0;
    KeAcquireSpinlock(&ref->lock);
    if (ref->user_gone) {
        retv = EGONE;
    } else if (ref->user_ref == USER_REF_MAX) {
        retv = EOVERFLOW;
    } else {
        ref->user_ref++;
    }
    KeReleaseSpinlock(&ref->lock);
    return retv;
}

export int KeUserDeref(struct user_obj_ref* ref) {
    if (ref->permanent) {
        return 0;
    }
    void* real = NULL;
    KeAcquireSpinlock(&ref->lock);
    if (ref->user_gone) {
        /* Don't allow this to run the 'user ref is zero' part more than once, as that gives
           back the references that usermode holds, and they only exist once! */
        KeReleaseSpinlock(&ref->lock);
        return EGONE;
    }
    if (--ref->user_ref == 0) {
        ref->user_gone = 1;
        real = ref->real_obj;
        ref->real_obj = NULL;
    }
    KeReleaseSpinlock(&ref->lock);

    if (real != NULL) {
        /* Not under the lock, as any of these may be the last reference to something. The wrapper itself
           is safe to touch until the last one, because the caller holds a reference to it. */
        KeRemoveHandleFromProcess(ref);     /* it is no longer a handle that can be used, so it is no longer found */
        KeDerefObject(real);
        KeDerefObject(ref);
    }
    return 0;
}

export struct user_obj_ref* KeValidateUserRefAndAtomicallyRef(void* handle) {
    /* Don't dereference NULL below to read the type. */
    if (handle == NULL) {
        return NULL;
    }

    struct process* process = KeGetCurrentThread()->process;
    if (process != NULL) {
        /* The handle is only looked for, never read, until it is found in the process's list of them, and then
           it is referenced while that list is locked, so it can't be closed in between. Everything in the list
           is a handle, so there is no type to check. */
        return KeValidateHandleInProcess(process, handle);
    }

    /* A kernel thread. It is trusted, as it always was, so this has to be something it was given. */
    if (KeGetObjectType(handle) != OBJ_USER_REF) {
        return NULL;
    }
    KeRefObject(handle);
    return handle;
}

export void* KeValidateUserObjectAndAtomicallyRef(void* handle, int type) {
    struct user_obj_ref* ref = KeValidateUserRefAndAtomicallyRef(handle);
    if (ref == NULL) {
        return NULL;
    }

    /* The real object is only ours to take a reference to while the handle is open, as that is what holds
       one. Both that check and the reference have to happen under the lock, or the last Deref() could
       slip in between them. */
    void* real = NULL;
    KeAcquireSpinlock(&ref->lock);
    if (!ref->user_gone && (type == OBJ_ANYTYPE || KeGetObjectType(ref->real_obj) == type)) {
        real = ref->real_obj;
        KeRefObject(real);
    }
    KeReleaseSpinlock(&ref->lock);

    KeDerefObject(ref);
    return real;
}
