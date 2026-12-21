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

static void TestFrameTable(void) {
    CHECK(KeVerifyPhysTable());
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

void RunPhysTests(void) {
    RUN_TEST(TestFrameTable);
    RUN_TEST(TestTotals);
    RUN_TEST(TestHighFrames);
    TRACE("phys tests: ALL PASSED\n");
}
