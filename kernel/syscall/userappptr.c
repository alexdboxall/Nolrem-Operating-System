#include <common.h>
#include <obj.h>
#include <string.h>
#include <syscall.h>
#include <uobj.h>
#include <process.h>

#define TYPE_REF    0
#define TYPE_DEREF  1

/* 
 * On read, returns 0 if fail (not yet set), otherwise the address.
 * On write, returns 0 if fail (already set), otherwise the PID.
 */
indirect pageable size_t SysUserAppPtr(size_t ptr, size_t, size_t, size_t) {
    struct process* prcs = KeGetCurrentProcessAndRef();
    size_t retv = 0;

    if (ptr == 0) {
        /* Read. */
        if (prcs->user_ptr == NULL) {
            KeSetLastUserError(EINVAL);
        } else {
            retv = (size_t) prcs->user_ptr;
        }

    } else {
        /* Write. */
        if (prcs->user_ptr == NULL) {
            prcs->user_ptr = (void*) ptr;
            retv = prcs->process_id;
        } else {
            KeSetLastUserError(EALREADY);
            retv = 0;
        }
    }

    KeDerefObject(prcs);
    return retv;
}

struct userside_process_block;

export pageableuserexec int RegisterUserProcessBlock(struct userside_process_block* blk) {
    return SystemCall2(SYS_UserAppPtr, (size_t) blk);
}

export pageableuserexec struct userside_process_block* GetUserProcessBlock(void) {
    return (struct userside_process_block*) SystemCall2(SYS_UserAppPtr, 0);
}
