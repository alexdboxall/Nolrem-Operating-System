#include <common.h>
#include <kstack.h>
#include <phys.h>
#include <arch.h>
#include <allocvirt.h>
#include <panic.h>
#include <assert.h>

void KeMapKernelStackPage(size_t virt) {
    assert(virt % PAGE_SIZE == 0);

    size_t phys = KeAllocZeroedPhys();
    if (phys == 0) {
        /* There is nowhere to go from here: a thread that can't have its stack can't run. */
        KePanic(PANIC_OUT_OF_MEMORY);
    }
    ArchMapKernelPageDirectly(phys, virt);
}

size_t KeUnmapKernelStackPages(size_t from, size_t to) {
    assert(from % PAGE_SIZE == 0 && to % PAGE_SIZE == 0);

    size_t freed = 0;
    for (size_t virt = from; virt < to; virt += PAGE_SIZE) {
        size_t phys = ArchUnmapKernelPageDirectly(virt);
        if (phys != 0) {
            /* Not owned by any VMM page, so there is nothing to detach first. */
            KeFreeDiscardedPhys(KeGetPhysPage(phys));
            ++freed;
        }
    }
    return freed;
}

size_t KeAllocKernelStack(size_t bytes) {
    assert(bytes >= PAGE_SIZE && bytes % PAGE_SIZE == 0);

    size_t base = KeAllocVirt(bytes);
    if (base == 0) {
        return 0;
    }
    KeMapKernelStackPage(base + bytes - PAGE_SIZE);
    return base;
}

void KeFreeKernelStack(size_t base, size_t bytes) {
    KeUnmapKernelStackPages(base, base + bytes);
    KeFreeVirt(base, bytes);
}
