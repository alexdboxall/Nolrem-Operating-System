#include <common.h>
#include <usersys.h>
#include <heap.h>
#include <_WINMGR/syscall/wmsyscall_internal.h>

/* The longest title that can be set or read, not counting the terminator. Longer ones are refused (set) or cut short (get). */
#define WM_MAX_WINDOW_TEXT_LENGTH   1023

/*
 * Only the caller's own windows can be given a new title. It is sent to the window as a WM_SETWINTEXT, with a copy that
 * the kernel holds (so that it can't be changed or unmapped underneath the window), and which is only lent to it for
 * the duration of the message. The default window procedure keeps a copy of its own.
 */
indirect pageable size_t SysSetWindowText(size_t handle, size_t text_ptr, size_t, size_t) {
    if (KeIsOutOfMemory()) {
        return WmSysFail(ENOMEM);
    }
    int err;
    struct window* win = WmSysOwnWindow(handle, &err);
    if (win == NULL) {
        return err;
    }

    /* One more than the longest allowed, so that a title that is too long can be told from one that just fits. */
    size_t buffer_size = WM_MAX_WINDOW_TEXT_LENGTH + 2;
    char* text = KeAllocHeap(buffer_size);
    if (text == NULL) {
        KeDerefObject(win);
        return WmSysFail(ENOMEM);
    }
    int res = KeReadStringFromUsermode(text, (const char*) text_ptr, buffer_size);
    if (res == 0 && strlen(text) > WM_MAX_WINDOW_TEXT_LENGTH) {
        res = ENAMETOOLONG;
    }
    if (res == 0) {
        res = WmDispatchMessage((struct msg) {
            .win = win,
            .type = WM_SETWINTEXT,
            .p_arg = text
        });
    }
    if (res == 0) {
        /* So that the title bar shows the change. */
        WmInvalidateWindow(win, true);
    }
    KeFreeHeap(text);
    KeDerefObject(win);
    return res == 0 ? 0 : WmSysFail(res);
}

/*
 * Anyone's window can have its title read (they are on the screen for all to see). The length is the true one, which
 * can be more than GetWindowText() is willing to give.
 */
indirect pageable size_t SysGetWindowTextLength(size_t handle, size_t, size_t, size_t) {
    int err;
    struct window* win = WmSysWindow(handle, &err);
    if (win == NULL) {
        return 0;
    }
    size_t len = WmGetTextLength(win);
    KeDerefObject(win);
    return len;
}

indirect pageable size_t SysGetWindowText(size_t handle, size_t buffer, size_t size, size_t) {
    if (size == 0 || buffer == 0) {
        return WmSysFail(EINVAL);
    }
    if (KeIsOutOfMemory()) {
        return WmSysFail(ENOMEM);
    }
    int err;
    struct window* win = WmSysWindow(handle, &err);
    if (win == NULL) {
        return err;
    }

    /* Whatever the user's buffer holds, this is as much as will be asked for. */
    size_t limit = size < WM_MAX_WINDOW_TEXT_LENGTH + 1 ? size : WM_MAX_WINDOW_TEXT_LENGTH + 1;
    char* text = KeAllocHeap(limit);
    if (text == NULL) {
        KeDerefObject(win);
        return WmSysFail(ENOMEM);
    }
    text[0] = 0;
    int res = WmGetText(win, text, limit);
    size_t full_length = res == 0 ? WmGetTextLength(win) : 0;
    KeDerefObject(win);

    if (res == 0) {
        /* The terminator is always there (see WmGetManagedWindowText()). */
        text[limit - 1] = 0;
        bool fits = full_length < limit;
        res = KeWriteStringToUsermode(text, (char*) buffer, size);
        if (res == 0 && !fits) {
            res = ERANGE;
        }
    }
    KeFreeHeap(text);
    return res == 0 ? 0 : WmSysFail(res);
}

/*
 * A program can bring one of its own windows to the front of the others, the same as the window manager does when it is
 * clicked. Moving some other program's window out of the way is not for them to do, so it is EACCES.
 */
indirect pageable size_t SysSetForegroundWindow(size_t handle, size_t, size_t, size_t) {
    int err;
    struct window* win = WmSysOwnWindow(handle, &err);
    if (win == NULL) {
        return err;
    }
    WmSetForegroundWindow(win);
    KeDerefObject(win);
    return 0;
}

export pageableuserexec int SetWindowText(window_t win, const char* text) {
    return (int) SystemCall3(SYS_SetWindowText, (size_t) win, (size_t) text);
}

export pageableuserexec size_t GetWindowTextLength(window_t win) {
    return SystemCall2(SYS_GetWindowTextLength, (size_t) win);
}

export pageableuserexec int GetWindowText(window_t win, char* buffer, size_t size) {
    return (int) SystemCall4(SYS_GetWindowText, (size_t) win, (size_t) buffer, size);
}

export pageableuserexec int SetForegroundWindow(window_t win) {
    return (int) SystemCall2(SYS_SetForegroundWindow, (size_t) win);
}
