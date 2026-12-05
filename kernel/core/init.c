
#include <bootloader.h>
#include <common.h>
#include <obj.h>
#include <log.h>
#include <panic.h>
#include <heap.h>
#include <phys.h>
#include <timer.h>
#include <allocvirt.h>
#include <dc.h>
#include <vnode.h>
#include <vfs.h>
#include <cpu.h>
#include <cpz.h>
#include <file.h>
#include <filesystem.h>
#include <module.h>
#include <syscall.h>
#include <rwlock.h>
#include <fcntl.h>
#include <vmm.h>
#include <sem.h>
#include <scheduler.h>
#include <thread.h>
#include <diskutil.h>
#include <dev.h>
#include <msgbox.h>
#include <arch.h>
#include <errno.h>
#include <aio.h>

#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>

#include <_test.h>

export pageable _Noreturn void KeInitKernelResidentPortion(void) {
    extern void CdInit();
    extern void WmInit();
    extern _Noreturn void WmMainloop();

    KeMarkPageableSegmentsDiscardable();
    /*while (KeDiscardPage() != NULL) {
        ;
    }*/

    CdInit();
#ifndef NDEBUG
    RunTestSuite();
#endif

    WmInit();
    WmMainloop();
}


/* 
 * This stuff will be discardable, so we'd better finish up this before we turn
 * on the discarder!
 */
export _Noreturn pageable void KeInitKernel(struct kernel_boot_info* boot_info) {
    KeInitLog();
    KeInitBootstrapHeap();
    KeInitVmm();
    KeInitCpuTable();
    KeInitKernelVirtArena();
    KeInitTimer();
    ArchInit();
    ArchCallGlobalConstructors();

    KeInitPhys(
        (void*)((size_t) boot_info->ram_table + ARCH_KRNL_MAPPING_BASE), 
        boot_info->num_ram_table_entries
    );
    
    /* We can't use the boot table from this point forwards, as
     * KeInitPhys ends by reclaiming the RAM used behind `boot_info`. */
    boot_info = NULL;

    KeInitSem();
    KeInitRwLock();
    KeInitThread();
    KeCreateInitialVas();
    KeInitScheduler();
    ArchEnableInterrupts();
    KeInitCpzImages();
    KeInitMessageBox();
    KeInitSystemMessageBox();
    KeInitModule();
    KeInitVnode();
    KeInitDiskUtil();
    KeInitFile();
    KeInitFilesystemTable();
    KeInitUserRefType();
    KeInitSyscalls();
    KeInitVfs();
    KeInitNullDevice();
    ArchInit2();
    KeLoadKernelModule();
    if (KeCreateThreadEx(KeGetKernelVas(), KeLowPriorityBackgroundThread, NULL, 1024) == NULL) {
        /* Not fatal: it only does housekeeping (zeroed pages, purging caches), so just say so. */
        KeLogPrintf("Couldn't start the low priority background thread.\n");
    }
    KeInitKernelResidentPortion();
}
