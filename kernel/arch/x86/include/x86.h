#pragma once

#include <stddef.h>
#include <stdint.h>
#include <machine/config.h>

/*
 * x86-internal declarations. Functions called x86...() belong to the x86
 * architecture only, and must not be called from outside arch/x86.
 *
 * The generic architecture interface that the rest of the kernel uses (all of
 * the Arch...() functions) is declared in <arch.h>.
 */

#define X86_ISA_DMA_LIMIT   0x1000000
size_t x86AllocISADMAPhys(size_t pages);

struct tss;

void x86EnableFeatures(platform_cpu_data_t* pd);

struct cpu_data;

/* Run first, before KeInitKernel(): gives the first CPU a GDT with the per-CPU segment in it (percpu.h), and loads FS. */
void x86EarlyCpuInit(void);

/* Makes and loads the GDT for `cpu`, which must be the CPU that this is running on. */
void x86InitGdt(struct cpu_data* cpu);
void x86InitIdt(void);
void x86InitPic(void);
void x86InitPit(int hertz);

/* The 8254 PIT's input clock, in Hz (14.31818MHz / 12). */
#define X86_PIT_FREQUENCY 1193182

/*
 * Number of PIT clocks since x86InitPit(), counting up, or 0 if it has not been
 * called yet. The PIT is the only thing every PC has, so this is the reference
 * that the CPU speed gets measured against.
 *
 * It copes with interrupts being off for up to one period of the PIT interrupt
 * (40ms), but not longer. Never goes backwards.
 */
uint64_t x86GetPitCounter(void);
void x86InitTss(void);
uint16_t x86AddTssToGdt(struct tss* tss);
void FloppyInit(void);

void x86InitCmos(void);
uint8_t x86ReadCmos(uint8_t reg);
void x86WriteCmos(uint8_t reg, uint8_t data);

void Ps2Init(void);

void x86SendPicEoi(int num);
bool x86IsIrqPending(int irq);

/*
 * CPU identification (cpu/cpuid.c).
 *
 * We decide what to use from what the CPU can do, not from what it is called:
 * there are 486s that have CPUID, Cyrix chips with a cycle counter but CPUID
 * turned off, and so on. x86GetCpuFamily() is for display.
 */
bool x86HasCpuid(void);
bool x86HasTsc(void);
bool x86HasIbt(void);
int x86GetCpuFamily(void);      /* 4 = 486, 5 = Pentium, 6 = Pentium Pro and later... */

/*
 * Whether paging is PAE (64 bit entries, and so no-execute pages), which asm/entry.s decides at boot, on whether
 * the CPU has both PAE and NX. Everything else in the kernel is the same either way. Another CPU that is started
 * later has to be put in the same mode before it turns paging on: CR4.PAE and EFER.NXE, and then the same CR3.
 */
bool x86PaeEnabled(void);

/* Works out the speed of the CPU and which counter ArchGetPerformanceCounter() uses. */
void x86InitPerformanceCounter(void);

struct Elf32_Ehdr;
bool x86IsElfValid(struct Elf32_Ehdr* header);

#define PIC_IRQ_BASE 32

struct x86_regs
{
	/*
	* The registers that are pushed to us in x86/asm/interrupt.s
	* 
	* SS is the first thing pushed, and thus the last to be popped
	* GS is the last thing pushed, and thus the first to be popped
	*/
	size_t gs, fs, es, ds;
	size_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
	size_t int_no, err_code;
	size_t eip, cs, eflags, useresp, ss;
};

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %b0, %w1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %w1, %b0" : "=a"(ret) : "Nd"(port) : "memory");
    return ret;
}

static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile ("outw %w0, %w1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint16_t inw(uint16_t port) {
    uint16_t ret;
    __asm__ volatile ("inw %w1, %w0" : "=a"(ret) : "Nd"(port) : "memory");
    return ret;
}

static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile ("outl %d0, %w1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint32_t inl(uint16_t port) {
    uint32_t ret;
    __asm__ volatile ("inl %w1, %d0" : "=a"(ret) : "Nd"(port) : "memory");
    return ret;
}

static inline void x86IoDelay(void) {
	__asm__ volatile ("outb %al, $0x80");
}

/* Pentium and later (x86HasTsc()). Not serialised, so it can be reordered a
 * little with respect to nearby instructions. */
static inline uint64_t x86ReadTsc(void) {
    uint64_t value;
    __asm__ volatile ("rdtsc" : "=A"(value));
    return value;
}

/*
 * Burns time: runs `trips` times round a two instruction loop. On a 486 that is
 * 4 clocks a trip (dec = 1, taken jnz = 3), and the alignment keeps it from
 * straddling a prefetch line, which would cost extra. `trips` must not be 0.
 */
#define X86_DELAY_LOOP_CLOCKS_PER_TRIP 4
static inline void x86DelayLoop(uint32_t trips) {
    __asm__ volatile (
        ".p2align 4\n"
        "1:\n\t"
        "decl %0\n\t"
        "jnz 1b"
        : "+r"(trips) : : "cc");
}


static inline size_t x86GetCr0(void) {
    size_t val;
    __asm__ __volatile__("mov %%cr0, %0" : "=r" (val) :: );
    return val;
}

static inline void x86SetCr0(size_t val) {
    asm volatile("mov %0, %%cr0" : : "r"(val) : "memory");
}

static inline size_t x86GetCr2(void) {
    size_t val;
    __asm__ __volatile__("mov %%cr2, %0" : "=r" (val) :: );
    return val;
}

static inline size_t x86GetCr3(void) {
    size_t val;
    __asm__ __volatile__("mov %%cr3, %0" : "=r" (val) :: );
    return val;
}

static inline void x86SetCr3(size_t val) {
    asm volatile("mov %0, %%cr3" : : "r"(val) : "memory");
}

static inline size_t x86GetCr4(void) {
    size_t val;
    __asm__ __volatile__("mov %%cr4, %0" : "=r" (val) :: );
    return val;
}

static inline void x86SetCr4(size_t val) {
    asm volatile("mov %0, %%cr4" : : "r"(val) : "memory");
}

static inline void x86WriteMSR(uint32_t msr_id, uint64_t msr_value) {
    asm volatile ( "wrmsr" : : "c" (msr_id), "A" (msr_value) );
}

static inline uint64_t x86ReadMSR(uint32_t msr_id) {
    uint64_t msr_value;
    asm volatile ( "rdmsr" : "=A" (msr_value) : "c" (msr_id) );
    return msr_value;
}

void x86InitIndirectBranchTracking(void);

/*
 * Floating point and SIMD (cpu/fpu.c, and the assembly in asm/fpu.s, sse.s and avx.s). The Arch...() functions
 * that the rest of the kernel uses for it are in <arch.h>.
 *
 * x86EnableX87() has to run before anything that can fail for lack of CPUID, as it is how a 486 with no CPUID, and
 * perhaps no FPU, is dealt with. x86EnableSimd() runs after CR4 has otherwise been set up, as it changes CR4 itself
 * (and the instructions it then runs need that to have happened).
 */
void x86EnableX87(platform_cpu_data_t* pd);
void x86EnableSimd(platform_cpu_data_t* pd, bool has_cr4, uint32_t max_cpuid_leaf, uint32_t cpuid1_ecx, uint32_t cpuid1_edx);
void x86Cpuid(uint32_t leaf, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d);

bool x86ProbeX87(void);
void x86InitX87(void);
void x86InitMmx(void);
void x86FnSave(void* area);
void x86FrStor(void* area);

void x86InitSse(void);
void x86FxSave(void* area);
void x86FxRstor(void* area);

void x86InitAvx(void);
uint64_t x86GetXcr0(void);
void x86XSave(void* area, uint32_t mask_low, uint32_t mask_high);
void x86XRstor(void* area, uint32_t mask_low, uint32_t mask_high);

uint64_t x86GetPageFaultProgressHash(struct x86_regs* r, size_t cr2);

bool x86CheckAcpiExists();
