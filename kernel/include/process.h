#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <obj.h>

struct avl_node;
struct userside_process_block;

struct process {
    struct obj_header hdr;

    /* `handles` (a tree of the user_obj_refs, by address), `handle_count` and `handles_closed` are protected
       by `handle_lock`. When it and the lock of a handle are both held, this one is taken first. */
    struct spinlock handle_lock;
    struct avl_node* handles;
    size_t handle_count;
    bool handles_closed;        /* set once, by KeCloseProcessHandles() */

    int process_id;

    /*
     * The window manager's application for this process (a `struct app`, which the kernel doesn't look into), or NULL
     * if it hasn't got one. It is set once, by KeSetCurrentProcessApp(), which takes a reference for it, and that
     * reference is given back when the process is freed. Protected by `handle_lock`.
     */
    void* wm_app;
    
    /* 
     * A system call is used to set, and retrieve this pointer from usermode.
     * The kernel doesn't use it for anything.
     */
    struct userside_process_block* user_ptr;
};

void KeInitProcess(void);

struct process* KeCreateProcess(void);
int KeStartProcess(struct process* process);
struct process* KeGetCurrentProcessAndRef(void);

/*
 * The handles of a process.
 *
 * A process owns the handles (struct user_obj_ref, see obj.h) that it has been given, in a tree keyed by the
 * address of the handle, which is the number that usermode holds. A handle that isn't in the process's tree is
 * not valid for it, whatever it points at, and finding that out never reads through the number: it is only
 * ever compared with the ones that are there. So usermode can pass anything, including another process's
 * handles, and nothing is looked at that it hasn't been entitled to.
 *
 * The tree holds a kernel reference on each handle that is in it, which is what keeps it alive for as long as
 * it can be found. Each handle in turn holds a reference on the process it is in (and `ref->process` is that
 * process), so the process outlives its handles. That is a cycle, which is broken by the end of the handle (its
 * last user Deref(), which removes it) or the end of the process (KeCloseProcessHandles()), whichever is first.
 *
 * Handles that are marked permanent (KeMarkUserRefPermanent(), such as the stock brushes) are not in any process.
 * They are in a tree of their own, and valid in all of them.
 */

/*
 * Puts `ref` in the tree of handles of `process`. `ref` is a new handle, which is not in any process yet and
 * isn't permanent, and which usermode can't have seen: KeCreateUserRef() does this for the handles it makes in
 * the process of the calling thread, so nothing else should need to.
 *
 * Takes a reference on the handle, and one on the process. Returns 0, or:
 *      EGONE       the process has closed its handles (it is exiting), so can't be given any more
 *      EINVAL      `ref` is permanent, or is already in a process
 */
int KeAddHandleToProcess(struct process* process, struct user_obj_ref* ref);

/*
 * Checks that `handle` (an untrusted value from usermode) is a handle that `process` owns, or a permanent one. If it
 * is, takes a kernel reference on it and returns it. Otherwise returns NULL.
 *
 * That is the only check made of the value that usermode passed (the tree is searched for it and nothing is read
 * from where it points to until it is found), and the reference is taken under the tree's lock, so the handle
 * can't be closed and freed between the two. The caller gives the reference back with KeDerefObject().
 *
 * A handle that has been closed by its last user Deref() is gone from the tree, and so is not valid any more.
 */
struct user_obj_ref* KeValidateHandleInProcess(struct process* process, void* handle);

/*
 * Takes `ref` out of the tree of the process that it is in, if there is one, giving back the references that
 * KeAddHandleToProcess() took. It doesn't touch the object that the handle is for. (Closing a handle does this: see
 * KeUserDeref().) Does nothing if the handle isn't in a process.
 */
void KeRemoveHandleFromProcess(struct user_obj_ref* ref);

/*
 * For when a process ends: closes everything it owns, as if its threads had Deref()ed each handle until it was
 * gone. The objects under them lose the reference that the handles held, and nothing more can be added. Can be
 * called more than once (the others do nothing). The caller must hold a reference to `process`.
 *
 * A call to KeUserDeref() can be going on for one of the handles at the same time: they do not both get to
 * give back what they are holding.
 */
void KeCloseProcessHandles(struct process* process);

/*
 * The window manager's application of the process that the calling thread is in (see `wm_app` above).
 *
 * KeSetCurrentProcessApp() makes `app` the application, taking a reference of its own to it (so the caller keeps theirs).
 * A process has one, for good: it can't be replaced.
 *      EACCES      the thread has no process (it is a kernel thread)
 *      EALREADY    the process has an application already
 *      EGONE       the process has closed its handles (it is exiting)
 *
 * KeClearCurrentProcessApp() is for a caller that set it and then couldn't finish what it was doing: if `app` is the
 * application, it is taken away again and its reference given back. Anything else does nothing.
 *
 * KeGetCurrentProcessApp() gives the application, or NULL if there isn't one. The pointer is borrowed, with no reference
 * added: it lasts as long as the process does, which is as long as the calling thread is in it, so it can be used until
 * the call returns but should not be kept after that without a reference of its own.
 */
int KeSetCurrentProcessApp(void* app);
void KeClearCurrentProcessApp(void* app);
void* KeGetCurrentProcessApp(void);

/* How many handles it has at the moment. */
size_t KeGetProcessHandleCount(struct process* process);
