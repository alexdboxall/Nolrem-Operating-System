#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdatomic.h>

#define TIMEOUT_INFINITE (-1LL)
#define TIMEOUT_INSTANT  (0)

#ifdef COMPILE_KERNEL
#include <sys/types.h>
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

#define pageableuserexec __attribute__((section(".pageablekuser")))
#define pageableuserrodata __attribute__((section(".pageablekuserrodata")))
#define userexec __attribute__((section(".kuser")))
#define userrodata __attribute__((section(".kuserrodata")))
#define peruserdata __attribute__((section(".kperuserdata")))

#define secure __attribute__((section(".ksecuredata")))

#define pageable __attribute__((section(".pageable")))
#define pageablerodata __attribute__((section(".pageablerodata")))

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
