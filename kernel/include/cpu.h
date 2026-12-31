#pragma once

#include <arch.h>

/*
 * One of these for each CPU. Where there is one running the code is found through the architecture's own per-CPU
 * mechanism (<machine/percpu.h>: on x86 it is the FS register), which can get to any field of the struct of the
 * current CPU in one instruction. The existing fields stay where they are, as assembly (ArchSwitchThread) uses their
 * offsets.
 *
 * The alignment keeps one CPU's data out of the cache lines of another's.
 */
struct cpu_data {
    struct vas* current_vas;
    struct thread* current_thread;
    platform_cpu_data_t* platform_specific;
    int cpu_num;
    uint32_t irq_disable_counter;
    bool saved_interrupt_enabled;

    /* A pointer to this struct. Set when the table is made (and statically for the first CPU, as it is used before
     * there is any code to make it). It is what KeGetCpu() reads. */
    struct cpu_data* self;
}  __attribute__((aligned(64)));

extern struct cpu_data ke_cpu_table[ARCH_MAX_CPUS];

#include <machine/percpu.h>

void KeInitCpuTable(void);
int KeRegisterNewCpu(void);
int KeGetNumActiveCpus(void);
struct cpu_data* KeGetCpu(void);