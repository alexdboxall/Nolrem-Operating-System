
#include <common.h>
#include <assert.h>

extern void RunSemAbandonTests(void);
extern void RunMsgboxTests(void);
extern void RunTimerTests(void);
extern void RunSemTimeoutTests(void);
extern void RunUserSyncTests(void);
extern void RunUserCopyTests(void);
extern void RunFpuTests(void);
extern void RunPhysTests(void);
extern void RunHeapTests(void);

extern void RunSfnTests(void);
extern void RunPartscanTests(void);

export void RunTestSuite(void) {
#ifndef NDEBUG
    /*
     * The FPU switching test goes first: it wants the CPU to itself and a timer that ticks, and the worker threads
     * that the timer and semaphore tests leave behind keep yielding for as long as the system runs.
     */
    RunFpuTests();
    RunPhysTests();
    RunHeapTests();

    /* Core kernel tests */
    RunTimerTests();
    RunSemTimeoutTests();
    RunSemAbandonTests();
    RunMsgboxTests();
    RunUserSyncTests();
    RunUserCopyTests();

    /* FAT tests */
    RunSfnTests();

    /* Partition table tests */
    RunPartscanTests();
#endif
}