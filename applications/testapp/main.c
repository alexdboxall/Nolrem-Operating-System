#include <stdint.h>
#include <stddef.h>
#include <common.h>

/*
 * A program for usermode, for the tests of the module loader. It is linked for ARCH_USER_APP_BASE (see userapp.ld), and
 * uses TESTLIB.SYS (which is not loaded when it is, so the loader has to find it) and the kernel.
 */

extern size_t EncodeUtf8(uint32_t cp, char out[4]);     /* the kernel's, 'userexec' */
extern int TestLibCallKernel(void);                     /* TESTLIB.SYS */
extern int TestLibCounter;                              /* TESTLIB.SYS (its data) */

#define TESTAPP_MAGIC   0x1A9F00D5

export int TestAppData = TESTAPP_MAGIC;
export int TestAppZero;
static const char kGreeting[] = "hello from TESTAPP";
export const char* TestAppGreeting = kGreeting;

export int TestAppMain(void) {
    char out[4];
    return TestLibCallKernel() + (int) EncodeUtf8('A', out) + TestLibCounter + TestAppZero;
}

export _Noreturn void TestAppStart(void) {
    (void) TestAppMain();
    while (true) {
        ;
    }
}
