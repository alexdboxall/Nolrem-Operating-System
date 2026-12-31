#include <stddef.h>
#include <cpu.h>
#include <interrupt.h>
#include <heap.h>
#include <panic.h>
#include <machine/x86.h>

/*
 * These count like everything else that turns the interrupts off. (They used to save the flags and cli/popf, which
 * would turn them back on if a lock were taken and released in between, as that would see the counter at 0.)
 */
size_t ArchLockToCpu(void) {
    KeAcquireIrqPrevent();
    return 0;
}

void ArchUnlockFromCpu(size_t rv) {
    (void) rv;
    KeReleaseIrqPrevent();
}

int ArchGetCpuNum(void) {
    return (int) ARCH_PERCPU_READ32(cpu_num);
}

pageable void ArchInitPlatformSpecificData(struct cpu_data* cpu) {
    cpu->platform_specific = KeAllocPermanentHeap(sizeof(platform_cpu_data_t));
    if (cpu->platform_specific == NULL) {
        KePanic(PANIC_OUT_OF_MEMORY);
    }
    /* The TSS, GDT and IDT are allocated by x86InitTss/Gdt/Idt, which run on
       the CPU that owns them. */
    cpu->platform_specific->tss = NULL;
    cpu->platform_specific->gdt = NULL;
    cpu->platform_specific->idt = NULL;
    /* A CPU starts with its interrupts off. The first one is the same as it was before this (KeInitKernel() releases
     * it); any other one is held off until it has started, and so does the same. */
    cpu->irq_disable_counter = 1;
    cpu->platform_specific->feature_flags = 0;        /* set by x86EnableFeatures */
    x86EnableFeatures(cpu->platform_specific);
}
