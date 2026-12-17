#include <common.h>
#include <machine/x86.h>

#define X86_EFLAGS_ID       0x00200000      /* can be changed iff CPUID exists */
#define X86_CPUID_TSC       (1u << 4)       /* CPUID.1:EDX */

/*
 * CPUID has a different register to save with position independent code (EBX),
 * so it goes through this rather than being asked for directly.
 */
static pageable void x86Cpuid(uint32_t leaf, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    uint32_t ra, rb, rc, rd;
    __asm__ volatile (
        "xchgl %%ebx, %1\n\t"
        "cpuid\n\t"
        "xchgl %%ebx, %1"
        : "=a"(ra), "=&r"(rb), "=c"(rc), "=d"(rd)
        : "0"(leaf), "2"(0)
        : "memory");
    *a = ra; *b = rb; *c = rc; *d = rd;
}

/*
 * The CPUID instruction came partway through the 486's life, so older ones
 * don't have it. The way to tell is the ID flag in EFLAGS: it can be changed on
 * CPUs that have CPUID, and not on those that don't.
 */
pageable bool x86HasCpuid(void) {
    uint32_t before, after;
    __asm__ volatile (
        "pushfl\n\t"                    /* to put back at the end */
        "pushfl\n\t"
        "popl %0\n\t"
        "movl %0, %1\n\t"
        "xorl %2, %1\n\t"
        "pushl %1\n\t"
        "popfl\n\t"
        "pushfl\n\t"
        "popl %1\n\t"
        "popfl"
        : "=&r"(before), "=&r"(after)
        : "i"(X86_EFLAGS_ID)
        : "cc", "memory");
    return ((before ^ after) & X86_EFLAGS_ID) != 0;
}

bool x86HasTsc(void) {
    return KeGetCpu()->platform_specific->has_TSC;
}

/*
 * Without CPUID it is taken to be a 486. It can't be a 386, as the entry code
 * stops those, and every Pentium has CPUID.
 */
pageable int x86GetCpuFamily(void) {
    if (!x86HasCpuid()) {
        return 4;
    }
    uint32_t max_leaf, b, c, d;
    x86Cpuid(0, &max_leaf, &b, &c, &d);
    if (max_leaf < 1) {
        return 4;
    }
    uint32_t a;
    x86Cpuid(1, &a, &b, &c, &d);
    int family = (a >> 8) & 0xF;
    if (family == 0xF) {
        family += (a >> 20) & 0xFF;
    }
    return family;
}

#define CPUID_UMIP (1 << 2)
#define CPUID_SMEP (1 << 7)
#define CPUID_SMAP (1 << 20)
#define CPUID_IBPB_INTEL (1 << 26)
#define CPUID_IBPB_AMD   (1 << 12)

#define CPU_CR4_TSD_BIT                  (1 << 2)
#define CPU_CR4_UMIP_BIT                 (1 << 11)
#define CPU_CR4_SMEP_BIT                 (1 << 20)
#define CPU_CR4_SMAP_BIT                 (1 << 21)

#define CPU_CR0_WRITE_PROTECT_BIT        (1 << 16)

static size_t x86GetCr0(void) {
    size_t val;
    __asm__ __volatile__("mov %%cr0, %0" : "=r" (val) :: );
    return val;
}

static void x86SetCr0(size_t val) {
    asm volatile("mov %0, %%cr0" : : "r"(val) : "memory");
}

static size_t x86GetCr4(void) {
    size_t val;
    __asm__ __volatile__("mov %%cr4, %0" : "=r" (val) :: );
    return val;
}

static void x86SetCr4(size_t val) {
    asm volatile("mov %0, %%cr4" : : "r"(val) : "memory");
}

void x86WriteMSR(uint32_t msr_id, uint64_t msr_value) {
    asm volatile ( "wrmsr" : : "c" (msr_id), "A" (msr_value) );
}

uint64_t x86ReadMSR(uint32_t msr_id) {
    uint64_t msr_value;
    asm volatile ( "rdmsr" : "=A" (msr_value) : "c" (msr_id) );
    return msr_value;
}

/* TODO: per-cpu */
static bool has_IA32_PRED_CMD_bit0 = false;
static bool has_SMAP_on = false;

pageable void x86EnableFeatures(void) {
    size_t cr0 = x86GetCr0();
    /* Prevent kernel from writing to read-only pages. */
    cr0 |= CPU_CR0_WRITE_PROTECT_BIT;
    x86SetCr0(cr0);
    
    if (!x86HasCpuid()) {
        return;
    }

    KeGetCpu()->platform_specific->has_CPUID = true;

    uint32_t max_leaf, b, c, d;
    x86Cpuid(0, &max_leaf, &b, &c, &d);
    if (max_leaf < 1) {
        return;
    }
    
    uint32_t a;
    x86Cpuid(1, &a, &b, &c, &d);
    bool has_tsc = (d & X86_CPUID_TSC) != 0;
    KeGetCpu()->platform_specific->has_TSC = true;
    
    uint32_t max_leaf, b, c, d;
    x86Cpuid(7, &max_leaf, &b, &c, &d);
    
    size_t cr4 = x86GetCr4();

    /* Prevent user mode from running RDTSC */
    cr4 |= CPU_CR4_TSD_BIT;

    /* Prevents kernel from executing ring 0 code in ring-3 accessible pages. */
    // "userexec" code that the kernel uses will break here.
    /*if (b & CPUID_SMEP) {
        cr4 |= CPU_CR4_SMEP_BIT;
    }*/

    /* Prevents kernel from accessing ring-3 accessible pages, unless the AC flag is set. */
    if (b & CPUID_SMAP) {
        /* TODO: ensure kernel works with this */
        KeGetCpu()->platform_specific->has_SMAP_on = true;
        cr4 |= CPU_CR4_SMAP_BIT;
    }

    /* Prevent usermode from using SGDT/SIDT/SLDT/SMSW/STR */
    if (c & CPUID_UMIP) {
        cr4 |= CPU_CR4_UMIP_BIT;
    }

    if (d & CPUID_IBPB_INTEL) {
        KeGetCpu()->platform_specific->has_MSR_IA32_PRED_CMD_bit0 = true;
    }
    
    x86Cpuid(0x80000008, &max_leaf, &b, &c, &d);
    if (b & CPUID_IBPB_AMD) {
        KeGetCpu()->platform_specific->has_MSR_IA32_PRED_CMD_bit0 = true;
    }
    
    x86SetCr4(cr4);
}

#define MSR_IA32_PRED_CMD    0x49

void ArchFlushBranchPredictor(void) {
    if (KeGetCpu()->platform_specific->has_MSR_IA32_PRED_CMD_bit0) {
        /* Clear IBPB */
        x86WriteMSR(MSR_IA32_PRED_CMD, 1);
    }
}

void ArchPermitKernelAccessUsermode(void) {
    if (KeGetCpu()->platform_specific->has_SMAP_on) {
        __asm__ volatile ("stac" ::: "cc");
    }
}

void ArchRevokeKernelAccessUsermode(void) {
    if (KeGetCpu()->platform_specific->has_SMAP_on) {
        __asm__ volatile ("clac" ::: "cc");
    }
}
