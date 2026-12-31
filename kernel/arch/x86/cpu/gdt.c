
#include <common.h>
#include <log.h>
#include <arch.h>
#include <cpu.h>
#include <heap.h>
#include <panic.h>
#include <machine/x86.h>

struct gdt_entry
{
	uint16_t limit_low;
	uint16_t base_low;
	uint8_t base_middle;
	uint8_t access;
	uint8_t flags_and_limit_high;
	uint8_t base_high;
	
} __attribute__((packed));

struct gdt_ptr
{
	uint16_t size;
	size_t location;
} __attribute__((packed));


/* Not pageable, as x86EarlyCpuInit() uses it before anything can be paged. */
static struct gdt_entry x86CreateGdtEntry(size_t base, size_t limit, uint8_t access, uint8_t gran)
{
	return (struct gdt_entry) {
		.base_low 			  = base & 0xFFFF, 
		.base_middle 	  	  = (base >> 16) & 0xFF, 
		.base_high 			  = (base >> 24) & 0xFF, 
		.limit_low 			  = limit & 0xFFFF,
		.flags_and_limit_high = ((limit >> 16) & 0xF) | ((gran & 0xF) << 4),
		.access 			  = access,
	};
}

/* The GDT selectors. 0x08, 0x10 and 0x30 are also used by name in the assembly. */
#define GDT_NULL        0
#define GDT_KCODE       1
#define GDT_KDATA       2
#define GDT_UCODE       3
#define GDT_UDATA       4
#define GDT_TSS         5
#define GDT_PERCPU      6

_Static_assert(GDT_PERCPU * 8 == X86_SEL_PERCPU, "per-CPU selector");

/*
 * One of these is allocated for each CPU, and hangs off of the CPU's
 * platform_cpu_data_t. Only this file knows the layout (the pointer in
 * platform_cpu_data_t is to an opaque `struct gdt`).
 */
struct gdt
{
	struct gdt_entry entries[7];
	struct gdt_ptr ptr;
};

static pageable struct gdt* x86GetGdt(void) {
	return KeGetCpu()->platform_specific->gdt;
}

void x86LoadGdt(size_t gdtPtr) {
    __asm__ volatile (
        "lgdt (%0)\n\t"
        "ljmp $0x08, $1f\n\t"
        "1:\n\t"
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%ss\n\t"
        "mov %1, %%ax\n\t"
        "mov %%ax, %%fs\n\t"
        :
        : "r" (gdtPtr), "i" (X86_SEL_PERCPU)
        : "eax", "memory"
    );
}

/* Fills in a GDT (everything but the TSS, which comes later). `cpu` is whose per-CPU segment it is. */
static void x86FillGdt(struct gdt* gdt, struct cpu_data* cpu) {
	gdt->entries[GDT_NULL]   = x86CreateGdtEntry(0, 0, 0, 0);
	gdt->entries[GDT_KCODE]  = x86CreateGdtEntry(0, 0xFFFFFFFF, 0x9A, 0xC);
	gdt->entries[GDT_KDATA]  = x86CreateGdtEntry(0, 0xFFFFFFFF, 0x92, 0xC);
	gdt->entries[GDT_UCODE]  = x86CreateGdtEntry(0, 0xFFFFFFFF, 0xFA, 0xC);
	gdt->entries[GDT_UDATA]  = x86CreateGdtEntry(0, 0xFFFFFFFF, 0xF2, 0xC);
	gdt->entries[GDT_TSS]    = x86CreateGdtEntry(0, 0, 0, 0);			// filled in by x86AddTssToGdt

	/* The CPU's own struct cpu_data (see percpu.h), as a ring 0 data segment of exactly its size: byte granular,
	 * 32-bit. */
	gdt->entries[GDT_PERCPU] = x86CreateGdtEntry((size_t) cpu, sizeof(struct cpu_data) - 1, 0x92, 0x4);

	gdt->ptr.size = sizeof(gdt->entries) - 1;
	gdt->ptr.location = (size_t) &gdt->entries;
}

/*
 * The first CPU runs the start of the kernel (which spinlocks, and so KeGetCpu(), are used by) before the heap exists,
 * so before x86InitGdt() could have made it a GDT. This gives it one that is in static memory, with the per-CPU
 * segment, and is called as the first thing that the kernel proper does. It uses nothing but its own variables.
 *
 * x86InitGdt() replaces it with the normal one. (The TSS entry is empty here, as nothing loads a TSS until then.)
 */
static struct gdt x86EarlyGdt;

no_ssp void x86EarlyCpuInit(void) {
	x86FillGdt(&x86EarlyGdt, &ke_cpu_table[0]);
	x86LoadGdt((size_t) &x86EarlyGdt.ptr);
}

pageable void x86InitGdt(struct cpu_data* cpu) {
	platform_cpu_data_t* cpu_data = cpu->platform_specific;

	cpu_data->gdt = KeAllocPermanentHeap(sizeof(struct gdt));
	if (cpu_data->gdt == NULL) {
		KePanic(PANIC_OUT_OF_MEMORY);
	}
	x86FillGdt(cpu_data->gdt, cpu);

	/* On the first CPU, this is what replaces the early GDT. On another, it is the first one, and so it must be
	 * called on that CPU. */
	x86LoadGdt((size_t) &cpu_data->gdt->ptr);
}

pageable uint16_t x86AddTssToGdt(struct tss* tss) {
	struct gdt* gdt = x86GetGdt();
	gdt->entries[GDT_TSS] = x86CreateGdtEntry((size_t) tss, sizeof(struct tss) - 1, 0x89, 0x0);
	return GDT_TSS * 0x8;
}
