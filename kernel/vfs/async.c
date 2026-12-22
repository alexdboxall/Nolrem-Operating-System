
#include <transfer.h>
#include <string.h>
#include <errno.h>
#include <arch.h>
#include <log.h>
#include <mutex.h>
#include <assert.h>
#include <heap.h>
#include <msgbox.h>
#include <aio.h>
#include <vnode.h>
#include <phys.h>

/* 
 Create (KeCreateIO) -> Queue -> Done (disk side calls KeSignalDoneIO) -> Complete (after KeWaitIO called)
 */


export void KeSignalDoneIO(struct aio* aio, int result_code) {
    aio->result_code = result_code;
    KeReleaseMutex(&aio->mtx);
}

/* What a request made now is for: see AIO_FLAG_ON_CRITICAL_PAGING_PATH. */
static int KeCurrentIoFlags(void) {
    return KeIsMemoryBypassActive() ? AIO_FLAG_ON_CRITICAL_PAGING_PATH : 0;
}

export bool KeBeginServingIO(const struct aio* aio) {
    if (aio == NULL || !(aio->flags & AIO_FLAG_ON_CRITICAL_PAGING_PATH)) {
        return false;
    }
    KeEnterMemoryBypass();
    return true;
}

export void KeEndServingIO(bool began) {
    if (began) {
        KeLeaveMemoryBypass();
    }
}

export int KeCreateTruncateIO(struct aio* aio, void* node_or_file, off_t pos, void(*callback)(void*), void* callback_ctxt) {
    KeInitStaticMutex(&aio->mtx);
    aio->flags = KeCurrentIoFlags();
    int res = KeAcquireMutex(&aio->mtx, TIMEOUT_INSTANT);
    (void) res; assert(res == 0);
    aio->operation = AIO_OP_TRUNCATE;
    aio->completed = false;
    aio->node_or_file = node_or_file;
    aio->sub = NULL;
    aio->args.truncate.size = pos;
    KeRefObject(node_or_file);
    aio->callback = callback;
    aio->callback_ctxt = callback_ctxt;
    return 0;
}

export int KeCreateIO(struct aio* aio, void* node_or_file, struct transfer tr, void(*callback)(void*), void* callback_ctxt) {
    KeInitStaticMutex(&aio->mtx);
    aio->flags = KeCurrentIoFlags();
    int res = KeAcquireMutex(&aio->mtx, TIMEOUT_INSTANT);
    (void) res; assert(res == 0);
    aio->transfer = tr;
    aio->operation = tr.direction == TRANSFER_WRITE ? AIO_OP_WRITE : AIO_OP_READ;
    aio->completed = false;
    aio->node_or_file = node_or_file;
    aio->sub = NULL;
    KeRefObject(node_or_file);
    aio->callback = callback;
    aio->callback_ctxt = callback_ctxt;
    return 0;
}

/* 
 * Must be called before you read the result of the aio.
 * If trying to do sync io, call this straight after requesting.
 * If doing async io, call this when you're ready for the result.
 * If it returns with EAGAIN or ETIMEDOUT, you can safely call it again.
 */
export int KeWaitIO(struct aio* aio, uint64_t timeout) {
    if (aio->completed) {
        return EALREADY;
    }
    int res;
    if (aio->sub != NULL) {
        res = KeWaitIO(aio->sub, timeout);
        if (res == EAGAIN || res == ETIMEDOUT) {
            /* Not completed yet, allow to try again later. */
        return res;
        }
        if (res != 0) {
            goto cleanup_on_err;
        }
        aio->sub = NULL;
    }
    res = KeAcquireMutex(&aio->mtx, timeout);
    if (res == EAGAIN || res == ETIMEDOUT) {
        /* Not completed yet, allow to try again later. */
        return res;
    }
    if (res != 0) {
        goto cleanup_on_err;
    }

    aio->completed = true;
    KeDerefObject(aio->node);
    KeDestroyStaticMutex(&aio->mtx);
    res = aio->result_code;
    if (aio->callback != NULL) {
        aio->callback(aio->callback_ctxt);
    }
    return res;

cleanup_on_err:
    aio->completed = true;
    KeDerefObject(aio->node);
    KeDestroyStaticMutex(&aio->mtx);
    return res;
}
