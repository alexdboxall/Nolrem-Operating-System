#include <common.h>
#include <harderror.h>
#include <log.h>
#include <stdatomic.h>
#include <phys.h>

static _Atomic(ke_hard_error_handler_t) hard_error_handler = NULL;

export pageable void KeSetHardErrorHandler(ke_hard_error_handler_t handler) {
    atomic_store(&hard_error_handler, handler);
}

export int KeHardError(int herrno) {
    KeLogPrintf("Hard error %d\n", herrno);
    ke_hard_error_handler_t handler = atomic_load(&hard_error_handler);
    if (handler == NULL) {
        KeLogPrintf("Hard error %d, and nothing is able to report it.\n", herrno);
        return herrno != 0 ? herrno : -1;
    }

    /* Telling the user needs memory too (a window, a bitmap), from the frames that are kept for it. */
    KeEnterMemoryEmergency();
    int res = handler(herrno);
    KeLeaveMemoryEmergency();
    return res;
}
