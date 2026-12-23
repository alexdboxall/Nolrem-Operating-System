#pragma once

/*
 * What the parts of ACPI.SYS that are not ACPICA share: os.c (the layer that ACPICA calls into), worker.c (the thread
 * that runs ACPICA's deferred work), events.c (the buttons and lid), init.c (starting it all up), and the small helpers.
 */

#include "acpi.h"
#include <stdarg.h>
#include <stddef.h>

/*
 * ACPICA runs the AML interpreter, which recurses once for every method that calls another, and the kernel only gives a
 * thread the one page of stack that it starts with (see KeEnsureKernelStack()). So every thread that goes into ACPICA has
 * to make room first. The threads here are made with ACPICA_STACK_SIZE of address space, and ask for ACPICA_STACK_NEEDED
 * of it to be backed up front. Anything else that calls into ACPICA from another thread (something that wants the battery
 * level, say) has to call AcpicaEnterStack() first.
 */
#define ACPICA_STACK_SIZE       (64 * 1024)
#define ACPICA_STACK_NEEDED     (24 * 1024)

int AcpicaEnterStack(void);

/*
 * worker.c: the thread that runs ACPICA's interrupt handler and the work that it asks to have deferred. The interrupt
 * handler can't run in a real interrupt (see there), so the SCI is "caught" and then handled by that thread.
 */
bool AcpicaStartWorker(void);

/* Ends the worker thread (it only has to have been started), and waits until it is gone. Nothing more may be queued or raised. */
void AcpicaStopWorker(void);

/*
 * For the thread that started ACPICA, when it has failed and the module is not wanted: asks for the module to be closed
 * (see KeRequestModuleUnload()), and ends the calling thread. Doesn't return. Only for when ACPICA has put nothing into the
 * kernel that would be left pointing at the module's code (an interrupt handler).
 */
_Noreturn void AcpicaUnloadAndTerminate(void);
bool AcpicaIsWorkerThread(void);
bool AcpicaQueueWork(ACPI_OSD_EXEC_CALLBACK function, void* context);
void AcpicaWaitUntilIdle(void);
ACPI_STATUS AcpicaAddSciHandler(UINT32 irq, ACPI_OSD_HANDLER handler, void* context);
ACPI_STATUS AcpicaRemoveSciHandler(UINT32 irq, ACPI_OSD_HANDLER handler);

/* printf.c: the subset of vsnprintf() that ACPICA's messages use. */
int AcpicaVsnprintf(char* out, size_t size, const char* format, va_list args);

/* events.c */
void AcpicaInitEvents(void);

/* init.c */
/* Doesn't return if it works. */
void AcpicaPowerOff(void);

/*
 * What the buttons and the lid can tell the rest of the system. Whatever is registered with AcpicaSetEventHandler() is
 * called from ACPI.SYS's worker thread (so it may block, but should not for long, as ACPICA's other work waits behind it).
 */
enum acpica_event {
    ACPICA_EVENT_POWER_BUTTON,
    ACPICA_EVENT_SLEEP_BUTTON,
    ACPICA_EVENT_LID_OPENED,
    ACPICA_EVENT_LID_CLOSED,
};

typedef void (*acpica_event_handler_t)(enum acpica_event event);
void AcpicaSetEventHandler(acpica_event_handler_t handler);
