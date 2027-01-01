/*
 * Tests for the table of physical frames (mem/phys.c), after both stages of setting it up (KeInitPhys() and
 * KeReinitPhys()): that it has what the bootloader's table of RAM says it should, however much RAM there is, and
 * that the totals that are reported make sense.
 *
 * Run it on a machine with a lot of RAM to see the second stage do something (the first can't track more than a few
 * hundred MB), e.g. qemu's -m 3G.
 */

#include <_test.h>
#include <common.h>
#include <phys.h>
#include <vmm.h>
#include <spinlock.h>
#include <arch.h>
#include <heap.h>
#include <thread.h>
#include <scheduler.h>
#include <timer.h>

static void TestFrameTable(void) {
    CHECK(KeDebugVerifyPhysTable());
}

static void TestTotals(void) {
    size_t total = KeGetTotalMemory();
    size_t free_bytes = KeGetFreeMemory();
    uint64_t installed = KeGetInstalledMemory();

    CHECK(total != 0);
    CHECK(free_bytes <= total);
    CHECK(KeGetFreeMemoryIfDiscarded() >= free_bytes);

    /* Nothing is more than what is there, and nothing is made up. (The total is of frames, so it is a whole number of pages.) */
    CHECK(total % PAGE_SIZE == 0);
    CHECK((uint64_t) total <= installed);

    /* A size_t can't hold more than that, so what's left over is what it couldn't use: that, and nothing else. */
    TRACE("  installed %d KB, usable %d KB, free %d KB\n",
          (int) (installed / 1024), (int) (total / 1024), (int) (free_bytes / 1024));
}

/* Takes frames from the very end of what is tracked, to see that the entries out there work. */
static void TestHighFrames(void) {
    size_t last = 0;
    for (struct phys_page* pp = KeGetFirstPhysPage(); pp != NULL; pp = KeGetNextPhysPage(pp)) {
        last = KeGetPhysAddr(pp);
    }
    CHECK(last != 0);

    /* The count of every frame is readable and writable all the way up, and the lock in it is usable. */
    struct phys_page* top = KeGetPhysPage(last);
    KeAcquireSpinlock(&top->lock);
    KeReleaseSpinlock(&top->lock);
    TRACE("  the last frame in the table is at 0x%X\n", (unsigned) last);
}

/* Takes a lot of frames one at a time and gives them back. Mostly there to show how long it takes (it has to be quick). */
static void TestAllocMany(void) {
    enum { N = 20000 };
    size_t* frames = KeAllocPermanentHeap(N * sizeof(size_t));
    CHECK(frames != NULL);
    size_t free_before = KeGetFreeMemory();
    uint64_t t0 = ArchGetPerformanceCounter();
    size_t got = 0;
    for (; got < N; ++got) {
        frames[got] = KeAllocPhys();
        if (frames[got] == 0) {
            break;
        }
    }
    uint64_t t1 = ArchGetPerformanceCounter();
    for (size_t i = 0; i < got; ++i) {
        KeDerefPhys(frames[i]);
    }
    uint64_t t2 = ArchGetPerformanceCounter();
    uint64_t freq = ArchGetPerformanceCounterFrequency();
    TRACE("  %d frames: allocated in %d us, freed in %d us\n", (int) got,
          (int) ((t1 - t0) * 1000000 / freq), (int) ((t2 - t1) * 1000000 / freq));
    CHECK(got == N || KeGetFreeMemory() < N * PAGE_SIZE);

    /* All different, and all back: nothing is lost (other threads may take or give a few meanwhile, hence the slack). */
    for (size_t i = 1; i < got; ++i) {
        CHECK(frames[i] != frames[i - 1]);
    }
    size_t free_after = KeGetFreeMemory();
    CHECK(free_after + 64 * PAGE_SIZE >= free_before);
}

static size_t RefsOf(size_t phys) {
    return atomic_load(&KeGetPhysPage(phys)->refs);
}

/* Whether a block is one that was asked for: right place, right alignment, not across a boundary, every frame held once. */
static bool BlockIsAsAsked(size_t block, size_t bytes, size_t min_addr, size_t max_addr, size_t align, size_t boundary) {
    size_t len = (bytes + PAGE_SIZE - 1) & ~(size_t) (PAGE_SIZE - 1);
    if (block == 0 || block % PAGE_SIZE != 0 || block < min_addr) {
        return false;
    }
    if (max_addr != 0 && (block + len < block || block + len > max_addr)) {
        return false;
    }
    if (align != 0 && block % align != 0) {
        return false;
    }
    if (boundary != 0 && block / boundary != (block + len - 1) / boundary) {
        return false;
    }
    for (size_t off = 0; off < len; off += PAGE_SIZE) {
        if (RefsOf(block + off) != 1) {
            return false;
        }
    }
    return true;
}

static void TestContiguousBasics(void) {
    size_t free_before = KeGetFreeMemory();

    /* Any block at all. */
    size_t a = KeAllocPhysContiguous(0, 0, 5 * PAGE_SIZE, 0, 0);
    CHECK(BlockIsAsAsked(a, 5 * PAGE_SIZE, 0, 0, 0, 0));
    CHECK(KeGetFreeMemory() <= free_before - 5 * PAGE_SIZE + 16 * PAGE_SIZE);        /* (others may be giving back) */

    /* Not a whole number of pages: it is rounded up, and the part page is held too. */
    size_t b = KeAllocPhysContiguous(0, 0, PAGE_SIZE + 1, 0, 0);
    CHECK(BlockIsAsAsked(b, 2 * PAGE_SIZE, 0, 0, 0, 0));
    CHECK(b != a);

    /* The kinds of thing that ISA DMA wants: under 16MB, on a 64KB boundary, not over a 64KB line. */
    size_t c = KeAllocPhysContiguous(0, 0x1000000, 0x4000, 0x10000, 0x10000);
    CHECK(BlockIsAsAsked(c, 0x4000, 0, 0x1000000, 0x10000, 0x10000));

    /* Wanting only the alignment, with a big one. */
    size_t d = KeAllocPhysContiguous(0, 0, 3 * PAGE_SIZE, 0x100000, 0);
    CHECK(BlockIsAsAsked(d, 3 * PAGE_SIZE, 0, 0, 0x100000, 0));

    /* Not crossing, where the length is nearly the whole of the space between boundaries. */
    size_t e = KeAllocPhysContiguous(0x100000, 0, 0xF000, 0, 0x10000);
    CHECK(BlockIsAsAsked(e, 0xF000, 0x100000, 0, 0, 0x10000));

    /* Over the minimum. */
    size_t f = KeAllocPhysContiguous(0x400000, 0, 2 * PAGE_SIZE, 0, 0);
    if (f != 0) {
        CHECK(BlockIsAsAsked(f, 2 * PAGE_SIZE, 0x400000, 0, 0, 0));
    } else {
        TRACE("  (no 2 pages free above 4MB, as is the case on a small machine)\n");
    }

    KeDerefPhysContiguous(a, 5 * PAGE_SIZE);
    KeDerefPhysContiguous(b, 2 * PAGE_SIZE);
    KeDerefPhysContiguous(c, 0x4000);
    KeDerefPhysContiguous(d, 3 * PAGE_SIZE);
    KeDerefPhysContiguous(e, 0xF000);
    if (f != 0) {
        KeDerefPhysContiguous(f, 2 * PAGE_SIZE);
    }
    CHECK(RefsOf(a) == 0 && RefsOf(c) == 0);
    CHECK(KeGetFreeMemory() + 64 * PAGE_SIZE >= free_before);       /* it all went back */
}

static void TestContiguousImpossible(void) {
    CHECK(KeAllocPhysContiguous(0, 0, 0, 0, 0) == 0);                                   /* nothing */
    CHECK(KeAllocPhysContiguous(0, 0x10000, 0x20000, 0, 0) == 0);                       /* doesn't fit under the limit */
    CHECK(KeAllocPhysContiguous(0x100000, 0x100000, PAGE_SIZE, 0, 0) == 0);             /* an empty range */
    CHECK(KeAllocPhysContiguous(0x200000, 0x100000, PAGE_SIZE, 0, 0) == 0);             /* a backwards one */
    CHECK(KeAllocPhysContiguous(0, 0, 0x11000, 0, 0x10000) == 0);                       /* longer than between boundaries */
    CHECK(KeAllocPhysContiguous(SIZE_MAX, 0, PAGE_SIZE, 0, 0) == 0);                    /* above everything (and wraps) */
    CHECK(KeAllocPhysContiguous(0, 0, SIZE_MAX, 0, 0) == 0);                            /* more than there is, and wraps */
    CHECK(KeAllocPhysContiguous(0, 0, KeGetTotalMemory() + PAGE_SIZE, 0, 0) == 0);      /* more than there is */
}

/*
 * Holds a block, then lets go of every other page of it, so there are many single free frames in a run of used ones.
 * No block of two pages can be in there, and one page can. (It's in the top half of memory, where nothing else is taking
 * frames: they're handed out lowest first.)
 */
static void TestContiguousFragmented(void) {
    enum { PAGES = 16 };
    size_t base = KeAllocPhysContiguous(KeGetTotalMemory() / 2, 0, PAGES * PAGE_SIZE, 0, 0);
    if (base == 0) {
        TRACE("  (no room for the fragmentation test on this machine)\n");
        return;
    }
    for (size_t i = 0; i < PAGES; i += 2) {
        KeDerefPhys(base + i * PAGE_SIZE);
    }

    size_t limit = base + PAGES * PAGE_SIZE;
    CHECK(KeAllocPhysContiguous(base, limit, 2 * PAGE_SIZE, 0, 0) == 0);
    size_t one = KeAllocPhysContiguous(base, limit, PAGE_SIZE, 0, 0);
    CHECK(one >= base && one < limit && ((one - base) / PAGE_SIZE) % 2 == 0);

    /* Give back the odd ones as well, and the whole run is there. */
    for (size_t i = 1; i < PAGES; i += 2) {
        KeDerefPhys(base + i * PAGE_SIZE);
    }
    KeDerefPhys(one);
    size_t whole = KeAllocPhysContiguous(base, limit, PAGES * PAGE_SIZE, 0, 0);
    CHECK(whole == base);
    KeDerefPhysContiguous(whole, PAGES * PAGE_SIZE);
}

/*
 * Threads that allocate and give back frames, singly and as blocks (with the limits that make the block search skip
 * and back out), all at once, to catch the same frame being given to two of them, or one being lost. An owner table says
 * who has each of the low frames; taking one that is already owned is a failure.
 */
#define STRESS_THREADS      4
#define STRESS_ITERATIONS   400
#define STRESS_HELD         12
#define OWNER_FRAMES        65536           /* frames below 256MB: where lowest-first allocation takes from */

static _Atomic uint8_t* stress_owner;

struct stress_held {
    size_t phys;
    size_t bytes;
};

struct stress_worker {
    uint8_t id;
    uint32_t seed;
    volatile int finished;
    volatile int failed;
    struct stress_held held[STRESS_HELD];
};

static uint32_t StressRand(struct stress_worker* w) {
    w->seed = w->seed * 1664525u + 1013904223u;
    return w->seed >> 8;
}

static void StressClaim(struct stress_worker* w, size_t phys, size_t bytes) {
    for (size_t off = 0; off < bytes; off += PAGE_SIZE) {
        size_t idx = (phys + off) / PAGE_SIZE;
        if (idx < OWNER_FRAMES && atomic_exchange(&stress_owner[idx], w->id) != 0) {
            w->failed = 1;                  /* someone else has it as well */
        }
        if (RefsOf(phys + off) != 1) {
            w->failed = 1;
        }
    }
}

static void StressRelease(struct stress_worker* w, size_t phys, size_t bytes) {
    for (size_t off = 0; off < bytes; off += PAGE_SIZE) {
        size_t idx = (phys + off) / PAGE_SIZE;
        if (idx < OWNER_FRAMES && atomic_exchange(&stress_owner[idx], 0) != w->id) {
            w->failed = 1;                  /* it wasn't ours any more */
        }
    }
    KeDerefPhysContiguous(phys, bytes);
}

indirect static void StressEntry(void* arg) {
    KeBeginNewThread();
    struct stress_worker* w = arg;
    for (int it = 0; it < STRESS_ITERATIONS; ++it) {
        struct stress_held* slot = &w->held[StressRand(w) % STRESS_HELD];
        if (slot->phys != 0) {
            StressRelease(w, slot->phys, slot->bytes);
            slot->phys = 0;
            continue;
        }
        size_t phys;
        size_t bytes;
        switch (StressRand(w) % 4) {
        case 0:
            bytes = PAGE_SIZE;
            phys = KeAllocPhys();
            break;
        case 1:
            bytes = (1 + StressRand(w) % 8) * PAGE_SIZE;
            phys = KeAllocPhysContiguous(0, 0, bytes, 0, 0);
            break;
        case 2:
            bytes = (1 + StressRand(w) % 8) * PAGE_SIZE;
            phys = KeAllocPhysContiguous(0, 0x1000000, bytes, 0x10000, 0x10000);
            break;
        default:
            bytes = (1 + StressRand(w) % 4) * PAGE_SIZE;
            phys = KeAllocPhysContiguous(0x200000, 0, bytes, 0x8000, 0x10000);
            break;
        }
        if (phys != 0) {
            StressClaim(w, phys, bytes);
            slot->phys = phys;
            slot->bytes = bytes;
        }
        if (it % 16 == 0) {
            KeSleepMilli(1);                /* let the others in, and be preempted by them now and then */
        }
    }
    for (int i = 0; i < STRESS_HELD; ++i) {
        if (w->held[i].phys != 0) {
            StressRelease(w, w->held[i].phys, w->held[i].bytes);
        }
    }
    w->finished = 1;
    KeTerminateThread(KeGetCurrentThread());
}

static void TestAllocThreads(void) {
    static struct stress_worker workers[STRESS_THREADS];
    stress_owner = KeAllocPermanentHeap(OWNER_FRAMES);
    CHECK(stress_owner != NULL);
    memset((void*) stress_owner, 0, OWNER_FRAMES);
    size_t free_before = KeGetFreeMemory();

    for (int i = 0; i < STRESS_THREADS; ++i) {
        workers[i].id = (uint8_t) (i + 1);
        workers[i].seed = 12345u + 7919u * (uint32_t) i;
        CHECK(KeCreateThread(KeGetKernelVas(), StressEntry, &workers[i]) != NULL);
    }
    for (int waited = 0; waited < 60000; waited += 10) {
        int done = 0;
        for (int i = 0; i < STRESS_THREADS; ++i) {
            done += workers[i].finished;
        }
        if (done == STRESS_THREADS) {
            break;
        }
        KeSleepMilli(10);
    }
    for (int i = 0; i < STRESS_THREADS; ++i) {
        CHECK(workers[i].finished == 1);
        CHECK(workers[i].failed == 0);
    }
    CHECK(KeGetFreeMemory() + 64 * PAGE_SIZE >= free_before);       /* nothing lost, though others come and go */
    CHECK(KeDebugVerifyPhysTable());
}

void RunPhysTests(void) {
    RUN_TEST(TestAllocMany);
    RUN_TEST(TestContiguousImpossible);
    RUN_TEST(TestContiguousFragmented);

    /*
     * The rest want room to work in: blocks that are 64KB or 1MB aligned, threads (which take their stacks from the
     * same frames), and so on. A machine with only the 640KB or so of low RAM, or a couple of MB, hasn't got it (and
     * the debug kernel takes up much of that). What matters there is that the table is right, which is next.
     */
    if (KeGetTotalMemory() >= 4 * 1024 * 1024) {
        RUN_TEST(TestContiguousBasics);
        RUN_TEST(TestAllocThreads);
    } else {
        TRACE("  (too little RAM for the allocation tests, only the table is checked)\n");
    }
    RUN_TEST(TestFrameTable);
    RUN_TEST(TestTotals);
    RUN_TEST(TestHighFrames);
    TRACE("phys tests: ALL PASSED\n");
}
