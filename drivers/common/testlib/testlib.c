#include <stdint.h>
#include <stddef.h>
#include <common.h>

/*
 * A library for usermode, for the tests of the module loader.
 *
 * It imports one function of the kernel and one of the window manager that are 'userexec' (so what it gets is where
 * usermode sees them, in the user alias area), and has what a library has that is not code: data (which every process has
 * its own of), zeroed data, and a pointer in the data to something in the library, which has to be relocated.
 */

extern size_t EncodeUtf8(uint32_t cp, char out[4]);     /* kernel/core/utf8.c */
extern void* GetDesktopWindow(void);                    /* drivers/common/winmgr/syscall/getwindows.c */

#define TESTLIB_MAGIC   0x7E57714B

export int TestLibCounter = TESTLIB_MAGIC;
export int TestLibZero;
static const char kName[] = "TESTLIB";
export const char* TestLibName = kName;

export int TestLibCallKernel(void) {
    char out[4];
    return (int) EncodeUtf8(0x20AC, out);               /* the euro sign: 3 bytes */
}

export size_t TestLibCallWindowManager(void) {
    return (size_t) GetDesktopWindow();
}

export int TestLibEntry(void) {
    return ++TestLibCounter + (int) TestLibZero;
}
