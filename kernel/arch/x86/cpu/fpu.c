/*
 * x86 floating point and SIMD state: finding out what the CPU has, turning it on, and the Arch...() functions that
 * the scheduler uses to save, restore and trap use of it (see <arch.h>, and task/fpu.c for the part that is not
 * x86 specific).
 *
 * Everything (x87, MMX, SSE and AVX) is one lump of state to the rest of the kernel. How big it is, and what saves
 * it, depends on what the CPU can do, and is chosen once at boot:
 *
 *      FNSAVE      x87 and MMX only.           108 bytes   (any CPU with an FPU)
 *      FXSAVE      adds SSE.                   512 bytes   (CPUID FXSR)
 *      XSAVE       adds AVX (and anything else in XCR0).  Size from CPUID, it grows with what is enabled
 *
 * We only turn on what we know how to save, so XCR0 only ever has x87, SSE and AVX in it, even on a CPU that has
 * more. The CPUs of a system are assumed to be the same as each other.
 */

#include <common.h>
#include <cpu.h>
#include <arch.h>
#include <log.h>
#include <string.h>
#include <machine/x86.h>

#define CR0_MP                  (1u << 1)
#define CR0_EM                  (1u << 2)
#define CR0_TS                  (1u << 3)
#define CR0_NE                  (1u << 5)

#define CR4_OSFXSR              (1u << 9)
#define CR4_OSXMMEXCPT          (1u << 10)
#define CR4_OSXSAVE             (1u << 18)

#define CPUID1_EDX_MMX          (1u << 23)
#define CPUID1_EDX_FXSR         (1u << 24)
#define CPUID1_EDX_SSE          (1u << 25)
#define CPUID1_ECX_XSAVE        (1u << 26)
#define CPUID1_ECX_AVX          (1u << 28)

#define XCR0_X87_SSE_AVX        7u

/* What the power on state of the control word and MXCSR are (the same as FNINIT and a reset). */
#define FPU_DEFAULT_FCW         0x037F
#define FPU_DEFAULT_MXCSR       0x1F80

/* FXSAVE and XSAVE areas need 16 and 64 byte alignment. The heap gives less, so it is done here. */
#define FPU_AREA_ALIGN          64

#define FNSAVE_SIZE             108
#define FXSAVE_SIZE             512

enum fpu_mode {
    FPU_MODE_NONE,
    FPU_MODE_FNSAVE,
    FPU_MODE_FXSAVE,
    FPU_MODE_XSAVE,
};

static enum fpu_mode fpu_mode = FPU_MODE_NONE;
static size_t fpu_state_bytes = 0;      /* of the area, without the slack for alignment */

/*
 * Finds the x87 FPU, and sets CR0 for it. With one, MP and NE are set (an error is a #MF, rather than an IRQ) and
 * EM is clear. Without one EM is set, so every instruction that would have gone to it faults. TS (use of it faults
 * until a thread has its state loaded) is set last, by x86EnableSimd().
 */
pageable void x86EnableX87(platform_cpu_data_t* pd) {
    size_t cr0 = x86GetCr0();

    /* The probe is useless with these set, as the instructions would fault. */
    cr0 &= ~(size_t) (CR0_EM | CR0_TS);
    x86SetCr0(cr0);

    if (!x86ProbeX87()) {
        x86SetCr0(cr0 | CR0_EM);
        KeLogPrintf("CPU FEATURE: no x87 FPU\n");
        return;
    }

    pd->has_X87 = true;
    x86SetCr0(cr0 | CR0_MP | CR0_NE);
    x86InitX87();
}

/*
 * Turns on whatever of MMX, SSE and AVX there is, and chooses how the state is saved. Needs x86EnableX87() to
 * have run, and CR4 (if there is one) to have its other bits set, as this writes CR4 as well.
 */
pageable void x86EnableSimd(platform_cpu_data_t* pd, bool has_cr4, uint32_t max_leaf, uint32_t c1, uint32_t d1) {
    if (!pd->has_X87) {
        return;
    }

    if (d1 & CPUID1_EDX_MMX) {
        pd->has_MMX = true;
        x86InitMmx();
    }

    size_t cr4 = has_cr4 ? x86GetCr4() : 0;

    /* FXSR turns on the 512 byte format. It is also what lets SSE state be saved at all. */
    if (has_cr4 && (d1 & CPUID1_EDX_FXSR)) {
        pd->has_FXSR = true;
        cr4 |= CR4_OSFXSR;
        if (d1 & CPUID1_EDX_SSE) {
            pd->has_SSE = true;
            cr4 |= CR4_OSXMMEXCPT;
        }
        x86SetCr4(cr4);
        if (pd->has_SSE) {
            x86InitSse();
        }
    }

    size_t xsave_bytes = 0;
    if (pd->has_SSE && (c1 & CPUID1_ECX_XSAVE) && (c1 & CPUID1_ECX_AVX) && max_leaf >= 0xD) {
        uint32_t a, b, c, d;
        x86Cpuid(0xD, &a, &b, &c, &d);          /* a = what XCR0 can hold */
        if ((a & XCR0_X87_SSE_AVX) == XCR0_X87_SSE_AVX) {
            cr4 |= CR4_OSXSAVE;
            x86SetCr4(cr4);
            x86InitAvx();

            if ((x86GetXcr0() & XCR0_X87_SSE_AVX) == XCR0_X87_SSE_AVX) {
                /* This is how much it needs for what is in XCR0 now, so it has to be asked after setting it. */
                x86Cpuid(0xD, &a, &b, &c, &d);
                xsave_bytes = b;
                pd->has_XSAVE = true;
                pd->has_AVX = true;
            }
        }
    }

    /* The first CPU decides. */
    if (fpu_mode == FPU_MODE_NONE) {
        if (pd->has_XSAVE && xsave_bytes >= FXSAVE_SIZE) {
            fpu_mode = FPU_MODE_XSAVE;
            fpu_state_bytes = xsave_bytes;
        } else if (pd->has_FXSR) {
            fpu_mode = FPU_MODE_FXSAVE;
            fpu_state_bytes = FXSAVE_SIZE;
        } else {
            fpu_mode = FPU_MODE_FNSAVE;
            fpu_state_bytes = FNSAVE_SIZE;
        }

        KeLogPrintf("CPU FEATURE: FPU state saved with %s, %d bytes\n",
            fpu_mode == FPU_MODE_XSAVE ? "XSAVE" : (fpu_mode == FPU_MODE_FXSAVE ? "FXSAVE" : "FNSAVE"),
            (int) fpu_state_bytes);
    }

    /* Nothing has been given its own state yet, so the first use by anything has to fault. */
    x86SetCr0(x86GetCr0() | CR0_TS);
}

static void* x86AlignFpuArea(void* raw) {
    return (void*) (((size_t) raw + (FPU_AREA_ALIGN - 1)) & ~(size_t) (FPU_AREA_ALIGN - 1));
}

bool ArchFpuSupported(void) {
    return fpu_mode != FPU_MODE_NONE;
}

size_t ArchFpuStateSize(void) {
    return fpu_state_bytes + FPU_AREA_ALIGN;
}

void ArchFpuInitState(void* state) {
    uint8_t* area = x86AlignFpuArea(state);
    memset(area, 0, fpu_state_bytes);

    switch (fpu_mode) {
    case FPU_MODE_FNSAVE: {
        /* Control word, status word (zero), tag word: every register empty. The rest is the registers (zero). */
        uint32_t control = FPU_DEFAULT_FCW;
        uint32_t tags = 0xFFFF;
        memcpy(area + 0, &control, sizeof(control));
        memcpy(area + 8, &tags, sizeof(tags));
        break;
    }
    case FPU_MODE_FXSAVE:
    case FPU_MODE_XSAVE: {
        /*
         * An empty tag byte is zero here (it is the short form), so only the control word and MXCSR need setting.
         * For XSAVE the header after the first 512 bytes has the bit of what is not in its initial state: zero,
         * so everything else is initialised by loading it.
         */
        uint16_t fcw = FPU_DEFAULT_FCW;
        uint32_t mxcsr = FPU_DEFAULT_MXCSR;
        memcpy(area + 0, &fcw, sizeof(fcw));
        memcpy(area + 24, &mxcsr, sizeof(mxcsr));
        break;
    }
    case FPU_MODE_NONE:
        break;
    }
}

void ArchFpuSave(void* state) {
    void* area = x86AlignFpuArea(state);
    switch (fpu_mode) {
    case FPU_MODE_FNSAVE:   x86FnSave(area); break;
    case FPU_MODE_FXSAVE:   x86FxSave(area); break;
    case FPU_MODE_XSAVE:    x86XSave(area, XCR0_X87_SSE_AVX, 0); break;
    case FPU_MODE_NONE:     break;
    }
}

void ArchFpuLoad(void* state) {
    void* area = x86AlignFpuArea(state);
    switch (fpu_mode) {
    case FPU_MODE_FNSAVE:   x86FrStor(area); break;
    case FPU_MODE_FXSAVE:   x86FxRstor(area); break;
    case FPU_MODE_XSAVE:    x86XRstor(area, XCR0_X87_SSE_AVX, 0); break;
    case FPU_MODE_NONE:     break;
    }
}

void ArchFpuTrapOnUse(bool trap) {
    if (fpu_mode == FPU_MODE_NONE) {
        return;
    }
    size_t cr0 = x86GetCr0();
    x86SetCr0(trap ? (cr0 | CR0_TS) : (cr0 & ~(size_t) CR0_TS));
}
