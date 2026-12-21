#include <common.h>
#include <cpu.h>
#include <machine/x86.h>
#include <log.h>

#define X86_EFLAGS_ID       0x00200000      /* can be changed iff CPUID exists */
#define X86_CPUID_TSC       (1u << 4)       /* CPUID.1:EDX */
#define X86_CPUID_RDRAND    (1u << 30)

/* CPUID.1:EDX features that only exist with CR4, so CR4 exists if any is set (it is missing on early 486s). */
#define X86_CPUID_CR4_FEATS ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 6) | (1u << 7))

/*
 * CPUID has a different register to save with position independent code (EBX),
 * so it goes through this rather than being asked for directly.
 */
pageable void x86Cpuid(uint32_t leaf, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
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

/* CPUID.(EAX=7,ECX=0) */
#define CPUID_CET_IBT       (1u << 20)      /* EDX (indirect branch tracking, which is CET's ENDBR) */
#define CPUID_SMEP          (1u << 7)       /* EBX */
#define CPUID_SMAP          (1u << 20)      /* EBX */
#define CPUID_UMIP          (1u << 2)       /* ECX */
#define CPUID_IBPB_INTEL    (1u << 26)      /* EDX (IBRS/IBPB) */
/* CPUID.(EAX=0x80000008) */
#define CPUID_IBPB_AMD      (1u << 12)      /* EBX */

/* Whether the CPU can do indirect branch tracking (it has to be turned on, see indirect.c). */
pageable bool x86HasIbt(void) {
    if (!x86HasCpuid()) {
        return false;
    }
    uint32_t max_leaf, a, b, c, d;
    x86Cpuid(0, &max_leaf, &b, &c, &d);
    if (max_leaf < 7) {
        return false;
    }
    x86Cpuid(7, &a, &b, &c, &d);
    return (d & CPUID_CET_IBT) != 0;
}

#define CPU_CR4_TSD_BIT                  (1 << 2)
#define CPU_CR4_UMIP_BIT                 (1 << 11)
#define CPU_CR4_SMEP_BIT                 (1 << 20)
#define CPU_CR4_SMAP_BIT                 (1 << 21)

#define CPU_CR0_WRITE_PROTECT_BIT        (1 << 16)


/*
 * Must run on the CPU being set up (CR0 and CR4 are per CPU). The data to fill in is passed rather than found with
 * KeGetCpu(), as that is not known to work yet when this is called.
 */
pageable void x86EnableFeatures(platform_cpu_data_t* pd) {
    size_t cr0 = x86GetCr0();
    /* Prevent kernel from writing to read-only pages. */
    cr0 |= CPU_CR0_WRITE_PROTECT_BIT;
    x86SetCr0(cr0);

    /* Before anything that returns early for lack of CPUID, as this is how a CPU with no CPUID gets its FPU. */
    x86EnableX87(pd);

    /* The FPU part of this still has to finish if there is nothing else (it sets the trap on use of it). */
    if (!x86HasCpuid()) {
        x86EnableSimd(pd, false, 0, 0, 0);
        return;
    }
    pd->has_CPUID = true;

    uint32_t max_leaf, a, b, c, d;
    x86Cpuid(0, &max_leaf, &b, &c, &d);
    if (max_leaf < 1) {
        x86EnableSimd(pd, false, 0, 0, 0);
        return;
    }

    x86Cpuid(1, &a, &b, &c, &d);
    uint32_t c1 = c, d1 = d;        /* kept for later, as the same variables are used for other leaves */
    pd->has_TSC = (d & X86_CPUID_TSC) != 0;
    pd->has_RDRAND = (c & X86_CPUID_RDRAND) != 0;

    /* Some late 486s have CPUID but no CR4, and reading it there is an invalid opcode. */
    bool has_cr4 = (d & X86_CPUID_CR4_FEATS) != 0;

    /* Leaf 7 only exists if the CPU says so. Without it these are all zero, rather than left over from leaf 1. */
    uint32_t b7 = 0, c7 = 0, d7 = 0;
    if (max_leaf >= 7) {
        x86Cpuid(7, &a, &b7, &c7, &d7);
    } else {
        b7 = 0;
        c7 = 0;
        d7 = 0;
    }

    size_t cr4 = has_cr4 ? x86GetCr4() : 0;

    if (has_cr4 && pd->has_TSC) {
        /* Prevent user mode from running RDTSC */
        cr4 |= CPU_CR4_TSD_BIT;
        KeLogPrintf("CPU FEATURE: disabling user RDTSC\n");
    }

    /*
     * Prevents the kernel from executing code in ring-3 accessible pages, so a corrupted pointer or return address
     * can't be turned into running something the user wrote.
     *
     * This needs the kernel to run the "userexec" code (the .kuser sections) through its own, supervisor-only,
     * mapping, and never through a user-accessible one. A page is only a user page to the CPU if the user bit is
     * set at every level of the page tables, so that means the user address spaces get their own user-accessible
     * mappings of those frames, and the kernel's stay supervisor-only.
     */
    if (has_cr4 && (b7 & CPUID_SMEP)) {
        cr4 |= CPU_CR4_SMEP_BIT;
        KeLogPrintf("CPU FEATURE: enabling SMEP\n");
    }

    /* Prevents kernel from accessing ring-3 accessible pages, unless the AC flag is set. */
    if (has_cr4 && (b7 & CPUID_SMAP)) {
        /* TODO: ensure kernel works with this */
        pd->has_SMAP_on = true;
        cr4 |= CPU_CR4_SMAP_BIT;
        KeLogPrintf("CPU FEATURE: enabling SMAP\n");
    }

    /* Prevent usermode from using SGDT/SIDT/SLDT/SMSW/STR */
    if (has_cr4 && (c7 & CPUID_UMIP)) {
        cr4 |= CPU_CR4_UMIP_BIT;
        KeLogPrintf("CPU FEATURE: enabling UMIP\n");
    }

    if (d7 & CPUID_IBPB_INTEL) {
        pd->has_MSR_IA32_PRED_CMD_bit0 = true;
    }

    /* The extended leaves have their own maximum. */
    uint32_t max_ext;
    x86Cpuid(0x80000000, &max_ext, &b, &c, &d);
    if (max_ext >= 0x80000008) {
        x86Cpuid(0x80000008, &a, &b, &c, &d);
        if (b & CPUID_IBPB_AMD) {
            pd->has_MSR_IA32_PRED_CMD_bit0 = true;
        }
    }

    if (has_cr4) {
        x86SetCr4(cr4);
    }

    /* After CR4 is final, as this adds to it (and needs the bits it adds to have taken effect). */
    x86EnableSimd(pd, has_cr4, max_leaf, c1, d1);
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

int ArchTryGetHardwareRNG(uint64_t* out) {
    if (!KeGetCpu()->platform_specific->has_RDRAND) {
        return 0;
    }

    extern uint64_t x86GetRDRAND(void);
    uint64_t v = x86GetRDRAND();
    uint32_t success = v >> 32;
    uint32_t rand = (uint32_t) v;

    if (!success) {
        return 0;
    }
    KeLogPrintf("CPU FEATURE: got a RAND\n");
    *out = rand;
    return 32;
}
