
#include <common.h>
#include <assert.h>

extern void RunSemAbandonTests(void);
extern void RunMsgboxTests(void);
extern void RunTimerTests(void);
extern void RunSemTimeoutTests(void);
extern void RunUserSyncTests(void);

extern void RunSfnTests(void);
extern void RunCdfsTests(void);
extern void RunPartscanTests(void);

export void RunTestSuite(void) {
#ifndef NDEBUG
    /* Core kernel tests */
    RunTimerTests();
    RunSemTimeoutTests();
    RunSemAbandonTests();
    RunMsgboxTests();
    RunUserSyncTests();

    /* FAT tests */
    RunSfnTests();

    /* Optical disc filesystem tests */
    RunCdfsTests();

    /* Partition table tests */
    RunPartscanTests();
#endif
}