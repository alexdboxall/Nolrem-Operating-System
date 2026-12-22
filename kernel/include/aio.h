#pragma once

#include <obj.h>
#include <mutex.h>
#include <common.h>
#include <transfer.h>
#include <vnode.h>
#include <stdatomic.h>

struct msgbox;

#define AIO_OP_READ         0
#define AIO_OP_WRITE        1
#define AIO_OP_TRUNCATE     2

/*
 * The request is part of reading a page in for the page fault handler (so it is memory that is given back when it is
 * done, and the page can't be had without it): whatever allocates for it is allowed to take memory from the part of the free
 * pool that is kept for that (see KeAllocPhysBypass() in phys.h).
 *
 * KeCreateIO() sets it for a request that a thread makes while it is itself in that state (KeEnterMemoryBypass()), which is
 * the fault handler's thread for the file read, and a filesystem's thread for the requests that it makes of the disk. The
 * thread that does the work of a request that has it (a filesystem's or a disk's, anything that is not run in the caller's
 * own thread) must use KeBeginServingIO() and KeEndServingIO() around it, so that what it allocates for it is not refused.
 */
#define AIO_FLAG_ON_CRITICAL_PAGING_PATH    (1 << 0)

struct aio {
    struct obj_header hdr;  // only needed for subIOs
    struct mutex mtx;   // starts acquired. disk releases when i/o is completed
    int flags;
    void (*callback)(void*);
    void* callback_ctxt;
    struct transfer transfer;
    int operation;
    union {
        struct {
            off_t size;
        } truncate;
    } args;
    union {
        struct vnode* node;
        struct file* file;
        void* node_or_file;
    };
    struct aio* sub;
    int result_code;
    size_t extra_data;
    _Atomic bool completed;
};


/* Returns whether it started anything, which is what KeEndServingIO() needs to be told. Call before KeSignalDoneIO(). */
bool KeBeginServingIO(const struct aio* aio);
void KeEndServingIO(bool began);

int KeCreateIO(struct aio* aio, void* node_or_file, struct transfer tr, void(*callback)(void*), void* callback_ctxt);
int KeCreateTruncateIO(struct aio* aio, void* node_or_file, off_t pos, void(*callback)(void*), void* callback_ctxt);

void KeSignalDoneIO(struct aio* aio, int result_code);
int KeWaitIO(struct aio* aio, uint64_t timeout);