#include <common.h>
#include <log.h>
#include <arch.h>
#include <string.h>
#include <machine/x86.h>

/*
 * Indirect branch tracking (IBT), which is part of Intel's CET.
 *
 * With it on, after an indirect call or jump (or an interrupt, exception or system call, which go to the entry point
 * in the IDT) the CPU wants the first instruction at the other end to be an ENDBR32, and if it isn't then it
 * raises a control protection fault (#CP). It means that if something overwrites a function pointer, it can't be
 * used to start running from the middle of a function, or at a function that isn't meant to be called that way.
 *
 * The ENDBR32 is F3 0F 1E FB. It does nothing on a CPU from the Pentium Pro on (it is in what they treat as a NOP), but
 * the 486 and the Pentium fault on it. And GCC will not put it in when it is making code for the 486 anyway. So, for
 * what is called indirectly, we have the 'indirect' macro (common.h), which has the compiler leave 4 bytes
 * at the start of the function, and record where in __patchable_function_entries. (The 256 entry points for the
 * IDT, which are in assembly, have the same: see vectors.py.)
 *
 * Which of these they are is chosen as the kernel starts, when it knows what the CPU can do:
 *
 *      the CPU has IBT:        ENDBR32, and IBT is turned on
 *      anything else:          a single 4 byte NOP that the 486 can do (LEA ESI, [ESI + 0]), which is faster than
 *                              the 4 separate NOPs that the compiler leaves there.
 *
 * What has been loaded from a file has to be done again when it is loaded, as that is what the file has: a page of the
 * kernel that was thrown away and is brought back in (mem/vmm.c), and a module's pages (dynlib/module.c). They use
 * ArchPatchKernelCode() and ArchPatchIndirectEntries() for that.
 */

#define MSR_IA32_S_CET          0x6A2
#define S_CET_ENDBR_EN          (1u << 2)       /* kernel mode: indirect branches have to end up on an ENDBR */

#define CR0_WRITE_PROTECT       (1u << 16)
#define CR4_CET                 (1u << 23)

/*
 * Set X86_FORCE_ENDBR_PADS to put the ENDBR32 bytes in, even on a CPU that can't do IBT (and so has IBT left off). It's
 * for trying it out on something that runs ENDBR32 as the NOP that it is, like an emulator that has no CET.
 */

extern size_t __start___patchable_function_entries[];
extern size_t __stop___patchable_function_entries[];
extern char _kernel_end[];

/* What is put in the 4 bytes. Not const, as it is chosen as the kernel starts. */
static uint8_t pad_bytes[4] = { 0x8D, 0x74, 0x26, 0x00 };           /* LEA ESI, [ESI + 0] */
static const uint8_t endbr32_bytes[4] = { 0xF3, 0x0F, 0x1E, 0xFB };

static bool ibt_on = false;

/* ---- Patching ---------------------------------------------------------------------------- */

void ArchPatchIndirectEntries(uint8_t* code, size_t virt, size_t bytes, const size_t* entries, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        size_t entry = entries[i];

        /* One could be partly in this part: as many of its bytes as are, are done, so each part can be done alone. */
        for (size_t b = 0; b < sizeof(pad_bytes); ++b) {
            size_t at = entry + b;
            if (at >= virt && at - virt < bytes) {
                code[at - virt] = pad_bytes[b];
            }
        }
    }
}

void ArchPatchKernelCode(uint8_t* code, size_t virt, size_t bytes) {
    ArchPatchIndirectEntries(code, virt, bytes, __start___patchable_function_entries,
                             (size_t) (__stop___patchable_function_entries - __start___patchable_function_entries));
}

/*
 * The kernel as it is in memory. Its code is written to, so write protect is turned off for it, and as it is
 * running some of it, it needs the interrupts off. (It is on the one CPU, so nothing else can be running what
 * is being changed.)
 */
static void x86PatchKernelInMemory(void) {
    size_t flags;
    size_t cr0;
    asm volatile ("pushf; pop %0; cli" : "=r"(flags) : : "memory");
    asm volatile ("mov %%cr0, %0" : "=r"(cr0));
    asm volatile ("mov %0, %%cr0" : : "r"(cr0 & ~(size_t) CR0_WRITE_PROTECT) : "memory");

    ArchPatchKernelCode((uint8_t*) ARCH_KRNL_MAPPING_BASE, ARCH_KRNL_MAPPING_BASE,
                        ((size_t) _kernel_end) - ARCH_KRNL_MAPPING_BASE);

    asm volatile ("mov %0, %%cr0" : : "r"(cr0) : "memory");

    /* A jump, so that a 486 that has already looked at the bytes it is about to run does it again. */
    asm volatile ("jmp 1f\n1:" : : : "memory");
    asm volatile ("push %0; popf" : : "r"(flags) : "memory", "cc");
}

/* ---- Turning it on ----------------------------------------------------------------------- */

/* On this CPU. Needs the pads to have been done (and the IDT, which has to be able to take a #CP). */
void x86EnableIndirectBranchTracking(void) {
    size_t cr4;
    asm volatile ("mov %%cr4, %0" : "=r"(cr4));
    asm volatile ("mov %0, %%cr4" : : "r"(cr4 | CR4_CET) : "memory");       /* (needs CR0.WP, which is on) */

    x86WriteMSR(MSR_IA32_S_CET, x86ReadMSR(MSR_IA32_S_CET) | S_CET_ENDBR_EN);
}

bool x86IsIndirectBranchTrackingOn(void) {
    return ibt_on;
}

pageable void x86InitIndirectBranchTracking(void) {
    bool has_ibt = x86HasIbt();

#ifdef X86_FORCE_ENDBR_PADS
    bool use_endbr = true;
#else
    bool use_endbr = has_ibt;
#endif
    if (use_endbr) {
        memcpy(pad_bytes, endbr32_bytes, sizeof(pad_bytes));
    }

    x86PatchKernelInMemory();
    KeLogPrintf("CPU FEATURE: %d indirect entry points have %s\n",
                (int) (__stop___patchable_function_entries - __start___patchable_function_entries),
                use_endbr ? "ENDBR32" : "a 4 byte NOP");

    if (has_ibt) {
        x86EnableIndirectBranchTracking();
        ibt_on = true;
        KeLogPrintf("CPU FEATURE: enabling indirect branch tracking\n");
    }
}
