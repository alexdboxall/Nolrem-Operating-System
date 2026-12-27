#include "glue.h"
#include <common.h>
#include <log.h>
#include <thread.h>
#include <scheduler.h>
#include <vmm.h>
#include <errno.h>
#include <module.h>
#include <driver_includeonce.h>

/*
 * Starting ACPICA up, in the order that it wants (this is the order in its documentation, and in what Linux does):
 *
 *  1. AcpiInitializeSubsystem()     its own state, and the OS layer
 *  2. AcpiInitializeTables()        finds the RSDT/XSDT and the tables that they point to
 *  3. AcpiLoadTables()              loads the AML (the DSDT and SSDTs) into the namespace
 *  4. AcpiEnableSubsystem()         turns the hardware over to ACPI (the SCI is switched to ACPI mode and its interrupt
 *                                   handler goes in), and makes the GPE and fixed event blocks
 *  5. AcpiInitializeObjects()       runs the methods that the firmware wants run (_STA, _INI and _REG, which is when the
 *                                   address space handlers are first used)
 *  6. our handlers                  for the buttons and lid (events.c)
 *  7. AcpiUpdateAllGpes()           turns on the GPEs that something is there to handle
 *
 * The worker thread (worker.c) has to be there before step 4, as that is where the SCI is handled.
 *
 * ACPICA installs the handlers for the address spaces that the firmware can ask for (memory, I/O, PCI config) itself.
 * An embedded controller, which needs a driver, would have its handler installed between 4 and 5. There's none yet,
 * and so anything in AML that is in the EC's space fails (and ACPICA says so).
 */

static bool initialised;

/*
 * Set when ACPICA is about to put anything into the kernel that the kernel then points at (its interrupt handler, which
 * is the first). From then on the module can't be closed, as that would leave them pointing at nothing.
 */
static bool hooked_into_kernel;

#define CHECK(call, what)                                                                       \
    do {                                                                                        \
        ACPI_STATUS check_status = (call);                                                      \
        if (ACPI_FAILURE(check_status)) {                                                       \
            KeLogPrintf("acpi: %s failed: %s\n", what, AcpiFormatException(check_status));      \
            return false;                                                                       \
        }                                                                                       \
    } while (0)

/*
 * \_PIC tells the firmware which interrupt controller we are using: 0 is the two 8259s, which is all this kernel has. It
 * changes what the interrupt routing methods (_PRT) give back, and the firmware may not have one at all.
 */
static pageable void SelectInterruptModel(void) {
    ACPI_OBJECT arg = { .Integer = { .Type = ACPI_TYPE_INTEGER, .Value = 0 } };
    ACPI_OBJECT_LIST args = { .Count = 1, .Pointer = &arg };

    ACPI_STATUS status = AcpiEvaluateObject(NULL, "\\_PIC", &args, NULL);
    if (status != AE_OK && status != AE_NOT_FOUND) {
        KeLogPrintf("acpi: \\_PIC failed: %s\n", AcpiFormatException(status));
    }
}

static pageable bool InitAcpica(void) {
    AcpiGbl_DisableAutoRepair = true;

    CHECK(AcpiInitializeSubsystem(), "AcpiInitializeSubsystem");
    CHECK(AcpiInitializeTables(NULL, 16, true), "AcpiInitializeTables");
    CHECK(AcpiLoadTables(), "AcpiLoadTables");

    InitCenturyRegister();

    hooked_into_kernel = true;
    CHECK(AcpiEnableSubsystem(ACPI_FULL_INITIALIZATION), "AcpiEnableSubsystem");
    CHECK(AcpiInitializeObjects(ACPI_FULL_INITIALIZATION), "AcpiInitializeObjects");

    SelectInterruptModel();
    AcpicaInitEvents();
    CHECK(AcpiUpdateAllGpes(), "AcpiUpdateAllGpes");

    UINT32 sci_enabled = 0;
    AcpiReadBitRegister(ACPI_BITREG_SCI_ENABLE, &sci_enabled);
    KeLogPrintf("acpi: ready (%s mode, SCI on IRQ %d)\n", sci_enabled ? "ACPI" : "legacy", (int) AcpiGbl_FADT.SciInterrupt);

    InitSimpleBootFlag();
    return true;
}

/*
 * Starts everything that is needed (the worker thread, and the stack that ACPICA runs on), and then ACPICA itself. If any
 * of that fails there is nothing that the module can do, so it gets rid of as much of itself as it can: the worker thread
 * goes, and so does the thread that this is on (in AcpicaInitThread()), and so does the module, if ACPICA hasn't put
 * anything in the kernel that the kernel would be left pointing at.
 */
static pageable bool AcpicaRunInit(void) {
    if (!AcpicaStartWorker()) {
        return false;
    }
    int res = AcpicaEnterStack();
    if (res != 0) {
        KeLogPrintf("acpi: couldn't get a stack\n");
        return false;
    }
    return InitAcpica();
}

static pageable void AcpicaGiveUp(void) {
    KeLogPrintf("acpi: ACPI is not available\n");
    AcpicaStopWorker();
    /* (There is no AcpiTerminate() for the rest: it has to be called on something that started up, and this didn't.) */
}

/*
 * A new thread starts with the scheduler lock held for it, which KeBeginNewThread() lets go of, and until then nothing may
 * wait for a page to be read in. So the first function of a thread is locked in memory (it is not marked pageable), and
 * it is what calls the rest.
 */
indirect static void AcpicaInitThread(void* unused) {
    (void) unused;
    KeBeginNewThread();

    initialised = AcpicaRunInit();
    if (!initialised) {
        AcpicaGiveUp();
        if (!hooked_into_kernel) {
            AcpicaUnloadAndTerminate();
        }
    }
    KeTerminateThread(KeGetCurrentThread());
}

/*
 * The system's way of switching itself off (the sleep state S5, which the firmware has to describe, and which is not
 * possible on a machine that doesn't have ACPI). Doesn't come back if it works.
 *
 * ACPICA says that interrupts are to be off for AcpiEnterSleepState(), and they are not here, on purpose: nearly all of
 * ACPICA can be paged out (see the Makefile), and a page can't be read in with interrupts off (the disk's own interrupt
 * would never come). For going to S5 it makes no difference, as there is no state to be saved and nothing to come back to;
 * for S1 to S4 it would, and when those are done, what they run will have to be locked in memory first (KeWireVirt()).
 */
pageable void AcpicaPowerOff(void) {
    if (!initialised) {
        return;
    }
    int res = AcpicaEnterStack();
    if (res != 0) {
        return;
    }

    ACPI_STATUS status = AcpiEnterSleepStatePrep(5);
    if (ACPI_FAILURE(status)) {
        KeLogPrintf("acpi: AcpiEnterSleepStatePrep failed: %s\n", AcpiFormatException(status));
        return;
    }

    status = AcpiEnterSleepState(5);
    KeLogPrintf("acpi: AcpiEnterSleepState failed: %s\n", AcpiFormatException(status));
}

/*
 * It only starts the thread that does the rest (that takes a while, and it can fail at any point, which it deals with
 * itself: nothing is reported to whoever loaded the module).
 */
indirect export pageable void InitDriver(void) {
    if (KeCreateThreadEx(KeGetKernelVas(), AcpicaInitThread, NULL, ACPICA_STACK_SIZE) == NULL) {
        KeLogPrintf("acpi: couldn't start the initialisation thread\n");
        /* Nothing else of the module is running. (This returns into the module's code for a moment, as it can't do otherwise.) */
        KeRequestModuleUnload((const void*) InitDriver);
    }
}
