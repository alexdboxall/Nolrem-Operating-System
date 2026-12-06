#include <common.h>
#include <thread.h>
#include <obj.h>
#include <scheduler.h>
#include <heap.h>
#include <vmm.h>
#include <errno.h>
#include <arch.h>
#include <log.h>

struct process {
    struct obj_header hdr;
};

export struct process* KeCreateProcess() {
    struct thread* prcs = AllocHeap(sizeof(struct process));
    if (prcs == NULL) {
        return NULL;
    }
    KeInitObject(prcs, OBJ_PROCESS);
    return prcs;
}

export int KeStartProcess(struct process* process) {

}

pageable void KeInitProcess(void) { 
    KeRegisterObjectType(OBJ_PROCESS, KeCleanupProcess);
}
