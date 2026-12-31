#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Per-CPU data, through FS.
 *
 * Every CPU has its own GDT, and in it is a data segment (X86_SEL_PERCPU) whose base is that CPU's `struct cpu_data` (see
 * x86InitGdt()). While the kernel is running FS holds that selector, so `fs:[offset]` is a field of the struct of
 * whichever CPU is executing the instruction. That is one instruction, which cannot be split up by being moved to another
 * CPU part of the way through. It is how the CPU is found, with no function call, no table, and no read of a slow
 * register.
 *
 * FS has to be loaded on every entry to the kernel from anywhere that has been using FS for something else:
 *      - interrupt.s does it on every interrupt, exception and system call (user mode can have put anything in FS),
 *      - ArchResumeHighSide() does it after the user function that ArchCallOnLowSide() called has finished,
 *      - x86LoadGdt() does it, as it is what loads the segments, and
 *      - x86EarlyCpuInit() does it for the first CPU, before there is any C code that looks for the CPU.
 * and the selector is the same on every CPU (it is the CPU's own GDT that makes it a different base). Usermode cannot load
 * it (it is a ring 0 segment), so it cannot find out what is at the base, or use it.
 *
 * `struct cpu_data` must be defined before any of these are used. (They are macros.)
 */
#define X86_SEL_PERCPU  0x30

/* Reads or writes a field of the struct of the current CPU. Volatile, so a field is read each time it is asked for, and
 * a read is not moved across something that changes which CPU the code is running on (a context switch). */
#define ARCH_PERCPU_READ32(field) __extension__ ({                                                                \
    uint32_t percpu_value_;                                                                         \
    __asm__ __volatile__("movl %%fs:%c1, %0" : "=r"(percpu_value_)                                  \
        : "i"(offsetof(struct cpu_data, field)));                                                   \
    percpu_value_;                                                                                  \
})

#define ARCH_PERCPU_WRITE32(field, value) do {                                                      \
    __asm__ __volatile__("movl %1, %%fs:%c0" : : "i"(offsetof(struct cpu_data, field)), "ir"((uint32_t) (value)));  \
} while (0)

#define ARCH_PERCPU_READ8(field) __extension__ ({                                                                 \
    uint8_t percpu_value_;                                                                          \
    __asm__ __volatile__("movb %%fs:%c1, %0" : "=q"(percpu_value_)                                  \
        : "i"(offsetof(struct cpu_data, field)));                                                   \
    percpu_value_;                                                                                  \
})

#define ARCH_PERCPU_WRITE8(field, value) do {                                                       \
    __asm__ __volatile__("movb %1, %%fs:%c0" : : "i"(offsetof(struct cpu_data, field)), "iq"((uint8_t) (value)));   \
} while (0)

/* The struct of the CPU that is running this. (`self` points to the struct it is in: that is what lets the base of a
 * segment be found from inside it.) */
#define ARCH_PERCPU_SELF() ((struct cpu_data*) ARCH_PERCPU_READ32(self))
