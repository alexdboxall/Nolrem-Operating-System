#include <obj.h>
#include <heap.h>
#include <log.h>
#include <string.h>
#include <spinlock.h>
#include <mutex.h>
#include <errno.h>
#include <_WINMGR/winmgr_internal.h>
#include "controls/edit/edit_public.h"

static struct spinlock winclass_lock;
static struct window_class* classes;

/* Holds a spinlock, so this can't be pageable (the lock has interrupts off), which is why it is not part of the function
 * that calls it, which is. no_inline keeps the compiler from putting it back. */
static no_inline void WmLinkWindowClass(struct window_class* wc) {
    KeAcquireSpinlock(&winclass_lock);
    wc->next = classes;
    classes = wc;
    KeReleaseSpinlock(&winclass_lock);
}

export pageable struct window_class* WmCreateWindowClassEx(
    const char* name, 
    struct window_class* parent,
    int extra_ptrs,
    struct icon* icon,
    struct cursor* cursor,
    winproc_t proc, 
    int flags,
    int* extra_off_out
) {
    if (extra_ptrs < 0 || extra_ptrs > 8) {
        KeSetLastUserError(EINVAL);
        return NULL;
    }
    struct window_class* wc = AllocHeap(sizeof(struct window_class) + strlen(name) + 1);
    if (wc == NULL) {
        KeSetLastUserError(ENOMEM);
        return NULL;
    }
    if (parent != NULL) {
        KeRefObject(parent);
        if (parent->extra_ptrs + extra_ptrs > 16) {
            KeDerefObject(parent);
            FreeHeap(wc);
            KeSetLastUserError(EINVAL);
            return NULL;
        }
        extra_ptrs += parent->extra_ptrs;
        if (extra_off_out != NULL) {
            *extra_off_out = parent->extra_ptrs;
        }
    }
    KeInitObject(wc, OBJ_WINDOW_CLASS);

    if (icon != NULL) {
        KeRefObject(icon);
    }
    if (cursor != NULL) {
        KeRefObject(cursor);
    }
    strcpy(wc->name, name);
    wc->proc = proc;
    wc->extra_ptrs = extra_ptrs;
    wc->parent = parent;
    wc->icon = icon;
    wc->cursor = cursor;
    wc->flags = flags;
    
    WmLinkWindowClass(wc);

    return wc;
}

export pageable struct window_class* WmCreateWindowClass(const char* name, winproc_t proc, int flags) {
    return WmCreateWindowClassEx(name, NULL, 0, NULL, NULL, proc, flags, NULL);
}

export struct window_class* WmOpenWindowClass(const char* _name) {
    KeAcquireSpinlock(&winclass_lock);
    struct window_class* wc = classes;
    const char* name = _name == NULL ? ".DEFAULT" : _name;
    while (wc) {
        if (!strcmp(wc->name, name)) {
            KeRefObject(wc);
            KeReleaseSpinlock(&winclass_lock);
            return wc;
        }
        wc = wc->next;
    }
    KeReleaseSpinlock(&winclass_lock);
    return NULL;
}

pageable void WmInitWindowClassSubsystem() {
    KeInitSpinlock(&winclass_lock);
    classes = NULL;
    WmCreateWindowClass(".DEFAULT", WmDefaultWindowProcedure, 0);
    WmInitEditControl();
}
