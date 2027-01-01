/*
 * Tests for the window manager's text and foreground system calls (syscall/windowtext.c). They call the handlers
 * directly from a kernel thread, as the dispatcher would, so they turn on KeDebugTrustKernelThreadPointers() while they run, to be able to pass pointers
 * of their own. Call RunWmTextSyscallTests() once the window manager
 * is running (it needs the desktop); it is not part of the driver (the Makefile leaves out test/).
 *
 * Failures are logged and counted (rather than asserted) so that this also reports on a release build.
 */

#include <common.h>
#include <obj.h>
#include <string.h>
#include <errno.h>
#include <log.h>
#include <syscall.h>
#include <transfer.h>
#include <thread.h>
#include <process.h>
#include <_WINMGR/api.h>
#include <_WINMGR/winmgr_internal.h>
#include <_WINMGR/syscall/wmsyscall_internal.h>

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++failures;                                                         \
            KeLogPrintf("WM TEST FAILED: %s (line %d)\n", #cond, __LINE__);     \
        }                                                                       \
    } while (0)

/* What Deref() does to a handle, without the system call (this is a kernel thread). */
static void Close(size_t handle) {
    struct user_obj_ref* ref = KeValidateUserRefAndAtomicallyRef((void*) handle);
    if (ref != NULL) {
        KeUserDeref(ref);
        KeDerefObject(ref);
    }
}

static int LastErr(void) {
    return KeGetCurrentThread()->last_error;
}

/*
 * A new window of the calling process's application, on the desktop, and a handle to it. (WmSysGetApp() is asked, as it
 * is what the system calls ask.)
 */
static size_t MakeOwnWindow(void) {
    struct window* win = WmCreateWindow(WmSysGetApp(), WmGetDesktop(), NULL,
        (struct rect) { .x = 300, .y = 300, .w = 100, .h = 60 }, WS_DEFAULT_CLIP, true);
    if (win == NULL) {
        return 0;
    }
    KeRefObject(win);       /* the tree's reference is not ours */
    return (size_t) KeCreateUserRef(win);
}

static void TestText(void) {
    size_t w = MakeOwnWindow();
    CHECK(w != 0);
    if (w == 0) {
        return;
    }
    char buf[64];

    /* A new window has no title. */
    CHECK(SysGetWindowTextLength(w, 0, 0, 0) == 0);
    memset(buf, 'x', sizeof(buf));
    CHECK(SysGetWindowText(w, (size_t) buf, sizeof(buf), 0) == 0);
    CHECK(strcmp(buf, "") == 0);

    CHECK(SysSetWindowText(w, (size_t) "Hello, world", 0, 0) == 0);
    CHECK(SysGetWindowTextLength(w, 0, 0, 0) == 12);
    CHECK(SysGetWindowText(w, (size_t) buf, sizeof(buf), 0) == 0);
    CHECK(strcmp(buf, "Hello, world") == 0);

    /* A buffer that is just big enough, and one that isn't (the start, terminated, and ERANGE). */
    memset(buf, 'x', sizeof(buf));
    CHECK(SysGetWindowText(w, (size_t) buf, 13, 0) == 0);
    CHECK(strcmp(buf, "Hello, world") == 0);
    memset(buf, 'x', sizeof(buf));
    KeSetLastUserError(0);
    CHECK(SysGetWindowText(w, (size_t) buf, 6, 0) == ERANGE);
    CHECK(LastErr() == ERANGE);
    CHECK(strcmp(buf, "Hello") == 0);
    CHECK(buf[7] == 'x');
    CHECK(SysGetWindowText(w, (size_t) buf, 0, 0) == EINVAL);
    CHECK(SysGetWindowText(w, 0, 10, 0) == EINVAL);

    /* Replacing it, and clearing it. */
    CHECK(SysSetWindowText(w, (size_t) "Bye", 0, 0) == 0);
    CHECK(SysGetWindowTextLength(w, 0, 0, 0) == 3);
    CHECK(SysSetWindowText(w, (size_t) "", 0, 0) == 0);
    CHECK(SysGetWindowTextLength(w, 0, 0, 0) == 0);

    /* The longest that is allowed, and one more than that. */
    static char longtext[1100];
    memset(longtext, 'a', sizeof(longtext));
    longtext[1023] = 0;
    CHECK(SysSetWindowText(w, (size_t) longtext, 0, 0) == 0);
    CHECK(SysGetWindowTextLength(w, 0, 0, 0) == 1023);
    longtext[1023] = 'a';
    longtext[1024] = 0;
    KeSetLastUserError(0);
    CHECK(SysSetWindowText(w, (size_t) longtext, 0, 0) == ENAMETOOLONG);
    CHECK(LastErr() == ENAMETOOLONG);
    CHECK(SysGetWindowTextLength(w, 0, 0, 0) == 1023);      /* as it was */
    static char bigbuf[2000];
    CHECK(SysGetWindowText(w, (size_t) bigbuf, sizeof(bigbuf), 0) == 0);
    CHECK(strlen(bigbuf) == 1023);

    /* A string that isn't there. */
    CHECK(SysSetWindowText(w, 0, 0, 0) != 0);
    CHECK(SysGetWindowTextLength(w, 0, 0, 0) == 1023);

    /* Bad handles. */
    KeSetLastUserError(0);
    CHECK(SysSetWindowText(0, (size_t) "x", 0, 0) == EINVAL && LastErr() == EINVAL);
    CHECK(SysGetWindowText(0, (size_t) buf, sizeof(buf), 0) == EINVAL);
    CHECK(SysGetWindowTextLength(0, 0, 0, 0) == 0 && LastErr() == EINVAL);
    CHECK(SysSetForegroundWindow(0, 0, 0, 0) == EINVAL);

    Close(w);
}

static void TestNotOwned(void) {
    /* The desktop belongs to the window manager's own application, which is not ours: it can be read, not changed. */
    size_t desktop = SysGetDesktopWindow(0, 0, 0, 0);
    CHECK(desktop != 0);
    if (desktop == 0) {
        return;
    }
    char buf[32];
    KeSetLastUserError(0);
    CHECK(SysSetWindowText(desktop, (size_t) "mine now", 0, 0) == EACCES);
    CHECK(LastErr() == EACCES);
    CHECK(SysSetForegroundWindow(desktop, 0, 0, 0) == EACCES);
    CHECK(SysGetWindowText(desktop, (size_t) buf, sizeof(buf), 0) == 0);
    Close(desktop);
}

static void TestForeground(void) {
    size_t w = MakeOwnWindow();
    CHECK(w != 0);
    if (w == 0) {
        return;
    }
    CHECK(SysSetForegroundWindow(w, 0, 0, 0) == 0);

    size_t fg = SysGetForegroundWindow(0, 0, 0, 0);
    CHECK(fg != 0);
    if (fg != 0) {
        struct window* a = KeValidateUserObjectAndAtomicallyRef((void*) fg, OBJ_WINDOW);
        struct window* b = KeValidateUserObjectAndAtomicallyRef((void*) w, OBJ_WINDOW);
        CHECK(a != NULL && a == b);
        if (a != NULL) KeDerefObject(a);
        if (b != NULL) KeDerefObject(b);
        Close(fg);
    }
    Close(w);
}

/* From now on, this thread is a thread of `process` (NULL for a kernel thread again). */
static void Enter(struct process* process) {
    KeGetCurrentThread()->process = process;
}

/* What is left of a process that a test made, once nothing is running in it. */
static void EndProcess(struct process* process) {
    Enter(NULL);
    KeCloseProcessHandles(process);
    KeDerefObject(process);
}

/* The system calls need a process with an application, as a real thread has, so the tests are run in one. */
static void TestCreateApp(void) {
    /* A kernel thread has no process, so no application, and can't be given one. */
    CHECK(WmGetAppObjForProcess() == NULL);
    KeSetLastUserError(0);
    CHECK(SysCreateApp(0, 0, 0, 0) == 0 && LastErr() == EACCES);
    CHECK(WmSysGetApp() == NULL && LastErr() == EACCES);

    struct process* p = KeCreateProcess();
    CHECK(p != NULL);
    if (p == NULL) {
        return;
    }
    Enter(p);

    /* It hasn't got one until it makes it. */
    CHECK(WmGetAppObjForProcess() == NULL);
    KeSetLastUserError(0);
    CHECK(WmSysGetApp() == NULL && LastErr() == EACCES);

    size_t a = SysCreateApp(0, 0, 0, 0);
    CHECK(a != 0);
    if (a == 0) {
        EndProcess(p);
        return;
    }

    /* The handle is for an application, and not for anything else, and it is the one that the process has now. */
    struct app* app = KeValidateUserObjectAndAtomicallyRef((void*) a, OBJ_APP);
    CHECK(app != NULL);
    CHECK(app == WmGetAppObjForProcess());
    CHECK(app == WmSysGetApp());
    CHECK(KeValidateUserObjectAndAtomicallyRef((void*) a, OBJ_WINDOW) == NULL);
    if (app == NULL) {
        EndProcess(p);
        return;
    }
    /* Ours (just now), the handle's, and the process's. */
    CHECK(KeGetRefCount(app) == 3);
    KeDerefObject(app);

    /* One is all that it gets, and nothing about the first is changed by asking for another. */
    KeSetLastUserError(0);
    CHECK(SysCreateApp(0, 0, 0, 0) == 0 && LastErr() == EALREADY);
    CHECK(WmGetAppObjForProcess() == app);
    CHECK(KeGetRefCount(app) == 2);

    /* Another process has its own. */
    struct process* q = KeCreateProcess();
    CHECK(q != NULL);
    if (q != NULL) {
        Enter(q);
        size_t b = SysCreateApp(0, 0, 0, 0);
        CHECK(b != 0 && b != a);
        CHECK(WmGetAppObjForProcess() != NULL && WmGetAppObjForProcess() != app);
        /* and can't use the first one's handle */
        CHECK(KeValidateUserObjectAndAtomicallyRef((void*) a, OBJ_APP) == NULL);
        EndProcess(q);
        Enter(p);
    }

    /*
     * Nothing is left behind: with our own reference to keep it in sight, closing the handle takes one away, and
     * the process being freed takes the other (which is when it can go, as a process's application is its for good).
     */
    KeRefObject(app);
    CHECK(KeGetRefCount(app) == 3);
    Close(a);
    CHECK(KeGetRefCount(app) == 2);
    CHECK(WmGetAppObjForProcess() == app);      /* closing the handle doesn't take it from the process */
    EndProcess(p);
    CHECK(KeGetRefCount(app) == 1);
    KeDerefObject(app);
}

void RunWmTextSyscallTests(void) {
    failures = 0;
    KeDebugTrustKernelThreadPointers(true);
    TestCreateApp();

    /* The rest are run in a process that has its application, as the system calls need. */
    struct process* p = KeCreateProcess();
    CHECK(p != NULL);
    if (p != NULL) {
        Enter(p);
        size_t app = SysCreateApp(0, 0, 0, 0);
        CHECK(app != 0);
        if (app != 0) {
            TestText();
            TestNotOwned();
            TestForeground();
            Close(app);
        }
        EndProcess(p);      /* the windows that the tests made keep the application, as they can't be destroyed yet */
    }
    KeDebugTrustKernelThreadPointers(false);
    if (failures == 0) {
        KeLogPrintf("wm text syscall tests: ALL PASSED\n");
    } else {
        KeLogPrintf("wm text syscall tests: %d FAILED\n", failures);
    }
}
