#include <common.h>
#include <heap.h>
#include <string.h>
#include <log.h>
#include <mutex.h>
#include <transfer.h>
#include <errno.h>
#include <_WINMGR/winmgr_internal.h>
#include <CLIPDRAW/api.h>

struct clipboard_entry {
    uint32_t format     : 31;
    uint32_t managed    : 1;
    void* buffer;
    struct clipboard_entry* next;  
};

struct clipboard {
    struct clipboard_entry* entries;
    struct window* owner;
};

static struct clipboard clipboard;

static void WmLockClipboard(void) {

}

static void WmUnlockClipboard(void) {

}

int WmClearClipboard(bool lock) {
    int retv = 0;
    if (lock) WmLockClipboard();
    if (clipboard.owner != NULL) {
        retv = WmPostMessage((struct msg) {
            .type = WM_CLEARCLIPBOARD,
            .win = clipboard.owner
        });
    }
    while (clipboard.entries != NULL) {
        struct clipboard_entry* first_ent = clipboard.entries;
        clipboard.entries = first_ent->next;
        if (first_ent->managed) {
            FreeHeap(first_ent->buffer);
        }
        FreeHeap(first_ent);
    }

    KeDerefObject(clipboard.owner);
    clipboard.owner = NULL;
    if (lock) WmUnlockClipboard();
    return retv;
}

struct evaluate_clipboard_context {
    void* uptr;
    size_t usize;
};

int WmWindowTerminationCheckClipboard(struct window* terminating_window) {
    WmLockClipboard();
    if (clipboard.owner != NULL && clipboard.owner != terminating_window) {
        WmUnlockClipboard();
        return 0;
    }
    struct clipboard_entry* curr = clipboard.entries;
    while (curr) {
        if (!curr->managed) {
            /* Anything still managed by the window must be evaluated and managed. */
            struct evaluate_clipboard_context ctxt;
            int res = WmDispatchMessage((struct msg) {
                .type = WM_EVALUATECLIPBOARD,
                .win = terminating_window,
                .p_arg = (void*) &ctxt
            });
            if (ctxt.usize > 0x1000000) {
                res = ENOMEM;
            }
            if (res == 0) {
                curr->managed = true;
                curr->buffer = AllocHeap(MAX(1, ctxt.usize));
                if (curr->buffer != NULL && ctxt.usize != 0) {
                    struct transfer tr = KeCreateTransferReadingFromUser(ctxt.uptr, ctxt.usize, 0);
                    res = KePerformTransfer(curr->buffer, &tr, ctxt.usize);
                }

            } else {
                /* Continue to other formats even on fail - we're terminating anyway */
            }
        }
        curr = curr->next;
    }
    KeDerefObject(clipboard.owner);
    clipboard.owner = NULL;
    WmUnlockClipboard();
    return 0;
}

int WmClaimClipboard(struct window* owner) {
    if (owner == NULL) {
        return EINVAL;
    }
    WmLockClipboard();
    int res = WmClearClipboard(false);
    if (res != 0) {
        WmUnlockClipboard();
        return res;
    }
    KeRefObject(owner);
    clipboard.owner = owner;
    WmUnlockClipboard();
    return 0;
}

int WmAddClipboardFormat(struct window* win, uint32_t format, void* buffer, size_t len) {
    WmLockClipboard();
    if (win != clipboard.owner) {
        WmUnlockClipboard();
        return EACCES;
    }
    struct clipboard_entry* ent = AllocHeap(sizeof(struct clipboard_entry));
    if (ent == NULL) {
        WmUnlockClipboard();
        return ENOMEM;
    }
    ent->format = format;
    if (buffer == NULL) {
        ent->buffer = NULL;
        ent->managed = 1;
    } else {
        ent->managed = 0;
        ent->buffer = AllocHeap(len);
        
        if (ent->buffer == NULL) {
            WmUnlockClipboard();
            FreeHeap(ent);
            return ENOMEM;
        }
        memcpy(ent->buffer, buffer, len);
    }
    ent->next = clipboard.entries;
    clipboard.entries = ent;
    WmUnlockClipboard();
    return 0;
}
