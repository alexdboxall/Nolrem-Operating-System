#include <phys.h>
#include <machine/x86.h>
#include <arch.h>

size_t x86AllocISADMAPhys(size_t pages) {
    return KeAllocPhysContiguous(
        0, 
        X86_ISA_DMA_LIMIT,
        pages * PAGE_SIZE, 
        0,
        0x10000
    );
}
