#include <machine/x86.h>
#include <log.h>
#include <timeconv.h>
#include <arch.h>

pageable void ArchInit(void) {
    x86InitGdt();
    x86InitIdt();
    x86InitIndirectBranchTracking();       /* the IDT's entries are among what it patches, and it needs the IDT to take a fault */
    x86InitTss();
    x86InitPic();
    x86InitPit(25);
    x86InitPerformanceCounter();
    x86InitCmos();
    Ps2Init();
}

pageable void ArchInit2(void) {
    FloppyInit();
}
