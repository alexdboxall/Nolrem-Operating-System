/*
 * Tests for the window manager's text and foreground system calls (syscall/windowtext.c). They call the handlers
 * directly from a kernel thread, as the dispatcher would, so they turn on KeTrustKernelThreadPointers() while they run, to be able to pass pointers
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
 * is what the system calls ask: while WmGetAppObjForProcess() is a stand-in each file has a copy of it.)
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

void RunWmTextSyscallTests(void) {
    failures = 0;
    KeTrustKernelThreadPointers(true);
    TestText();
    TestNotOwned();
    TestForeground();
    KeTrustKernelThreadPointers(false);
    if (failures == 0) {
        KeLogPrintf("wm text syscall tests: ALL PASSED\n");
    } else {
        KeLogPrintf("wm text syscall tests: %d FAILED\n", failures);
    }
}
