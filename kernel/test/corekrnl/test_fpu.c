/*
 * Tests for switching floating point and SIMD state between threads (task/fpu.c).
 *
 * Several kernel threads (each allowed to use the registers, which is normally an error in the kernel) run at the
 * same time, each with a different kind of state in the registers, and a pattern of its own. They keep it there
 * while running a loop that the timer will preempt (and which sleeps now and again as well, to switch in the
 * other way), then look to see if it's all still there. If any of the switching is wrong, another thread's
 * pattern turns up. A thread that never touches the registers is run alongside, and must never be given a state.
 *
 * What gets tested depends on what the CPU has, so that the save formats of all of them can be tried by running
 * on different CPUs. The test is x86 only (it is written in x86 assembly, and reads the x86 feature flags).
 *
 * The inline assembly has no clobbers for the registers, because the compiler isn't using them anywhere in the
 * kernel: that's what it takes for the state to still be there afterwards.
 */

#include <_test.h>
#include <common.h>
#include <thread.h>
#include <scheduler.h>
#include <vmm.h>
#include <timer.h>
#include <arch.h>
#include <cpu.h>
#include <string.h>

#define ROUNDS              4
#define ROUND_NS            40000000ull         /* long enough to be preempted by the timer a few times */
#define MAX_WAIT_MS         60000

enum kind {
    KIND_NONE,
    KIND_X87,
    KIND_MMX,
    KIND_SSE,
    KIND_AVX,
    KIND_COUNT
};

struct fpu_worker {
    enum kind kind;
    int seed;
    volatile int finished;
    volatile int failures;
    volatile bool used_state;       /* whether it had a state of its own by the end */
};

/* A pattern that is different for every register, every seed and every round. */
static void FillPattern(uint8_t* out, size_t bytes, int seed, int round) {
    uint32_t x = 0x9E3779B9u * (uint32_t) (seed + 1) + 0x85EBCA6Bu * (uint32_t) (round + 1);
    for (size_t i = 0; i < bytes; ++i) {
        x = x * 1664525u + 1013904223u;
        out[i] = (uint8_t) (x >> 24);
    }
}

/* Runs until time is up, giving up the CPU every so often and otherwise leaving the timer to take it. */
static void Busy(uint64_t ns) {
    uint64_t end = KeGetTimeSinceBoot() + ns;
    int spins = 0;
    while (KeGetTimeSinceBoot() < end) {
        if (++spins % 4096 == 0) {
            KeSleepMilli(1);
        }
    }
}

/*
 * Each of these has the same shape: check that the registers started out as a thread should get them (a reset
 * state, with nothing of anyone else's in them), then load the pattern, wait, and take it back out.
 * 'start' has to be the first use of the registers by the thread.
 */

/* ---- x87: eight 64 bit integers (which fit exactly in the 64 bit mantissa) on the register stack -------- */

static bool X87Start(void) {
    uint16_t cw = 0, sw = 0;
    __asm__ volatile ("fnstcw %0" : "=m"(cw));
    __asm__ volatile ("fnstsw %0" : "=m"(sw));
    /* The control word of a reset FPU, and the top of the stack is register 0 (there is nothing on it). */
    return cw == 0x037F && (sw & 0x3800) == 0;
}

static void X87Load(const uint8_t* in) {
    __asm__ volatile (
        "fildll 56(%0)\n\t" "fildll 48(%0)\n\t" "fildll 40(%0)\n\t" "fildll 32(%0)\n\t"
        "fildll 24(%0)\n\t" "fildll 16(%0)\n\t" "fildll 8(%0)\n\t"  "fildll 0(%0)"
        : : "r"(in) : "memory");
}

static void X87Store(uint8_t* out) {
    __asm__ volatile (
        "fistpll 0(%0)\n\t" "fistpll 8(%0)\n\t" "fistpll 16(%0)\n\t" "fistpll 24(%0)\n\t"
        "fistpll 32(%0)\n\t" "fistpll 40(%0)\n\t" "fistpll 48(%0)\n\t" "fistpll 56(%0)"
        : : "r"(out) : "memory");
}

/* ---- MMX: mm0 to mm7 ----------------------------------------------------------------------------------- */

static void MmxLoad(const uint8_t* in) {
    __asm__ volatile (
        "movq 0(%0), %%mm0\n\t"  "movq 8(%0), %%mm1\n\t"  "movq 16(%0), %%mm2\n\t" "movq 24(%0), %%mm3\n\t"
        "movq 32(%0), %%mm4\n\t" "movq 40(%0), %%mm5\n\t" "movq 48(%0), %%mm6\n\t" "movq 56(%0), %%mm7"
        : : "r"(in) : "memory");
}

static void MmxStore(uint8_t* out) {
    __asm__ volatile (
        "movq %%mm0, 0(%0)\n\t"  "movq %%mm1, 8(%0)\n\t"  "movq %%mm2, 16(%0)\n\t" "movq %%mm3, 24(%0)\n\t"
        "movq %%mm4, 32(%0)\n\t" "movq %%mm5, 40(%0)\n\t" "movq %%mm6, 48(%0)\n\t" "movq %%mm7, 56(%0)\n\t"
        "emms"
        : : "r"(out) : "memory");
}

/* ---- SSE: xmm0 to xmm7, and MXCSR ---------------------------------------------------------------------- */

static void SseStore(uint8_t* out) {
    __asm__ volatile (
        "movups %%xmm0, 0(%0)\n\t"   "movups %%xmm1, 16(%0)\n\t"  "movups %%xmm2, 32(%0)\n\t"  "movups %%xmm3, 48(%0)\n\t"
        "movups %%xmm4, 64(%0)\n\t"  "movups %%xmm5, 80(%0)\n\t"  "movups %%xmm6, 96(%0)\n\t"  "movups %%xmm7, 112(%0)"
        : : "r"(out) : "memory");
}

static void SseLoad(const uint8_t* in) {
    __asm__ volatile (
        "movups 0(%0), %%xmm0\n\t"   "movups 16(%0), %%xmm1\n\t"  "movups 32(%0), %%xmm2\n\t"  "movups 48(%0), %%xmm3\n\t"
        "movups 64(%0), %%xmm4\n\t"  "movups 80(%0), %%xmm5\n\t"  "movups 96(%0), %%xmm6\n\t"  "movups 112(%0), %%xmm7"
        : : "r"(in) : "memory");
}

static bool SseStart(void) {
    uint32_t mxcsr = 0;
    uint8_t regs[128];
    memset(regs, 0xAA, sizeof(regs));
    __asm__ volatile ("stmxcsr %0" : "=m"(mxcsr));
    SseStore(regs);
    for (size_t i = 0; i < sizeof(regs); ++i) {
        if (regs[i] != 0) {
            return false;
        }
    }
    return mxcsr == 0x1F80;
}

/* ---- AVX: all of ymm0 to ymm7 (the top halves are only there with XSAVE) ------------------------------- */

static void AvxStore(uint8_t* out) {
    __asm__ volatile (
        "vmovups %%ymm0, 0(%0)\n\t"   "vmovups %%ymm1, 32(%0)\n\t"  "vmovups %%ymm2, 64(%0)\n\t"  "vmovups %%ymm3, 96(%0)\n\t"
        "vmovups %%ymm4, 128(%0)\n\t" "vmovups %%ymm5, 160(%0)\n\t" "vmovups %%ymm6, 192(%0)\n\t" "vmovups %%ymm7, 224(%0)"
        : : "r"(out) : "memory");
}

static void AvxLoad(const uint8_t* in) {
    __asm__ volatile (
        "vmovups 0(%0), %%ymm0\n\t"   "vmovups 32(%0), %%ymm1\n\t"  "vmovups 64(%0), %%ymm2\n\t"  "vmovups 96(%0), %%ymm3\n\t"
        "vmovups 128(%0), %%ymm4\n\t" "vmovups 160(%0), %%ymm5\n\t" "vmovups 192(%0), %%ymm6\n\t" "vmovups 224(%0), %%ymm7"
        : : "r"(in) : "memory");
}

static bool AvxStart(void) {
    uint8_t regs[256];
    memset(regs, 0xAA, sizeof(regs));
    AvxStore(regs);
    for (size_t i = 0; i < sizeof(regs); ++i) {
        if (regs[i] != 0) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------------------------------------- */

indirect static void WorkerEntry(void* ctxt) {
    KeBeginNewThread();             /* a new thread starts with the scheduler lock held for it */
    struct fpu_worker* w = ctxt;
    struct thread* me = KeGetCurrentThread();
    KeSetKernelFpuAllowed(true);

    uint8_t in[256];
    uint8_t out[256];

    if (w->kind == KIND_NONE) {
        /* Uses no registers, but the same amount of time (and switching) as the others. */
        for (int round = 0; round < ROUNDS; ++round) {
            Busy(ROUND_NS);
        }
        w->used_state = me->fpu_state != NULL || me->fpu_live;
        w->finished = 1;
        KeTerminateThread(me);      /* a thread that returns from its function halts the machine (for now) */
        return;
    }

    size_t bytes = w->kind == KIND_AVX ? 256 : (w->kind == KIND_SSE ? 128 : 64);

    for (int round = 0; round < ROUNDS; ++round) {
        FillPattern(in, bytes, w->seed, round);
        memset(out, 0, sizeof(out));

        /* The first use of the registers in the thread. Everything after that is just the same. */
        if (round == 0) {
            bool fresh = true;
            switch (w->kind) {
            case KIND_X87:  fresh = X87Start(); break;
            case KIND_MMX:  fresh = true; break;        /* shares the x87 registers, which X87Start checks */
            case KIND_SSE:  fresh = SseStart(); break;
            case KIND_AVX:  fresh = AvxStart(); break;
            default: break;
            }
            if (!fresh) {
                w->failures++;
            }
        }

        switch (w->kind) {
        case KIND_X87:  X87Load(in); break;
        case KIND_MMX:  MmxLoad(in); break;
        case KIND_SSE:  SseLoad(in); break;
        case KIND_AVX:  AvxLoad(in); break;
        default: break;
        }

        Busy(ROUND_NS);

        switch (w->kind) {
        case KIND_X87:  X87Store(out); break;
        case KIND_MMX:  MmxStore(out); break;
        case KIND_SSE:  SseStore(out); break;
        case KIND_AVX:  AvxStore(out); break;
        default: break;
        }

        if (memcmp(in, out, bytes) != 0) {
            w->failures++;
        }
    }

    if (w->kind == KIND_AVX) {
        __asm__ volatile ("vzeroupper");
    }
    w->used_state = me->fpu_state != NULL;
    w->finished = 1;
    KeTerminateThread(me);          /* it is switched out here, so it is saved while it is still live */
}

static bool KindSupported(enum kind k) {
    platform_cpu_data_t* pd = KeGetCpu()->platform_specific;
    switch (k) {
    case KIND_NONE: return true;
    case KIND_X87:  return pd->has_X87;
    case KIND_MMX:  return pd->has_MMX;
    case KIND_SSE:  return pd->has_SSE;
    case KIND_AVX:  return pd->has_AVX;
    default:        return false;
    }
}

static void TestFpuSwitching(void) {
    if (!ArchFpuSupported()) {
        TRACE("  (no FPU on this CPU, so nothing to switch)\n");
        return;
    }
    TRACE("  features: x87 %d, MMX %d, SSE %d, AVX %d\n",
        KindSupported(KIND_X87), KindSupported(KIND_MMX), KindSupported(KIND_SSE), KindSupported(KIND_AVX));

    /* Two of every kind that the CPU can do, so the same kind of state is also being swapped for itself. */
    static struct fpu_worker workers[KIND_COUNT * 2];
    int count = 0;
    for (int copy = 0; copy < 2; ++copy) {
        for (int k = 0; k < KIND_COUNT; ++k) {
            if (KindSupported((enum kind) k)) {
                memset(&workers[count], 0, sizeof(workers[count]));
                workers[count].kind = (enum kind) k;
                workers[count].seed = count;
                count++;
            }
        }
    }
    for (int i = 0; i < count; ++i) {
        CHECK(KeCreateThread(KeGetKernelVas(), WorkerEntry, &workers[i]) != NULL);
    }

    for (int waited = 0; waited < MAX_WAIT_MS; waited += 10) {
        int done = 0;
        for (int i = 0; i < count; ++i) {
            done += workers[i].finished;
        }
        if (done == count) {
            break;
        }
        KeSleepMilli(10);
    }

    for (int i = 0; i < count; ++i) {
        CHECK(workers[i].finished == 1);
        CHECK(workers[i].failures == 0);
        /* Only the ones that used the registers have a state, and all of them did. */
        CHECK(workers[i].used_state == (workers[i].kind != KIND_NONE));
    }
}

void RunFpuTests(void) {
    RUN_TEST(TestFpuSwitching);

    TRACE("fpu tests: ALL PASSED\n");
}
