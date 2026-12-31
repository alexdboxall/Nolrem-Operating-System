#pragma once

#define PAGE_SIZE 4096

struct x86_regs;
typedef struct x86_regs* irqcontext_t;

#define ARCH_NRML_CASE_MAX_PAGES_TO_PROGRESS_INSTR		4

/* Handled specially for unaligned REP MOVS/CMPS 	*/
#define ARCH_WORST_CASE_MAX_PAGES_TO_PROGRESS_INSTR		6

#define ARCH_KRNL_PHYSICAL_BASE		0x00010000

#define ARCH_USER_AREA_BASE         0x08000000
#define ARCH_USER_AREA_LIMIT        0xC0000000

/*
 * A program (as opposed to a library) is linked to run at ARCH_USER_APP_BASE and is always loaded there, so it is below
 * the part of the address space that the allocator hands out (ARCH_USER_AREA_BASE up), and it can have everything up to there.
 */
#define ARCH_USER_APP_BASE          0x00400000
#define ARCH_USER_APP_LIMIT         ARCH_USER_AREA_BASE

/*
 * The end of every user address space is where usermode sees the 'userexec' pages of the kernel and of the drivers
 * (see KeOpenModule()). The kernel's own mapping of those pages is not a user one (a CPU with SMEP faults if the kernel
 * runs code from a page that is), so every user address space has a mapping of the same frames of its own, and they are
 * at the same place in all of them: so what a library has resolved its imports to is true for every process that uses
 * it. The allocator for user address spaces stops where this starts.
 */
#define ARCH_USER_KALIAS_BASE       0xBF000000
#define ARCH_USER_KALIAS_LIMIT      ARCH_USER_AREA_LIMIT

#define ARCH_KRNL_MAPPING_BASE      0xC0000000

/*
 * How much of the kernel mapping (which starts at ARCH_KRNL_MAPPING_BASE) the boot code maps, and so how much the
 * kernel can touch before the VMM is up: the kernel itself, then the start of the table of physical frames.
 */
#define ARCH_KRNL_BOOT_MAPPED_BYTES 0x00400000

/*
 * The table of physical frames carries on from the end of what was mapped at boot (see KeReinitPhys()), and has
 * until here to do it. Nothing else may use the addresses between the two.
 */
#define ARCH_KRNL_FRAME_TABLE_LIMIT 0xC8000000

#define ARCH_KRNL_VIRT_RANGE_BASE   0xC8000000
#define ARCH_KRNL_VIRT_RANGE_BYTES  0x30000000

#define ARCH_MAX_CPUS               16

#include <stdint.h>

struct tss {
	uint16_t link;			// used
	uint16_t unused_1;
	uint32_t esp0;			// used
	uint16_t ss0;			// used
	uint8_t unused_2[92];
	uint16_t iopb;			// used
	
} __attribute__((packed));

typedef struct {
    /* Need to keep TSS at the top, thread switching assembly needs it. */
    struct tss* tss;

    struct gdt* gdt;
    struct idt* idt;

	union {
		uint32_t feature_flags;
		struct {
			uint32_t has_SMAP_on					: 1;
			uint32_t has_MSR_IA32_PRED_CMD_bit0		: 1;
			uint32_t has_CPUID						: 1;	
			uint32_t has_TSC						: 1;
			uint32_t has_RDRAND						: 1;
			uint32_t has_IBT						: 1;
			uint32_t has_X87						: 1;	/* there is an x87 FPU (and so MMX/SSE/AVX could be) */
			uint32_t has_MMX						: 1;
			uint32_t has_FXSR						: 1;	/* FXSAVE/FXRSTOR, enabled in CR4.OSFXSR */
			uint32_t has_SSE						: 1;	/* enabled (CR4.OSFXSR and OSXMMEXCPT) */
			uint32_t has_XSAVE						: 1;	/* XSAVE/XRSTOR, enabled in CR4.OSXSAVE with XCR0 set up */
			uint32_t has_AVX						: 1;	/* enabled in XCR0 (which means has_XSAVE too) */
		};
	};

} platform_cpu_data_t;




/* We use EDX before EBX, as EBX needs to be preserved, which makes the syscalls
   longer. EDX can be trashed, so the compiler doesn't need to push/pop it.

   x86HandleInterrupt is of course in on the game:
    r->eax = KePerformSystemCall(r->eax, r->edx, r->ecx, r->ebx, r->esi);
 */
static inline size_t SystemCall(size_t arg1, size_t arg2, size_t arg3, size_t arg4, size_t arg5) {
    size_t result;

    __asm__ __volatile__ (
        "int $0x60" // 96 in decimal is 0x60 in hex
        : "=a" (result)  // Output: eax stores the return value
        : "a" (arg1),    // Input: eax
          "d" (arg2),    // Input: edx
          "c" (arg3),    // Input: ecx
          "b" (arg4),    // Input: ebx
          "S" (arg5)     // Input: esi
        : "memory"       // Clobber: tells compiler memory might change
    );

    return result;
}

static inline size_t SystemCall1(size_t arg1) {
    size_t result;

    __asm__ __volatile__ (
        "int $0x60" // 96 in decimal is 0x60 in hex
        : "=a" (result)  // Output: eax stores the return value
        : "a" (arg1)     // Input: eax
        : "memory"       // Clobber: tells compiler memory might change
    );

    return result;
}

static inline size_t SystemCall2(size_t arg1, size_t arg2) {
    size_t result;

    __asm__ __volatile__ (
        "int $0x60" // 96 in decimal is 0x60 in hex
        : "=a" (result)  // Output: eax stores the return value
        : "a" (arg1),    // Input: eax
          "d" (arg2)     // Input: edx
        : "memory"       // Clobber: tells compiler memory might change
    );

    return result;
}

static inline size_t SystemCall3(size_t arg1, size_t arg2, size_t arg3) {
    size_t result;

    __asm__ __volatile__ (
        "int $0x60" // 96 in decimal is 0x60 in hex
        : "=a" (result)  // Output: eax stores the return value
        : "a" (arg1),    // Input: eax
          "d" (arg2),    // Input: edx
          "c" (arg3)     // Input: ecx
        : "memory"       // Clobber: tells compiler memory might change
    );

    return result;
}

static inline size_t SystemCall4(size_t arg1, size_t arg2, size_t arg3, size_t arg4) {
    size_t result;

    __asm__ __volatile__ (
        "int $0x60" // 96 in decimal is 0x60 in hex
        : "=a" (result)  // Output: eax stores the return value
        : "a" (arg1),    // Input: eax
          "d" (arg2),    // Input: edx
          "c" (arg3),    // Input: ecx
          "b" (arg4)     // Input: ebx
        : "memory"       // Clobber: tells compiler memory might change
    );

    return result;
}

__attribute__((always_inline)) static inline size_t ArchRunWithIrqsOff(size_t (*func)(void)) {
    size_t ret;

    /* Yikes. */
    __asm__ volatile (
        "pushfl\n\t"
        "cli\n\t"
        "call *%1\n\t"
        "popfl"
        : "=a" (ret)
        : "r" (func)
        : "ecx", "edx", "cc", "memory"
    );

    return ret;
}

__attribute__((always_inline)) static inline size_t ArchRunWithIrqsOffWithContext(size_t (*func)(void*), void* ctxt) {
    size_t ret;

    /* Yikes. */
    __asm__ volatile (
        "pushfl\n\t"
        "cli\n\t"
        "push %2\n\t"
        "call *%1\n\t"
        "add $4, %%esp\n\t"
        "popfl"
        : "=a" (ret)
        : "r" (func), "r" (ctxt)
        : "ecx", "edx", "cc", "memory"
    );

    return ret;
}