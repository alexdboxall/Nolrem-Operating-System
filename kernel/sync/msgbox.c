#include <obj.h>
#include <heap.h>
#include <common.h>
#include <sem.h>
#include <errno.h>
#include <thread.h>
#include <scheduler.h>
#include <string.h>
#include <log.h>
#include <panic.h>
#include <msgbox.h>

struct msgbox {
    struct obj_header hdr;
    uint8_t* data;
    size_t message_size;
    size_t max_count;
    size_t start_idx;
    size_t end_idx;
    struct mutex* lock;
    struct sem* empty_sem;
    struct sem* filled_sem;
    int count;
};

indirect static void KeCleanupMsgbox(void* _mbox) {
    struct msgbox* mbox = _mbox;
    FreeHeap(mbox->data);
    KeDerefObject(mbox->empty_sem);
    KeDerefObject(mbox->filled_sem);
    KeDerefObject(mbox->lock);
    FreeHeap(mbox);
}

pageable void KeInitMessageBox(void) {
    KeRegisterObjectType(OBJ_MSGBOX, KeCleanupMsgbox);
}

#define SYSTEM_MSGBOX_SIZE      8

static struct msgbox* system_mbox = NULL;

export pageable void KeInitSystemMessageBox(void) {
    system_mbox = KeCreateMessageBox(sizeof(struct msg), SYSTEM_MSGBOX_SIZE);
    if (system_mbox == NULL) {
        KePanic(PANIC_OUT_OF_MEMORY);
    }
}

export struct msgbox* KeGetSystemMessageBox(void) {
    return system_mbox;
}

export pageable struct msgbox* KeCreateMessageBox(size_t message_size, size_t max_count) {
    struct msgbox* mbox = AllocHeap(sizeof(struct msgbox));
    if (mbox == NULL) {
        return NULL;
    }
    KeInitObject(mbox, OBJ_MSGBOX);
    mbox->message_size = message_size;
    mbox->max_count = max_count;
    mbox->data = AllocHeap(message_size * max_count);
    if (mbox->data == NULL) {
        FreeHeap(mbox);
        return NULL;
    }
    mbox->start_idx = 0;
    mbox->end_idx = 0;
    mbox->lock = KeCreateMutex();
    if (mbox->lock == NULL) {
        FreeHeap(mbox->data);
        FreeHeap(mbox);
        return NULL;
    }
    mbox->empty_sem = KeCreateSem(max_count, 0);
    if (mbox->empty_sem == NULL) {
        KeDerefObject(mbox->lock);
        FreeHeap(mbox->data);
        FreeHeap(mbox);
        return NULL;
    }
    mbox->filled_sem = KeCreateSem(max_count, max_count);
    if (mbox->filled_sem == NULL) {
        KeDerefObject(mbox->empty_sem);
        KeDerefObject(mbox->lock);
        FreeHeap(mbox->data);
        FreeHeap(mbox);
        return NULL;
    }
    mbox->count = 0;
    return mbox;
}

export int KeTryReplaceOrAdd(struct msgbox* mbox, const void* compare_to,
                             const void* replace_with, int64_t timeout) {
    if (mbox == NULL || compare_to == NULL || replace_with == NULL) {
        return EINVAL;
    }

    int res = KeAcquireSem(mbox->empty_sem, timeout);
    if (res != 0) {
        return res;
    }

    res = KeAcquireMutex(mbox->lock, TIMEOUT_INFINITE);
    if (res != 0) {
        KeReleaseSem(mbox->empty_sem);
        return res;
    }

    if (mbox->count != 0) {
        size_t tail = (mbox->end_idx + mbox->max_count - 1) % mbox->max_count;
        uint8_t* tail_ptr = mbox->data + tail * mbox->message_size;
        if (memcmp(tail_ptr, compare_to, mbox->message_size) == 0) {
            memcpy(tail_ptr, replace_with, mbox->message_size);
            KeReleaseMutex(mbox->lock);
            KeReleaseSem(mbox->empty_sem);
            return 0;
        }
    }

    memcpy(mbox->data + mbox->end_idx * mbox->message_size,
           replace_with, mbox->message_size);
    mbox->end_idx = (mbox->end_idx + 1) % mbox->max_count;
    mbox->count++;
    KeReleaseMutex(mbox->lock);
    KeReleaseSem(mbox->filled_sem);
    return 0;
}

export int KePostMessage(struct msgbox* mbox, const void* msg, int64_t timeout) {
    if (mbox == NULL || msg == NULL) {
        return EINVAL;
    }

    int res;

    if (mbox == system_mbox && timeout != TIMEOUT_INSTANT) {
        res = KeAcquireSem(mbox->empty_sem, TIMEOUT_INSTANT);
        if (res != 0) {
            KePanic(PANIC_SYSTEM_MESSAGES_FULL);
        }
    } else {
        res = KeAcquireSem(mbox->empty_sem, timeout);
        if (res != 0) {
            return res;
        }
    }

    res = KeAcquireMutex(mbox->lock, TIMEOUT_INFINITE);
    if (res != 0) {
        KeReleaseSem(mbox->empty_sem);
        return res;
    }

    memcpy(mbox->data + mbox->end_idx * mbox->message_size, msg, mbox->message_size);
    mbox->end_idx = (mbox->end_idx + 1) % mbox->max_count;
    mbox->count++;
    KeReleaseMutex(mbox->lock);
    KeReleaseSem(mbox->filled_sem);
    return 0;
}

export int KeGetMessageFromMany(struct msgbox** mboxes, int count, void* msg, int64_t timeout, bool remove, int* box_out) {
    if (msg == NULL || mboxes == NULL || count <= 0) {
        return EINVAL;
    }

    /* About to wait: whatever deep call got us here is long gone, so give its memory back while we sit. */
    KeTrimKernelStack();

    struct sem* first_sem_ptr;
    struct sem** sems;
    if (count == 1) {
        sems = &first_sem_ptr;
    } else {
        sems = AllocHeap(count * sizeof(struct sem*));
        if (sems == NULL) {
            return ENOMEM;
        }
    }
    for (int i = 0; i < count; ++i) {
        if (mboxes[i] == NULL) {
            if (count > 1) FreeHeap(sems);
            return EINVAL;
        }
        sems[i] = mboxes[i]->filled_sem;
    }
    int selected_index;
    int res = KeAcquireSemFromMany(sems, count, timeout, &selected_index);
    if (res != 0) {
        if (count > 1) FreeHeap(sems);
        return res;
    }
    if (box_out != NULL) {
        *box_out = selected_index;
    }
    struct msgbox* mbox = mboxes[selected_index];
    res = KeAcquireMutex(mbox->lock, TIMEOUT_INFINITE);
    if (res != 0) {
        KeReleaseSem(mbox->filled_sem);
        if (count > 1) FreeHeap(sems);
        return res;
    }
    memcpy(msg, mbox->data + mbox->start_idx * mbox->message_size, mbox->message_size);
    if (remove) {
        mbox->start_idx = (mbox->start_idx + 1) % mbox->max_count;
        mbox->count--;
    }
    KeReleaseMutex(mbox->lock);
    if (remove) {
        KeReleaseSem(mbox->empty_sem);
    } else {
        KeReleaseSem(mbox->filled_sem);
    }
    if (count > 1) FreeHeap(sems);
    return 0;
}

export int KeGetMessage(struct msgbox* mbox, void* msg, int64_t timeout) {
    return KeGetMessageFromMany(&mbox, 1, msg, timeout, true, NULL);
}

export int KePeekMessage(struct msgbox* mbox, void* msg, int64_t timeout) {
    return KeGetMessageFromMany(&mbox, 1, msg, timeout, false, NULL);
}
