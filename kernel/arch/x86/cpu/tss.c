#include <stdint.h>
#include <string.h>
#include <common.h>
#include <arch.h>
#include <heap.h>
#include <panic.h>
#include <cpu.h>
#include <machine/x86.h>

static pageable void x86LoadTss(uint16_t tss_selector) {
    asm volatile("ltr %0" : : "r" (tss_selector));
}

/*
 * Not pageable, as it is used under a spinlock / with interrupts off.
 *
 * The CPU is looked up with interrupts off, so we can't be moved onto another
 * CPU between finding its TSS and writing to it.
 *
 * This is one of the few raw cli/popf's. It's all right as it does nothing in between that takes a lock (which, with
 * the count at 0, would turn the interrupts on when it released it), and puts the flag back as it was.
 */
void ArchSetKernelEntryStack(size_t kernel_esp) {
    unsigned long flags;
    asm volatile("pushf; pop %0; cli" : "=r"(flags) : : "memory");
    KeGetCpu()->platform_specific->tss->esp0 = kernel_esp;
    asm volatile("push %0; popf" : : "r"(flags) : "memory", "cc");
}

pageable void x86InitTss(void) {
    platform_cpu_data_t* cpu_data = KeGetCpu()->platform_specific;
    
    cpu_data->tss = KeAllocPermanentHeap(sizeof(struct tss));
    if (cpu_data->tss == NULL) {
        KePanic(PANIC_OUT_OF_MEMORY);
    }
    memset(cpu_data->tss, 0, sizeof(struct tss));
    cpu_data->tss->link = 0x10;
    cpu_data->tss->esp0 = 0;
    cpu_data->tss->ss0 = 0x10;
    cpu_data->tss->iopb = sizeof(struct tss);

    uint16_t selector = x86AddTssToGdt(cpu_data->tss);
    x86LoadTss(selector);
}
