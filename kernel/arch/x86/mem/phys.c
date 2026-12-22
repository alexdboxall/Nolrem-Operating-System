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

bool ArchIsPhysicalPageReservedInBootStage1(size_t addr) {
    /* `kboot_info` lives at 0xA000, and BIOS.SYS at 0xC000.  */
    return addr == 0xA000 || addr == 0xC000;
}

size_t ArchEnumerateBootStage1ReservedPhys(int index) {
    if (index == 0) return 0xA000;
    if (index == 1) return 0xC000;
    return 0;
}
