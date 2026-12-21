
#include <common.h>
#include <log.h>
#include <arch.h>
#include <cpu.h>
#include <heap.h>
#include <panic.h>

struct idt_entry
{
	uint16_t isr_offset_low;
	uint16_t segment_selector;
	uint8_t reserved;
	uint8_t type;
	uint16_t isr_offset_high;

} __attribute__((packed));

struct idt_ptr
{
	uint16_t size;
	size_t location;
} __attribute__((packed));

/*
 * The IDT only goes up to and including vector 0x61 (the return from a system call, which is the last that is used), so
 * anything above that is a general protection fault. This has to be the same as VECTORS in vectors.py, which makes the
 * entry point of each vector (isr_vectors).
 */
#define IDT_VECTORS 0x62
extern size_t isr_vectors[IDT_VECTORS];

/*
 * One of these is allocated for each CPU, and hangs off of the CPU's
 * platform_cpu_data_t. Only this file knows the layout (the pointer in
 * platform_cpu_data_t is to an opaque `struct idt`).
 */
struct idt
{
	struct idt_entry entries[IDT_VECTORS];
	struct idt_ptr ptr;
};

static pageable void x86SetIdtEntry(struct idt* idt, int num, size_t isr_addr, uint8_t type)
{
	idt->entries[num].isr_offset_low = (isr_addr & 0xFFFF);
	idt->entries[num].isr_offset_high = (isr_addr >> 16) & 0xFFFF;
	idt->entries[num].segment_selector = 0x08;
	idt->entries[num].reserved = 0;
	idt->entries[num].type = type;
}

pageable void x86LoadIdt(size_t idtPtr) {
    __asm__ volatile (
        "lidt (%0)"
        :
        : "r" (idtPtr)
        : "memory"
    );
}

pageable void x86InitIdt(void) {
	platform_cpu_data_t* cpu_data = KeGetCpu()->platform_specific;

	cpu_data->idt = KeAllocPermanentHeap(sizeof(struct idt));
	if (cpu_data->idt == NULL) {
		KePanic(PANIC_OUT_OF_MEMORY);
	}
	struct idt* idt = cpu_data->idt;

	for (int i = 0; i < IDT_VECTORS; ++i) {
		x86SetIdtEntry(idt, i, isr_vectors[i], (i == 96 || i == 97) ? 0xEE : 0x8E);
	}

	idt->ptr.location = (size_t) &idt->entries;
	idt->ptr.size = sizeof(idt->entries) - 1;
	
	x86LoadIdt((size_t) &idt->ptr);
}
