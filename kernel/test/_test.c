
#include <common.h>
#include <assert.h>

extern void RunSemAbandonTests(void);
extern void RunMsgboxTests(void);
extern void RunTimerTests(void);
extern void RunSemTimeoutTests(void);
extern void RunUserSyncTests(void);
extern void RunUserCopyTests(void);

extern void RunSfnTests(void);
extern void RunPartscanTests(void);

export void RunTestSuite(void) {
#ifndef NDEBUG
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