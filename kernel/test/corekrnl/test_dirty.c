/*
 * Tests for knowing which pages have been written to (see 'track_dirty' in vmm.h). A page of a file that can be written
 * is read only in the page table until it is, and the first write is what says it is dirty, so that the reclaimer
 * never throws away a page that has been changed, and never has to trust a bit that the CPU sets whenever it likes.
 *
 * It maps the kernel's own file (a private copy of it: what is written to the mapping doesn't go to the file).
 */

#include <_test.h>
#include <common.h>
#include <vmm.h>
#include <phys.h>
#include <arch.h>
#include <errno.h>
#include <fcntl.h>
#include <file.h>
#include <vfs.h>
#include <string.h>

#define PAGES               6
#define KERNEL_FILE_PATH    "drv0:/SYSTEM/KERNEL.EXE"

static struct virt_page* PageOf(size_t virt) {
    struct vas* vas = KeGetCurrentVas();
    KeLockVas(vas);
    struct virt_page* vp = KeGetVirtualPageFromVirt(vas, virt);
    KeUnlockVas(vas);
    return vp;
}

/* The frame under a page that is there, found the way the VMM does: by the page's own record of it. */
static size_t FrameOf(size_t virt) {
    struct virt_page* vp = PageOf(virt);
    CHECK(vp != NULL && vp->present);
    return vp->phys;
}

static bool FrameDiscardable(size_t virt) {
    struct phys_page* pp = KeGetPhysPage(FrameOf(virt));
    KeAcquireSpinlock(&pp->lock);
    bool d = KeIsPageDiscardable(pp);
    KeReleaseSpinlock(&pp->lock);
    return d;
}

static uint8_t* MapKernelFile(int flags) {
    struct file* file = NULL;
    CHECK(KeOpenFile(KERNEL_FILE_PATH, O_RDONLY, 0, &file) == 0);
    uint8_t* map = KeAllocFileMemory(file, 0, PAGES * PAGE_SIZE, flags, NULL);
    KeDerefObject(file);        /* the pages have their own */
    CHECK(map != NULL);
    return map;
}

/* What is written to a clean page makes it dirty, whether it was there already or the write is what brings it in. */
static void TestFirstWrite(void) {
    volatile uint8_t* map = MapKernelFile(VP_WRITE);
    size_t base = (size_t) map;

    for (int i = 0; i < PAGES; ++i) {
        struct virt_page* vp = PageOf(base + i * PAGE_SIZE);
        CHECK(vp != NULL && vp->track_dirty && vp->write && !vp->dirty);
    }

    /* Reading doesn't make a page dirty, however often, and it can still be thrown away. */
    volatile uint8_t sink = 0;
    for (int rep = 0; rep < 3; ++rep) {
        sink += map[0];
        sink += map[PAGE_SIZE + 1];
        sink += map[2 * PAGE_SIZE + 2];
    }
    (void) sink;
    for (int i = 0; i < 3; ++i) {
        size_t virt = base + i * PAGE_SIZE;
        CHECK(!PageOf(virt)->dirty);
        CHECK(!KeDebugIsFrameDirty(FrameOf(virt)));
        CHECK(FrameDiscardable(virt));
    }

    /* A write to a page that is there: page 1. */
    uint8_t before1 = map[PAGE_SIZE + 7];
    map[PAGE_SIZE + 7] = (uint8_t) (before1 ^ 0xFF);
    CHECK(PageOf(base + PAGE_SIZE)->dirty);
    CHECK(map[PAGE_SIZE + 7] == (uint8_t) (before1 ^ 0xFF));
    CHECK(KeDebugIsFrameDirty(FrameOf(base + PAGE_SIZE)));
    CHECK(!FrameDiscardable(base + PAGE_SIZE));

    /* A write to a page that isn't there (page 4), which is read in and then written. */
    CHECK(!PageOf(base + 4 * PAGE_SIZE)->present);
    map[4 * PAGE_SIZE + 3] = 0x5A;
    CHECK(PageOf(base + 4 * PAGE_SIZE)->present);
    CHECK(PageOf(base + 4 * PAGE_SIZE)->dirty);
    CHECK(map[4 * PAGE_SIZE + 3] == 0x5A);
    CHECK(KeDebugIsFrameDirty(FrameOf(base + 4 * PAGE_SIZE)));

    /* A page that wasn't written to is as it was. */
    CHECK(!PageOf(base)->dirty);
    CHECK(!KeDebugIsFrameDirty(FrameOf(base)));
    CHECK(FrameDiscardable(base));

    /*
     * Looking at the frames (which the checks above did, and which is what the reclaimer does to every page it
     * considers) has to leave it writable, with what was written there.
     */
    CHECK(map[PAGE_SIZE + 7] == (uint8_t) (before1 ^ 0xFF));
    for (int rep = 0; rep < 4; ++rep) {
        CHECK(KeDebugIsFrameDirty(FrameOf(base + PAGE_SIZE)));
        map[PAGE_SIZE + 7] = (uint8_t) (rep + 1);
        CHECK(map[PAGE_SIZE + 7] == (uint8_t) (rep + 1));
    }
    CHECK(PageOf(base + PAGE_SIZE)->dirty);
    CHECK(!FrameDiscardable(base + PAGE_SIZE));

    /* A write by the kernel on a user's behalf is a write like any other (the kernel can't write to a read only page either). */
    memset((void*) (base + 5 * PAGE_SIZE + 16), 0xC3, 32);
    CHECK(PageOf(base + 5 * PAGE_SIZE)->dirty);
    CHECK(KeDebugIsFrameDirty(FrameOf(base + 5 * PAGE_SIZE)));

    KeFreeMemory((void*) map, PAGES * PAGE_SIZE);
}

/* Only a page that is written to and comes from a file has to be watched: others cost no more than they did. */
static void TestWhatIsTracked(void) {
    uint8_t* ro = MapKernelFile(0);
    CHECK(!PageOf((size_t) ro)->track_dirty);
    (void) *(volatile uint8_t*) ro;
    CHECK(!PageOf((size_t) ro)->dirty);
    KeFreeMemory(ro, PAGES * PAGE_SIZE);

    volatile uint8_t* anon = KeAllocAnonMemory(2 * PAGE_SIZE, VP_WRITE);
    CHECK(anon != NULL);
    CHECK(!PageOf((size_t) anon)->track_dirty);
    anon[0] = 1;
    CHECK(anon[0] == 1);
    KeFreeMemory((void*) anon, 2 * PAGE_SIZE);
}

/* A page that is there again after it was thrown away is clean, and becomes dirty by being written to again. */
static void TestAfterRelease(void) {
    volatile uint8_t* map = MapKernelFile(VP_WRITE);
    map[10] = 0x11;
    CHECK(PageOf((size_t) map)->dirty);
    KeFreeMemory((void*) map, PAGES * PAGE_SIZE);

    /* A new mapping of the same thing has none of that. */
    map = MapKernelFile(VP_WRITE);
    CHECK(!PageOf((size_t) map)->dirty);
    (void) map[10];
    CHECK(!KeDebugIsFrameDirty(FrameOf((size_t) map)));
    map[10] = 0x22;
    CHECK(KeDebugIsFrameDirty(FrameOf((size_t) map)));
    KeFreeMemory((void*) map, PAGES * PAGE_SIZE);
}

void RunDirtyTests(void) {
    RUN_TEST(TestFirstWrite);
    RUN_TEST(TestWhatIsTracked);
    RUN_TEST(TestAfterRelease);
}
