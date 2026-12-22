/*
 * Simulate Werror in this file. The rest of ACPICA gives warnings, so it's
 * not given in the makefile.
 */
#pragma GCC diagnostic error "-Wall"
#pragma GCC diagnostic error "-Wextra"

/*
 * os.c: the OS Services Layer, which is everything that ACPICA needs from the system it is running on. It has nothing
 * to do with finding the buttons or evaluating methods, which are in init.c and events.c.
 *
 * Things that are different here from what you might expect:
 *
 *  - ACPICA's "spinlocks" are mutexes (see AcpiOsCreateLock()). Nothing in here is ever called with interrupts off, as
 *    ACPICA is never entered from a real interrupt handler: the SCI and the deferred work are run by the worker thread
 *    (worker.c). So no lock needs to be a lock that keeps interrupts disabled, and nothing that ACPICA touches while it
 *    has one has to stay in memory.
 *
 *  - All of ACPICA that is running does so on a thread that has had its kernel stack made big enough (glue.h).
 */

#include <log.h>
#include <string.h>
#include <common.h>
#include <heap.h>
#include <vmm.h>
#include <phys.h>
#include <thread.h>
#include <sem.h>
#include <mutex.h>
#include <timer.h>
#include <errno.h>
#include <arch.h>
#include <machine/x86.h>

#include "glue.h"

/* ---- starting and stopping ---- */

static struct mutex pci_mutex;

pageable ACPI_STATUS AcpiOsInitialize(void)
{
    KeInitStaticMutex(&pci_mutex);
    return AE_OK;
}

pageable ACPI_STATUS AcpiOsTerminate(void)
{
    return AE_OK;
}

pageable ACPI_PHYSICAL_ADDRESS AcpiOsGetRootPointer(void)
{
    ACPI_PHYSICAL_ADDRESS root = 0;
    if (ACPI_FAILURE(AcpiFindRootPointer(&root))) {
        return 0;
    }
    return root;
}

/* ---- overrides: we have none ---- */

pageable ACPI_STATUS AcpiOsPredefinedOverride(const ACPI_PREDEFINED_NAMES* PredefinedObject, ACPI_STRING* NewValue)
{
    if (PredefinedObject == NULL || NewValue == NULL) {
        return AE_BAD_PARAMETER;
    }
    *NewValue = NULL;
    return AE_OK;
}

pageable ACPI_STATUS AcpiOsTableOverride(ACPI_TABLE_HEADER* ExistingTable, ACPI_TABLE_HEADER** NewTable)
{
    if (ExistingTable == NULL || NewTable == NULL) {
        return AE_BAD_PARAMETER;
    }
    *NewTable = NULL;
    return AE_OK;
}

pageable ACPI_STATUS AcpiOsPhysicalTableOverride(ACPI_TABLE_HEADER* ExistingTable, ACPI_PHYSICAL_ADDRESS* NewAddress, UINT32* NewTableLength)
{
    if (ExistingTable == NULL || NewAddress == NULL || NewTableLength == NULL) {
        return AE_BAD_PARAMETER;
    }
    *NewAddress = 0;
    *NewTableLength = 0;
    return AE_OK;
}

/* ---- I/O ports ---- */

pageable ACPI_STATUS AcpiOsReadPort(ACPI_IO_ADDRESS Address, UINT32* Value, UINT32 Width)
{
    if (Address > 0xFFFF) {
        return AE_BAD_ADDRESS;
    }
    uint16_t port = (uint16_t) Address;

    if (Width == 8) *Value = inb(port);
    else if (Width == 16) *Value = inw(port);
    else if (Width == 32) *Value = inl(port);
    else return AE_BAD_PARAMETER;
    return AE_OK;
}

pageable ACPI_STATUS AcpiOsWritePort(ACPI_IO_ADDRESS Address, UINT32 Value, UINT32 Width)
{
    if (Address > 0xFFFF) {
        return AE_BAD_ADDRESS;
    }
    uint16_t port = (uint16_t) Address;

    if (Width == 8) outb(port, (uint8_t) Value);
    else if (Width == 16) outw(port, (uint16_t) Value);
    else if (Width == 32) outl(port, Value);
    else return AE_BAD_PARAMETER;
    return AE_OK;
}

/* ---- time ---- */

pageable UINT64 AcpiOsGetTimer(void)
{
    /* In 100 nanosecond units. */
    return KeGetTimeSinceBoot() / 100;
}

pageable void AcpiOsStall(UINT32 Microseconds)
{
    /*
     * A busy wait, as it has to be shorter than a thread switch is. The time since boot only moves when the timer
     * interrupt does, so it is too coarse to use for this: the performance counter is (and ACPICA asks for 100us at most).
     */
    uint64_t frequency = ArchGetPerformanceCounterFrequency();
    if (frequency == 0) {
        uint64_t end = KeGetTimeSinceBoot() + (uint64_t) Microseconds * 1000 + 1;
        while (KeGetTimeSinceBoot() < end) {
            ;
        }
        return;
    }

    uint64_t start = ArchGetPerformanceCounter();
    uint64_t ticks = (uint64_t) Microseconds * frequency / 1000000 + 1;
    while (ArchGetPerformanceCounter() - start < ticks) {
        ;
    }
}

pageable void AcpiOsSleep(UINT64 Milliseconds)
{
    KeSleepMilli(Milliseconds);
}

/* ---- PCI configuration space (mechanism 1, which is all there is on anything that has the ports below) ---- */

static pageable ACPI_STATUS PciCheckAddress(const ACPI_PCI_ID* id, UINT32 reg, UINT32 width)
{
    if (id == NULL || (width != 8 && width != 16 && width != 32 && width != 64)) {
        return AE_BAD_PARAMETER;
    }
    if (id->Segment != 0) {
        return AE_SUPPORT;
    }
    if (id->Bus > 255 || id->Device > 31 || id->Function > 7 || reg + width / 8 > 256) {
        return AE_BAD_PARAMETER;
    }
    return AE_OK;
}

static pageable uint32_t PciConfigAddress(const ACPI_PCI_ID* id, UINT32 reg)
{
    return 0x80000000U | ((uint32_t) id->Bus << 16) | ((uint32_t) id->Device << 11) | ((uint32_t) id->Function << 8) | (reg & ~3U);
}

pageable ACPI_STATUS AcpiOsReadPciConfiguration(ACPI_PCI_ID* PciId, UINT32 Register, UINT64* Value, UINT32 Width)
{
    ACPI_STATUS status = PciCheckAddress(PciId, Register, Width);
    if (ACPI_FAILURE(status)) {
        return status;
    }

    /* The address register and the data register are a pair, so only one thing can be using them at a time. */
    KeAcquireMutex(&pci_mutex, TIMEOUT_INFINITE);
    if (Width == 32 && (Register & 3) == 0) {
        outl(0xCF8, PciConfigAddress(PciId, Register));
        *Value = inl(0xCFC);

    } else {
        /* Anything else is done a byte at a time, as the data register is for the 4 bytes starting at the aligned address. */
        uint64_t result = 0;
        for (UINT32 i = 0; i < Width / 8; ++i) {
            UINT32 reg = Register + i;
            outl(0xCF8, PciConfigAddress(PciId, reg));
            result |= (uint64_t) inb((uint16_t) (0xCFC + (reg & 3))) << (8 * i);
        }
        *Value = result;
    }
    KeReleaseMutex(&pci_mutex);

    return AE_OK;
}

pageable ACPI_STATUS AcpiOsWritePciConfiguration(ACPI_PCI_ID* PciId, UINT32 Register, UINT64 Value, UINT32 Width)
{
    ACPI_STATUS status = PciCheckAddress(PciId, Register, Width);
    if (ACPI_FAILURE(status)) {
        return status;
    }

    KeAcquireMutex(&pci_mutex, TIMEOUT_INFINITE);
    if (Width == 32 && (Register & 3) == 0) {
        outl(0xCF8, PciConfigAddress(PciId, Register));
        outl(0xCFC, (uint32_t) Value);

    } else {
        for (UINT32 i = 0; i < Width / 8; ++i) {
            UINT32 reg = Register + i;
            outl(0xCF8, PciConfigAddress(PciId, reg));
            outb((uint16_t) (0xCFC + (reg & 3)), (uint8_t) (Value >> (8 * i)));
        }
    }
    KeReleaseMutex(&pci_mutex);

    return AE_OK;
}

/* ---- AML's Fatal() and Breakpoint ---- */

pageable ACPI_STATUS AcpiOsSignal(UINT32 Function, void* Info)
{
    /*
     * The firmware is allowed to say that it has hit something fatal, but that is about its own methods and not about
     * us: there's no reason to take the system down for it, so just say.
     */
    switch (Function) {
    case ACPI_SIGNAL_FATAL: {
        ACPI_SIGNAL_FATAL_INFO* fatal = Info;
        if (fatal != NULL) {
            KeLogPrintf("acpi: AML Fatal(): type 0x%X, code 0x%X, argument 0x%X\n", fatal->Type, fatal->Code, fatal->Argument);
        } else {
            KeLogPrintf("acpi: AML Fatal()\n");
        }
        return AE_OK;
    }
    case ACPI_SIGNAL_BREAKPOINT:
        KeLogPrintf("acpi: AML Breakpoint: %s\n", Info != NULL ? (const char*) Info : "");
        return AE_OK;
    default:
        return AE_BAD_PARAMETER;
    }
}

/* ---- memory ---- */

pageable void* AcpiOsMapMemory(ACPI_PHYSICAL_ADDRESS PhysicalAddress, ACPI_SIZE Length)
{
    if (Length == 0 || PhysicalAddress > SIZE_MAX || Length > SIZE_MAX - PAGE_SIZE || (size_t) PhysicalAddress > SIZE_MAX - Length) {
        /* The kernel's addresses are 32 bits. Anything above 4GB can't be given a virtual address that we can use. */
        return NULL;
    }

    size_t offset = (size_t) PhysicalAddress & (PAGE_SIZE - 1);
    void* base = KeAllocFixedMemory((size_t) PhysicalAddress - offset, Length + offset, VP_WRITE);
    if (base == NULL) {
        return NULL;
    }
    return (uint8_t*) base + offset;
}

pageable void AcpiOsUnmapMemory(void* where, ACPI_SIZE length)
{
    /* What was mapped is the pages around it, and it is those that are given back. */
    size_t offset = (size_t) where & (PAGE_SIZE - 1);
    KeFreeMemory((uint8_t*) where - offset, length + offset);
}

/*
 * Memory (not I/O) for what ACPICA reads and writes by physical address (the address of a register in a Generic Address
 * Structure). It's mapped for the one access and then unmapped: it's rare, and not worth keeping a mapping for.
 */
static pageable ACPI_STATUS AccessPhysicalMemory(ACPI_PHYSICAL_ADDRESS address, UINT64* value, UINT32 width, bool write)
{
    if (width != 8 && width != 16 && width != 32 && width != 64) {
        return AE_BAD_PARAMETER;
    }

    void* p = AcpiOsMapMemory(address, width / 8);
    if (p == NULL) {
        return AE_NO_MEMORY;
    }

    void* high = (void*) ((size_t) p + 4);   /* (only used for 64 bits) */

    if (write) {
        switch (width) {
        case 8:  *(volatile uint8_t*) p = (uint8_t) *value; break;
        case 16: *(volatile uint16_t*) p = (uint16_t) *value; break;
        case 32: *(volatile uint32_t*) p = (uint32_t) *value; break;
        default:
            *(volatile uint32_t*) p = (uint32_t) *value;
            *(volatile uint32_t*) high = (uint32_t) (*value >> 32);
            break;
        }
    } else {
        switch (width) {
        case 8:  *value = *(volatile uint8_t*) p; break;
        case 16: *value = *(volatile uint16_t*) p; break;
        case 32: *value = *(volatile uint32_t*) p; break;
        default:
            *value = *(volatile uint32_t*) p;
            *value |= (uint64_t) *(volatile uint32_t*) high << 32;
            break;
        }
    }

    AcpiOsUnmapMemory(p, width / 8);
    return AE_OK;
}

pageable ACPI_STATUS AcpiOsReadMemory(ACPI_PHYSICAL_ADDRESS Address, UINT64* Value, UINT32 Width)
{
    return AccessPhysicalMemory(Address, Value, Width, false);
}

pageable ACPI_STATUS AcpiOsWriteMemory(ACPI_PHYSICAL_ADDRESS Address, UINT64 Value, UINT32 Width)
{
    return AccessPhysicalMemory(Address, &Value, Width, true);
}

pageable void* AcpiOsAllocate(ACPI_SIZE Size)
{
    return AllocHeap(Size);
}

pageable void AcpiOsFree(void* Memory)
{
    FreeHeap(Memory);
}

/* ---- threads and deferred work ---- */

pageable ACPI_THREAD_ID AcpiOsGetThreadId(void)
{
    /*
     * It has to be different for every thread, and not 0: ACPICA uses it to tell whose an AML Mutex is, and so to decide
     * whether the thread asking for it already has it.
     */
    return (ACPI_THREAD_ID) (size_t) KeGetCurrentThread();
}

pageable ACPI_STATUS AcpiOsExecute(ACPI_EXECUTE_TYPE Type, ACPI_OSD_EXEC_CALLBACK Function, void* Context)
{
    (void) Type;
    if (Function == NULL) {
        return AE_BAD_PARAMETER;
    }
    return AcpicaQueueWork(Function, Context) ? AE_OK : AE_NO_MEMORY;
}

pageable void AcpiOsWaitEventsComplete(void)
{
    AcpicaWaitUntilIdle();
}

/* ---- semaphores ---- */

/*
 * A kernel semaphore's count is how many units are taken (0 is all available), not how many are free, so that is
 * what 'initial' is below. ACPICA's "unlimited" is 0xFFFFFFFF.
 */
pageable ACPI_STATUS AcpiOsCreateSemaphore(UINT32 MaxUnits, UINT32 InitialUnits, ACPI_SEMAPHORE* OutHandle)
{
    if (OutHandle == NULL || MaxUnits == 0 || InitialUnits > MaxUnits) {
        return AE_BAD_PARAMETER;
    }

    int max = MaxUnits > 0x7FFFFFFF ? 0x7FFFFFFF : (int) MaxUnits;
    int initial = InitialUnits > 0x7FFFFFFF ? 0x7FFFFFFF : (int) InitialUnits;
    struct sem* sem = KeCreateSem(max, max - initial);
    if (sem == NULL) {
        return AE_NO_MEMORY;
    }
    *OutHandle = sem;
    return AE_OK;
}

pageable ACPI_STATUS AcpiOsDeleteSemaphore(ACPI_SEMAPHORE Handle)
{
    if (Handle == NULL) {
        return AE_BAD_PARAMETER;
    }
    KeDerefObject(Handle);
    return AE_OK;
}

pageable ACPI_STATUS AcpiOsWaitSemaphore(ACPI_SEMAPHORE Handle, UINT32 Units, UINT16 Timeout)
{
    if (Handle == NULL || Units != 1) {
        /* ACPICA only ever takes one. */
        return AE_BAD_PARAMETER;
    }

    /* 0 is "don't wait" (which the kernel's TIMEOUT_INSTANT is too), and 0xFFFF is "for as long as it takes". */
    int64_t timeout = Timeout == ACPI_WAIT_FOREVER ? TIMEOUT_INFINITE : (int64_t) MS_TO_NS(Timeout);
    int res = KeAcquireSem(Handle, timeout);
    if (res == 0) {
        return AE_OK;
    }
    return (res == EAGAIN || res == ETIMEDOUT) ? AE_TIME : AE_ERROR;
}

pageable ACPI_STATUS AcpiOsSignalSemaphore(ACPI_SEMAPHORE Handle, UINT32 Units)
{
    if (Handle == NULL || Units != 1) {
        return AE_BAD_PARAMETER;
    }

    /* The checked one doesn't let the count go past what the semaphore was made with. */
    return KeReleaseSemChecked(Handle) == 0 ? AE_OK : AE_LIMIT;
}

/* ---- "spinlocks" ---- */

/*
 * These are the things that ACPICA calls spinlocks, and they're mutexes, for the reason that is at the top of the file.
 * A real spinlock would keep interrupts off for as long as it's held, and ACPICA does things (touch memory that can be
 * paged out, wait for hardware, call back into us) with them held.
 *
 * The flags that are given back are for a lock that saves the interrupt state, and there's none here.
 */
pageable ACPI_STATUS AcpiOsCreateLock(ACPI_SPINLOCK* OutHandle)
{
    if (OutHandle == NULL) {
        return AE_BAD_PARAMETER;
    }
    struct mutex* mutex = KeCreateMutex();
    if (mutex == NULL) {
        return AE_NO_MEMORY;
    }
    *OutHandle = mutex;
    return AE_OK;
}

pageable void AcpiOsDeleteLock(ACPI_SPINLOCK Handle)
{
    if (Handle != NULL) {
        KeDerefObject(Handle);
    }
}

pageable ACPI_CPU_FLAGS AcpiOsAcquireLock(ACPI_SPINLOCK Handle)
{
    KeAcquireMutex(Handle, TIMEOUT_INFINITE);
    return 0;
}

pageable void AcpiOsReleaseLock(ACPI_SPINLOCK Handle, ACPI_CPU_FLAGS Flags)
{
    (void) Flags;
    KeReleaseMutex(Handle);
}

/* ---- interrupts ---- */

pageable ACPI_STATUS AcpiOsInstallInterruptHandler(UINT32 InterruptLevel, ACPI_OSD_HANDLER Handler, void* Context)
{
    return AcpicaAddSciHandler(InterruptLevel, Handler, Context);
}

pageable ACPI_STATUS AcpiOsRemoveInterruptHandler(UINT32 InterruptNumber, ACPI_OSD_HANDLER Handler)
{
    return AcpicaRemoveSciHandler(InterruptNumber, Handler);
}

/* ---- messages ---- */

pageable void AcpiOsVprintf(const char* format, va_list args)
{
    if (format == NULL) {
        return;
    }
    char buffer[256];
    AcpicaVsnprintf(buffer, sizeof(buffer), format, args);
    KeLogPrintf("%s", buffer);
}

pageable void AcpiOsPrintf(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    AcpiOsVprintf(format, args);
    va_end(args);
}

/* ---- sleeping ---- */

pageable ACPI_STATUS AcpiOsEnterSleep(UINT8 SleepState, UINT32 RegaValue, UINT32 RegbValue)
{
    /* This is a chance for the OS to do something (or stop it) just before ACPICA writes the registers. We've nothing. */
    (void) SleepState;
    (void) RegaValue;
    (void) RegbValue;
    return AE_OK;
}
