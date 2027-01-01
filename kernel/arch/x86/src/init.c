#include <machine/x86.h>
#include <machine/pci.h>
#include <log.h>
#include <timeconv.h>
#include <arch.h>
#include <phys.h>
#include <cpu.h>

pageable void ArchInit(void) {
    x86InitGdt(KeGetCpu());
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
    ArchInitPci();
    FloppyInit();
}

export pageable void ArchInit3(void) {
    if (KeGetFreeMemoryIfDiscarded() > 512 * 1024 && KeGetTotalMemory() > 1280 * 1024 && x86CheckAcpiExists()) {
        extern struct module_instance* KeLoadResidentModule(const char* path);
        extern size_t KeFindResidentModuleSymbol(struct module_instance* inst, const char* path, const char* name);

        struct module_instance* acpi = KeLoadResidentModule("drv0:/SYSTEM/ACPI.SYS");
        ((void (*)(void)) KeFindResidentModuleSymbol(acpi, "ACPI.SYS", "InitDriver"))();
    }
}