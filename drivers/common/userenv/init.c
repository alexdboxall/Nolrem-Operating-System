#include <process.h>
#include <errno.h>
#include <common.h>
#include <string.h>
#include <heapex.h>
#include <spinlock.h>
#include "uprocess.h"
#include "format.h"
#include "internal.h"
#include <_WINMGR/winmgr_internal.h>

/* Kernel export. */
extern int RegisterUserProcessBlock(struct userside_process_block* blk);

extern int UserMain(void);


static void UserInitFailed(int reason) {
    (void) reason;
}

static indirect void* HeapGetMemory(size_t* bytes_inout) {
    *bytes_inout = 0;
    return NULL;
}

static indirect void HeapReturnMemory(void* ptr, size_t size) {
    (void) ptr;
    (void) size;
}

export indirect void InitUserEnvironment(void) {
    struct userside_process_block upb;
    struct heap user_heap;
    
    int pid = RegisterUserProcessBlock(&upb);
    if (pid == 0) {
        UserInitFailed(ENOTRECOVERABLE);
    }
    upb.process_id = pid;

    InitHeapEx(&user_heap, HeapGetMemory, HeapReturnMemory);
    upb.heap = &user_heap;

    upb.app = AllocHeapEx(&user_heap, sizeof(struct uapp), 0);
    if (upb.app == NULL) {
        UserInitFailed(ENOMEM);
    }
    /* TODO: need a syscall for this -> WmCreateApp is ring0 code, not ring3*/
    upb.app->krnl_app_ptr = WmCreateApp();
    if (upb.app->krnl_app_ptr == NULL) {
        UserInitFailed(ENOMEM);
    }
    upb.app->modifier_state = 0;        /* probably TODO: get system's caps/numlk etc. state?*/
    memset(upb.app->keystate, 0, sizeof(upb.app->keystate));

    upb.locale = AllocHeapEx(&user_heap, sizeof(struct locale), 0);
    if (upb.locale == NULL) {
        UserInitFailed(ENOMEM);
    }
    /* TODO: this is the 'fallback' locale, or if the user sets en_AU */
    LoadAustralianLocale(upb.locale);

    InitSpinlock(&upb.lock);

    int user_res = UserMain();
    (void) user_res;
    while (true) {
        ;
    }
}