#include <common.h>
#include <usersys.h>
#include <process.h>
#include <_WINMGR/syscall/wmsyscall_internal.h>

/*
 * Makes the calling process's application (the kernel's side of one: its message box, caret and list of windows),
 * and gives the caller a handle to it. The windows that the process makes belong to it, and it is the one that the
 * process's messages go to: it is what WmGetAppObjForProcess() finds.
 *
 * A process has one application, which lasts as long as it does. A second call is EALREADY, and a thread that isn't
 * in a process (a kernel thread) gets EACCES. Returns 0 on failure.
 *
 * References: the application is made with one, which the handle takes over, and the process holds another of its
 * own (KeSetCurrentProcessApp() takes it). The process's is given back when the process is freed, so the application goes
 * once that has happened and the handle is closed, whichever is last. Anything that fails along the way gives back
 * what it has got.
 */
indirect pageable size_t SysCreateApp(size_t, size_t, size_t, size_t) {
    if (KeIsOutOfMemory()) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }
    if (WmGetAppObjForProcess() != NULL) {
        /* Not needed for the answer (registering gives the same) but it saves making one to throw away. */
        KeSetLastUserError(EALREADY);
        return 0;
    }

    struct app* app = WmCreateApp();
    if (app == NULL) {
        KeSetLastUserError(ENOMEM);
        return 0;
    }

    int err = KeSetCurrentProcessApp(app);
    if (err != 0) {
        KeDerefObject(app);         /* the only reference, so this frees it */
        KeSetLastUserError(err);
        return 0;
    }

    /* This takes our reference, whether or not it works. */
    struct user_obj_ref* handle = KeCreateUserRef(app);
    if (handle == NULL) {
        /* (it has set the error) No handle, so the process is no better off with an application that it can't
           name: take it back, which is the last reference and frees it, and it can try again. */
        KeClearCurrentProcessApp(app);
        return 0;
    }
    return (size_t) handle;
}

export pageableuserexec app_t CreateApp(void) {
    return (app_t) SystemCall1(SYS_CreateApp);
}
