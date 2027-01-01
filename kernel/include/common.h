#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdatomic.h>

#define TIMEOUT_INFINITE (-1LL)
#define TIMEOUT_INSTANT  (0)

#ifndef COMPILE_BOOTLOADER
#include <sys/types.h>
uint64_t UInt64Div10(uint64_t n, int* rem);
ssize_t FormatInt(char* out, size_t max, uint64_t v, int base);
#endif

#define MS_TO_NS(ms) ((ms) * 1000ULL * 1000ULL)

/*
 * How long to wait on something that depends on a storage device (a lock held
 * while the disk is being used, ...) before giving up with an error, rather than
 * letting a dead disk hang every thread that comes near it.
 *
 *  - TIMEOUT_DISK_ACCESS is for locks held across a single access to the device.
 *  - TIMEOUT_DISK_OPERATION is for locks held for a whole operation that makes
 *    many accesses (writing a file, mounting a disk), so it needs to be longer.
 *
 * These are for locks only. Don't use them for KeWaitIO; see the comment there.
 */
#define TIMEOUT_DISK_ACCESS     ((long long) MS_TO_NS(5000))
#define TIMEOUT_DISK_OPERATION  ((long long) MS_TO_NS(30000))

#define OS_VERSION_STRING   "Nolrem"
#define OS_VERSION_MAJOR    0x00
#define OS_VERSION_MINOR    0x01

#ifndef NULL
#define NULL ((void*) 0)
#endif

#define warn_unused __attribute__((warn_unused_result))

#define export __attribute__((used)) __attribute__((visibility ("default")))

/*
 * For the entry point of a test that nothing else in the kernel calls (RunTestSuite(), or one that is run by something
 * outside the kernel, or by hand). 'export' is what keeps a function when nothing refers to it (it is 'used', and it
 * is in the symbol table), and in a release build a test has no business being there: it is code and strings that are
 * never run, and everything the test calls is kept alive by it too. So this is 'export' in a debug build, where tests
 * are run, and nothing in a release build (NDEBUG), where the linker then drops the test and what only it uses.
 *
 * To run one of them in a release build, build it with KERNEL_DEFINES="-DKE_KEEP_TESTS=1" (see the Makefile), which
 * keeps them as in a debug build.
 */
#if defined(NDEBUG) && !defined(KE_KEEP_TESTS)
#define test_export
#else
#define test_export export
#endif

/*
 * Put this on a function that is a target of an indirect call or jump (its address is taken, e.g. it is stored in a
 * table or passed as a callback, or it is found by name and called, like a driver's InitDriver()).
 *
 * It makes the compiler leave 4 NOP bytes at the start of the function, and list where in the __patchable_function_entries
 * section (which the linker scripts keep). That is the room for an ENDBR32 (F3 0F 1E FB), which the CPU needs there
 * to allow an indirect branch when CET's indirect branch tracking is on, and which a CPU before the Pentium Pro would
 * fault on. So the bytes are NOPs, which every CPU runs, until something patches them in the CPUs that want them.
 *
 * (-fcf-protection=branch would do it all itself, but GCC will not use it with -march=i486.)
 */
#define indirect __attribute__((patchable_function_entry(4)))

#define no_ssp __attribute__((no_stack_protector))
void KeInitStackSmashProtector();

#define pageableuserexec __attribute__((section(".pageablekuser")))
#define pageableuserrodata __attribute__((section(".pageablekuserrodata")))
#define userexec __attribute__((section(".kuser")))
#define userrodata __attribute__((section(".kuserrodata")))
#define peruserdata __attribute__((section(".kperuserdata")))

#define secure //__attribute__((section(".ksecuredata")))

#define pageable __attribute__((section(".pageable")))
#define pageablerodata __attribute__((section(".pageablerodata")))

/*
 * Stops the compiler putting a function inside the one that calls it. -Os does that to a static function with one
 * caller, and a 'pageable' function that has been moved into one that isn't is locked after all. So it goes with
 * 'pageable' on a function that something locked calls.
 */
#define no_inline __attribute__((noinline))

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define ABS(a)    ((a) < 0 ? (-a) : (a))
#define CLAMP(val, min, max) MAX(MIN(val, max), min)
#define COMPARE_SIGN(a, b) ((a) > (b) ? 1 : ((a) < (b) ? -1 : 0))

#define AddVoidPtr(p, o) ((void*)(((uint8_t*)(p))+(o)))
#define SubVoidPtr(p, o) ((void*)(((uint8_t*)(p))-(o)))

#ifdef COMPILE_KERNEL

void* KeAllocHeap(size_t len);
size_t KeGetAllocationSize(void* ptr);
void KeFreeHeap(void* ptr);
void* KeReallocHeap(void* ptr, size_t new_size);

#define AllocHeap(len) KeAllocHeap(len)
#define GetAllocationSize(ptr) KeGetAllocationSize(ptr)
#define FreeHeap(ptr) KeFreeHeap(ptr)
#define ReallocHeap(ptr, new_size) KeReallocHeap(ptr, new_size)

#endif

struct point {
    int16_t x;
    int16_t y;
};

struct size {
    int16_t width;
    int16_t height;
};

struct rect {
    int16_t x;
    int16_t y;
    int16_t w;
    int16_t h;
};

#define SYSMSG_MOUSEEVENT  0
#define SYSMSG_LOWMEMORY   1
#define SYSMSG_WM_WAKE     2    /* the desktop (which the window manager's own thread runs) has something to paint */
#define SYSMSG_THREAD_TERM 3
#define SYSMSG_UNLOAD_MODULE 4  /* p_arg is the module_instance of a resident module that has asked to be closed: see KeRequestModuleUnload() */

struct window;

struct msg {
    uint16_t type;
    int i_arg;
    struct window* win;
    union {
        void* p_arg;
        struct rect rect_arg;
        struct {
            struct point point_arg1;
            struct point point_arg2;
        };
    };
};
