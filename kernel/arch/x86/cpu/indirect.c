#include <common.h>
#include <log.h>
#include <arch.h>
#include <string.h>
#include <machine/x86.h>
#include <cpu.h>
#include <interrupt.h>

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
 * at the start of the function, and record where in __patchable_function_entries. (The entry points for the
 * IDT, which are in assembly, have the same: see vectors.py.)
 *
 * Which of these they are is decided by the CPU:
 *
 *      the CPU has IBT:        ENDBR32, which is patched in as the kernel starts, and IBT is turned on
 *      anything else:          nothing is done at runtime. tools/patch_indirect.py has already changed the 4 NOPs
 *                              that the compiler leaves into a single 4 byte NOP that the 486 can run (LEA ESI,
 *                              [ESI + 0]), in the kernel's file and in every driver's, when they were built. (If it
 *                              wasn't run, they are still the 4 NOPs, which is slower but is right.)
 *
 * So a CPU without IBT does no patching at all, not as the kernel starts, and not as pages are read back in. That is
 * only for a CPU with IBT: what has been loaded from a file has to be patched again when it is loaded, as the file
 * has the NOP in it, which would undo it: a page of the kernel that was thrown away and is brought back in
 * (mem/vmm.c), and a module's pages (dynlib/module.c). They use ArchPatchKernelCode() and
 * ArchPatchIndirectEntries() for that, and only when ArchPatchesIndirectEntries() says so.
 */

#define MSR_IA32_S_CET          0x6A2
#define S_CET_ENDBR_EN          (1u << 2)       /* kernel mode: indirect branches have to end up on an ENDBR */

#define CR0_WRITE_PROTECT       (1u << 16)
#define CR4_CET                 (1u << 23)

extern size_t __start___patchable_function_entries[];
extern size_t __stop___patchable_function_entries[];
extern char _kernel_end[];

static const uint8_t endbr32_bytes[4] = { 0xF3, 0x0F, 0x1E, 0xFB };     /* ENDBR32 */

/* Whether the pads are put to ENDBR32 as they are loaded: only with IBT, and decided once, before anything is loaded. */
static bool patching_pads = false;

bool ArchPatchesIndirectEntries(void) {
    return patching_pads;
}

void ArchPatchIndirectEntries(uint8_t* code, size_t virt, size_t bytes, const size_t* entries, size_t count) {
    if (!patching_pads) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        size_t entry = entries[i];

        /* One could be partly in this part: as many of its bytes as are, are done, so each part can be done alone. */
        for (size_t b = 0; b < sizeof(endbr32_bytes); ++b) {
            size_t at = entry + b;
            if (at >= virt && at - virt < bytes) {
                code[at - virt] = endbr32_bytes[b];
            }
        }
    }
}

void ArchPatchKernelCode(uint8_t* code, size_t virt, size_t bytes) {
    if (!patching_pads) {
        return;
    }
    ArchPatchIndirectEntries(code, virt, bytes, __start___patchable_function_entries,
                             (size_t) (__stop___patchable_function_entries - __start___patchable_function_entries));
}

/*
 * The kernel as it is in memory. Its code is written to, so write protect is turned off for it, and as it is
 * running some of it, it needs the interrupts off. (It is on the one CPU, so nothing else can be running what
 * is being changed.)
 */
static size_t x86PatchKernelInMemory(void) {
    /* Allow us to write to kernel memory. */
    KeAcquireIrqPrevent();
    size_t cr0 = x86GetCr0();
    cr0 &= ~(size_t) CR0_WRITE_PROTECT;
    x86SetCr0(cr0);

    ArchPatchKernelCode((uint8_t*) ARCH_KRNL_MAPPING_BASE, ARCH_KRNL_MAPPING_BASE,
                        ((size_t) _kernel_end) - ARCH_KRNL_MAPPING_BASE);

    /* Re-enable write protection. */
    cr0 |= CR0_WRITE_PROTECT;
    x86SetCr0(cr0);

    /* A jump, so that a 486 that has already looked at the bytes it is about to run does it again. */
    asm volatile ("jmp 1f\n1:" : : : "memory");
    KeReleaseIrqPrevent();
    return 0;
}

pageable void x86InitIndirectBranchTracking(void) {
    bool has_ibt = x86HasIbt();
    KeGetCpu()->platform_specific->has_IBT = has_ibt;
    if (!has_ibt) {
        /* The pads are already a single NOP, from the build (see the top of the file). */
        return;
    }

    patching_pads = true;
    x86PatchKernelInMemory();
    KeLogPrintf("CPU FEATURE: %d indirect entry points have ENDBR32\n",
                (int) (__stop___patchable_function_entries - __start___patchable_function_entries));

    size_t cr4 = x86GetCr4();
    cr4 |= CR4_CET;
    x86SetCr4(cr4);
    x86WriteMSR(MSR_IA32_S_CET, x86ReadMSR(MSR_IA32_S_CET) | S_CET_ENDBR_EN);
    KeLogPrintf("CPU FEATURE: enabling indirect branch tracking\n");
}
