#include <stdint.h>
#include <string.h>
#include <log.h>
#include <common.h>
#include <cpu.h>
#include <arch.h>

struct vas;
struct thread;

/*
 * The first CPU's `self` is set here and not by KeInitCpuTable(), as KeGetCpu() is used (by every spinlock) from the
 * very start of the kernel, and its struct, and the means of finding it (x86EarlyCpuInit()), are all that it needs.
 */
struct cpu_data ke_cpu_table[ARCH_MAX_CPUS] = {
    /* The interrupts are off when the kernel starts, and so have been 'held off' by one thing until KeInitKernel() has
     * done enough that they can come on (its KeReleaseIrqPrevent()). */
    [0] = { .self = &ke_cpu_table[0], .irq_disable_counter = 1 },
};

/* These are offsets that the assembly uses (InterruptCommonHandler, ArchResumeHighSide, ArchSwitchThread). */
_Static_assert(offsetof(struct cpu_data, platform_specific) == 8, "ArchSwitchThread uses this offset");
_Static_assert(offsetof(struct cpu_data, irq_disable_counter) == 16, "interrupt.s and lowside.s use this offset");
_Atomic int num_cpus_attempt_started = 1;
_Atomic int num_cpus_reported_started = 1;

export struct cpu_data* KeGetCpu(void) {
    return ARCH_PERCPU_SELF();
}

pageable void KeInitCpuTable(void) {
    for (int i = 0; i < ARCH_MAX_CPUS; ++i) {
        ke_cpu_table[i].cpu_num = i;
        ke_cpu_table[i].self = &ke_cpu_table[i];
    }
    ArchInitPlatformSpecificData(&ke_cpu_table[0]);
}

export pageable int KeRegisterNewCpu() {
    int idx = num_cpus_reported_started++;
    ArchInitPlatformSpecificData(&ke_cpu_table[idx]);
    return idx;
}

export int KeGetNumActiveCpus() {
    return num_cpus_reported_started;
}
