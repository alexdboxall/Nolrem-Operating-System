
#include <bootloader.h>
#include <common.h>
#include <obj.h>
#include <process.h>
#include <log.h>
#include <panic.h>
#include <heap.h>
#include <phys.h>
#include <timer.h>
#include <allocvirt.h>
#include <csprng.h>
#include <dc.h>
#include <vnode.h>
#include <vfs.h>
#include <cpu.h>
#include <interrupt.h>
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
#include <diskcache.h>
#include <prof.h>
#include <bootvideo.h>
#include <dev.h>
#include <msgbox.h>
#include <arch.h>
#include <errno.h>
#include <aio.h>

#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>

#include <_test.h>

/*
 * ClipDraw and the window manager are modules, which are loaded here (so the system can't be used without them) and
 * are never closed. WINMGR depends on CLIPDRAW, so that one goes first (the loader finds a dependency by the name
 * of a module that is already loaded). Each has an InitDriver(), and the window manager also has WmMainloop(),
 * which is what this thread is from then on.
 */
#define CLIPDRAW_PATH   "drv0:/SYSTEM/CLIPDRAW.SYS"
#define WINMGR_PATH     "drv0:/SYSTEM/WINMGR.SYS"

#ifndef NDEBUG
extern void RunUserModuleTests(void);
#endif

export pageable struct module_instance* KeLoadResidentModule(const char* path) {
    struct module_instance* inst;
    int res = KeOpenModule(KeGetKernelVas(), path, MODVER_ANY, 0, 0, &inst);
    if (res != 0) {
        KeLogPrintf("Couldn't load %s (error %d)\n", path, res);
        KePanic(PANIC_DRIVER_FAULT);
    }
    return inst;
}

export pageable size_t KeFindResidentModuleSymbol(struct module_instance* inst, const char* path, const char* name) {
    size_t addr = KeResolveSymbol(inst, name);
    if (addr == 0) {
        KeLogPrintf("%s has no %s()\n", path, name);
        KePanic(PANIC_DRIVER_FAULT);
    }
    return addr;
}

typedef void (*wm_mainloop_func_t)(void) __attribute__((noreturn));

export _Noreturn void KeInitKernelResidentPortion(void) {
    KeMarkPageableSegmentsDiscardable();

    struct module_instance* clipdraw = KeLoadResidentModule(CLIPDRAW_PATH);
    ((void (*)(void)) KeFindResidentModuleSymbol(clipdraw, CLIPDRAW_PATH, "InitDriver"))();
#ifndef NDEBUG
    RunTestSuite();
#endif

    /* WINMGR.SYS */
    struct module_instance* winmgr = KeLoadResidentModule(WINMGR_PATH);
    ((void (*)(void)) KeFindResidentModuleSymbol(winmgr, WINMGR_PATH, "InitDriver"))();
#ifndef NDEBUG
    RunUserModuleTests();       /* the libraries of usermode need the window manager */
#endif
    ((wm_mainloop_func_t) KeFindResidentModuleSymbol(winmgr, WINMGR_PATH, "WmMainloop"))();
}


/* 
 * This stuff will be discardable, so we'd better finish up this before we turn
 * on the discarder!
 */
export no_ssp _Noreturn pageable void KeInitKernel(struct kernel_boot_info* boot_info) {
    KeInitLog();
    KeInitBootstrapHeap();
    KeInitVmm();
    KeInitCpuTable();
    KeInitKernelVirtArena();
    KeInitTimer();
    ArchInit();
    KeInitCsprng();
    KeInitStackSmashProtector();
    ArchCallGlobalConstructors();

    /* Before KeInitPhys, which gives the memory that this is in back. */
    KeInitBootVideo(boot_info);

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
    KeReinitPhys();                 /* the VMM is up: map the rest of the frame table (it must be before the discarder is on) */
    KeInitScheduler();
    KeReleaseIrqPrevent();          /* the one that has been held since the start: the interrupts come on */
    KeInitCpzImages();
    KeInitMessageBox();
    KeInitSystemMessageBox();
    KeInitModule();
    KeInitVnode();
    KeInitDiskUtil();
    KeInitFile();
    KeInitFilesystemTable();
    KeInitUserRefType();
    KeInitProcess();
    KeInitSyscalls();
    KeInitVfs();
    KeInitDiskCache();
    KeInitNullDevice();
    ArchInit2();
    KeLoadKernelModule();
    if (KeCreateThread(KeGetKernelVas(), KeLowPriorityBackgroundThread, NULL) == NULL) {
        /* Not fatal: it only does housekeeping (zeroed pages, purging caches), so just say so. */
        KeLogPrintf("Couldn't start the low priority background thread.\n");
    }
    KeInitKernelResidentPortion();
}
