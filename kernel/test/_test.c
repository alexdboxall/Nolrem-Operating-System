
#include <common.h>
#include <assert.h>
#include <arch.h>

extern void RunSemAbandonTests(void);
extern void RunMsgboxTests(void);
extern void RunTimerTests(void);
extern void RunSemTimeoutTests(void);
extern void RunUserSyncTests(void);
extern void RunUserCopyTests(void);
extern void RunProcessHandleTests(void);
extern void RunSysinfoTests(void);
extern void RunUserFileTests(void);
extern void RunFpuTests(void);
extern void RunPhysTests(void);
extern void RunHeapTests(void);
extern void RunDirtyTests(void);

extern void RunSfnTests(void);
extern void RunPartscanTests(void);

#ifndef NDEBUG
/*
 * Reads a byte from each page of the kernel that can be discarded, which brings back the ones that aren't there. Some
 * of the tests stop the timer, which stops a floppy from being read (it times out or waits on sleeps), so a page that
 * a test needs and is missing then is a hang. The physical memory tests are what discard them (they use all the RAM).
 */
static void FaultInPageableKernel(void) {
    extern char __start_pageable[], __end_pageable[], __start_pageablekuser[], __end_pageablekuser[];
    for (volatile char* p = __start_pageable; p < __end_pageable; p += PAGE_SIZE) {
        (void) *p;
    }
    for (volatile char* p = __start_pageablekuser; p < __end_pageablekuser; p += PAGE_SIZE) {
        (void) *p;
    }
}
#endif

test_export void RunTestSuite(void) {
#ifndef NDEBUG
    /*
     * The FPU switching test goes first: it wants the CPU to itself and a timer that ticks, and the worker threads
     * that the timer and semaphore tests leave behind keep yielding for as long as the system runs.
     */
    RunFpuTests();
    RunPhysTests();
    FaultInPageableKernel();
    RunHeapTests();
    RunDirtyTests();

    /* Core kernel tests */
    RunTimerTests();
    RunSemTimeoutTests();
    RunSemAbandonTests();
    RunMsgboxTests();
    RunUserSyncTests();
    RunUserCopyTests();
    RunProcessHandleTests();
    RunSysinfoTests();
    RunUserFileTests();

    /* FAT tests */
    RunSfnTests();

    /* Partition table tests */
    RunPartscanTests();
#endif
}