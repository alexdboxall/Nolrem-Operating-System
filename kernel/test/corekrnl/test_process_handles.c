/*
 * Tests for the handles that a process owns (task/process.c, core/userref.c). They use the semaphore, mutex and
 * lock system calls (called directly, as the dispatcher would, from a kernel thread) to make and use handles,
 * and give the calling thread a process, as a thread of one would have, so that the handles go in its tree.
 *
 * Nothing here blocks: the objects are just something to have handles to.
 */

#include <_test.h>
#include <common.h>
#include <scheduler.h>
#include <thread.h>
#include <process.h>
#include <obj.h>
#include <sem.h>
#include <syscall.h>
#include <usersync.h>
#include <errno.h>

size_t SysCreateSemaphore(size_t, size_t, size_t, size_t);
size_t SysAcquireSemaphore(size_t, size_t, size_t, size_t);
size_t SysReleaseSemaphore(size_t, size_t, size_t, size_t);
size_t SysCreateMutex(size_t, size_t, size_t, size_t);
size_t SysAcquireMutex(size_t, size_t, size_t, size_t);
size_t SysReleaseMutex(size_t, size_t, size_t, size_t);
size_t SysCreateRwLock(size_t, size_t, size_t, size_t);
size_t SysRef(size_t, size_t, size_t, size_t);

#define TYPE_REF_    0
#define TYPE_DEREF_  1
#define NOWAIT       0, 0

static int h_dummy_for_address;

static struct process* NewProcess(void) {
    struct process* p = KeCreateProcess();
    CHECK(p != NULL);
    CHECK(KeGetRefCount(p) == 1);
    CHECK(KeGetProcessHandleCount(p) == 0);
    return p;
}

/* From now on, this thread is a thread of `process`. (It is given back by Enter(NULL).) */
static void Enter(struct process* process) {
    KeGetCurrentThread()->process = process;
}

static int LastErr(void) {
    return KeGetCurrentThread()->last_error;
}

/* Is the handle usable? Takes the semaphore with no wait, and puts it back if it did. */
static bool Usable(size_t handle) {
    KeSetLastUserError(0);
    if (SysAcquireSemaphore(handle, NOWAIT, 0) != 0) {
        return false;
    }
    SysReleaseSemaphore(handle, 0, 0, 0);
    return true;
}

/* Is it refused, as a handle that isn't there, without anything happening to anything? */
static bool Refused(size_t handle) {
    KeSetLastUserError(0);
    size_t r = SysAcquireSemaphore(handle, NOWAIT, 0);
    return r == EINVAL && LastErr() == EINVAL;
}

static size_t NewSem(void) {
    size_t s = SysCreateSemaphore(1, 1, 0, 0);
    CHECK(s != 0);
    return s;
}

static void Close(size_t handle) {
    CHECK(SysRef(handle, TYPE_DEREF_, 0, 0) == 0);
}

static void TestHandleLifetime(void) {
    struct process* p = NewProcess();
    Enter(p);

    size_t h = NewSem();
    CHECK(KeGetProcessHandleCount(p) == 1);
    CHECK(KeGetRefCount(p) == 2);               /* ours, and the handle's */
    CHECK(Usable(h));

    /* A second Ref() is a second Deref() away from closing it. */
    CHECK(SysRef(h, TYPE_REF_, 0, 0) == 0);
    Close(h);
    CHECK(KeGetProcessHandleCount(p) == 1);
    CHECK(Usable(h));

    Close(h);
    CHECK(KeGetProcessHandleCount(p) == 0);
    CHECK(KeGetRefCount(p) == 1);               /* the handle gave its reference back */
    CHECK(Refused(h));

    /* Closing it again isn't an error that does anything: it is just not a handle (any more). */
    KeSetLastUserError(0);
    SysRef(h, TYPE_DEREF_, 0, 0);
    CHECK(LastErr() == EINVAL);
    CHECK(KeGetRefCount(p) == 1);

    Enter(NULL);
    KeDerefObject(p);
}

static void TestOnlyInItsOwnProcess(void) {
    struct process* a = NewProcess();
    struct process* b = NewProcess();

    Enter(a);
    size_t ha = NewSem();
    Enter(b);
    size_t hb = NewSem();

    /* Each handle is valid where it was made and nowhere else, even though they are both real. */
    CHECK(Usable(hb));
    CHECK(Refused(ha));
    KeSetLastUserError(0);
    SysRef(ha, TYPE_DEREF_, 0, 0);              /* it can't close it either */
    CHECK(LastErr() == EINVAL);
    Enter(a);
    CHECK(Usable(ha));
    CHECK(Refused(hb));
    CHECK(KeGetProcessHandleCount(a) == 1);
    CHECK(KeGetProcessHandleCount(b) == 1);

    /* The object under a handle isn't one either. (This is what a handle was, once.) */
    struct sem* real = KeValidateUserObjectAndAtomicallyRef((void*) ha, OBJ_SEM);
    CHECK(real != NULL);
    CHECK(Refused((size_t) real));
    KeDerefObject(real);

    /* Nor is anything else that isn't. None of it is read. */
    CHECK(Refused(0));
    CHECK(Refused(1));
    CHECK(Refused(ha + 1));
    CHECK(Refused(ha + 4));
    CHECK(Refused(ha - 4));
    CHECK(Refused((size_t) &h_dummy_for_address));
    CHECK(Refused((size_t) a));                 /* a process, say */
    CHECK(Refused(0xFFFFFFFFU));
    CHECK(Refused(0xC0000000U));
    CHECK(Usable(ha));

    /* And a handle can't be put in a second process. */
    struct user_obj_ref* ref = KeValidateUserRefAndAtomicallyRef((void*) ha);
    CHECK(ref != NULL);
    CHECK(KeAddHandleToProcess(b, ref) == EINVAL);
    CHECK(KeAddHandleToProcess(a, ref) == EINVAL);
    KeDerefObject(ref);
    CHECK(KeGetProcessHandleCount(a) == 1);
    CHECK(KeGetProcessHandleCount(b) == 1);
    CHECK(KeGetRefCount(a) == 2 && KeGetRefCount(b) == 2);

    Close(ha);
    Enter(b);
    Close(hb);
    Enter(NULL);
    KeDerefObject(a);
    KeDerefObject(b);
}

static void TestCloseAll(void) {
    struct process* p = NewProcess();
    Enter(p);

    size_t handles[60];
    for (int i = 0; i < 60; i++) {
        if (i % 3 == 0) {
            handles[i] = SysCreateMutex(0, 0, 0, 0);
        } else if (i % 3 == 1) {
            handles[i] = SysCreateRwLock(0, 0, 0, 0);
        } else {
            handles[i] = NewSem();
        }
        CHECK(handles[i] != 0);
        if (i % 5 == 0) {
            CHECK(SysRef(handles[i], TYPE_REF_, 0, 0) == 0);        /* two user references: still one handle */
        }
    }
    CHECK(KeGetProcessHandleCount(p) == 60);
    CHECK(KeGetRefCount(p) == 61);

    /* Something of the kernel's holding one of the objects, which has to be left alone. */
    struct sem* held = KeValidateUserObjectAndAtomicallyRef((void*) handles[2], OBJ_SEM);
    CHECK(held != NULL);
    CHECK(KeGetRefCount(held) == 2);

    KeCloseProcessHandles(p);
    CHECK(KeGetProcessHandleCount(p) == 0);
    CHECK(KeGetRefCount(p) == 1);               /* every handle has given its reference back */
    CHECK(KeGetRefCount(held) == 1);            /* and the handle's reference to the object */
    for (int i = 0; i < 60; i++) {
        CHECK(Refused(handles[i]));
    }
    KeDerefObject(held);                        /* that was the last */

    /* Again does nothing. */
    KeCloseProcessHandles(p);
    CHECK(KeGetRefCount(p) == 1);

    /* It is closed for good: it can't be given any more. */
    KeSetLastUserError(0);
    CHECK(SysCreateSemaphore(1, 1, 0, 0) == 0);
    CHECK(LastErr() == EGONE);
    CHECK(KeGetProcessHandleCount(p) == 0);
    CHECK(KeGetRefCount(p) == 1);

    Enter(NULL);
    KeDerefObject(p);
}

static void TestPermanent(void) {
    /* A kernel thread makes it, as the stock brushes are. */
    Enter(NULL);
    size_t perm = NewSem();
    KeMarkUserRefPermanent((void*) perm);

    struct process* a = NewProcess();
    struct process* b = NewProcess();

    Enter(a);
    CHECK(Usable(perm));
    for (int i = 0; i < 5; i++) {
        Close(perm);                            /* nothing happens to a permanent one */
    }
    CHECK(Usable(perm));
    CHECK(KeGetProcessHandleCount(a) == 0);
    Enter(b);
    CHECK(Usable(perm));

    /* It isn't any process's, so closing a process leaves it alone. */
    KeCloseProcessHandles(a);
    CHECK(Usable(perm));
    CHECK(KeGetRefCount(a) == 1);

    /* And it can't be put in one. */
    struct user_obj_ref* ref = KeValidateUserRefAndAtomicallyRef((void*) perm);
    CHECK(ref != NULL);
    CHECK(KeAddHandleToProcess(b, ref) == EINVAL);
    KeDerefObject(ref);
    CHECK(KeGetRefCount(b) == 1);

    Enter(NULL);
    KeDerefObject(a);
    KeDerefObject(b);
    /* (The permanent one stays, as they do.) */
}

static void TestKernelThreadIsNotChecked(void) {
    /* As before: a thread with no process makes handles that belong to nothing, and uses them. */
    Enter(NULL);
    size_t h = NewSem();
    CHECK(Usable(h));
    CHECK(Refused(0));          /* NULL is never a handle. Anything else is trusted to be one, and is read. */
    Close(h);
}

static bool IsOpen(size_t* handles, char* open, int count, size_t handle) {
    for (int i = 0; i < count; i++) {
        if (open[i] && handles[i] == handle) {
            return true;
        }
    }
    return false;
}

/* Handles come and go in every order, and are all found while they are there and never after. */
static void TestManyHandles(void) {
    #define MANY 1500
    static size_t handles[MANY];
    static char open[MANY];

    struct process* p = NewProcess();
    Enter(p);

    for (int i = 0; i < MANY; i++) {
        handles[i] = NewSem();
        open[i] = 1;
    }
    CHECK(KeGetProcessHandleCount(p) == MANY);

    uint32_t seed = 12345;
    size_t count = MANY;
    for (int round = 0; round < 6000; round++) {
        seed = seed * 1664525 + 1013904223;
        int i = (int) ((seed >> 8) % MANY);
        if (open[i]) {
            CHECK(Usable(handles[i]));
            if ((seed >> 4) & 1) {
                Close(handles[i]);
                open[i] = 0;
                count--;
                CHECK(Refused(handles[i]));     /* (nothing has been made since, so it can't be anyone else's) */
            }
        } else {
            /* A closed handle is refused, unless its memory has gone to a new handle since, which is then that one. */
            if (!IsOpen(handles, open, MANY, handles[i])) {
                CHECK(Refused(handles[i]));
            }
            if ((seed >> 4) & 1) {
                handles[i] = NewSem();
                open[i] = 1;
                count++;
            }
        }
        CHECK(KeGetProcessHandleCount(p) == count);
    }

    /* Whichever are left, all together. */
    KeCloseProcessHandles(p);
    CHECK(KeGetProcessHandleCount(p) == 0);
    CHECK(KeGetRefCount(p) == 1);
    for (int i = 0; i < MANY; i++) {
        CHECK(Refused(handles[i]));             /* every one of them, as now there are none open */
    }

    Enter(NULL);
    KeDerefObject(p);
    #undef MANY
}

void RunProcessHandleTests(void) {
    RUN_TEST(TestHandleLifetime);
    RUN_TEST(TestOnlyInItsOwnProcess);
    RUN_TEST(TestCloseAll);
    RUN_TEST(TestPermanent);
    RUN_TEST(TestKernelThreadIsNotChecked);
    RUN_TEST(TestManyHandles);

    TRACE("process handle tests: ALL PASSED\n");
}
