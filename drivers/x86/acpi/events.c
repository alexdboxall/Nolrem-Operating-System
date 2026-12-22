#include "glue.h"
#include <common.h>
#include <log.h>

/*
 * The things that happen to the machine that the OS is meant to answer: the power button, the sleep button, and (on a
 * laptop) the lid. Each of them can be wired in two ways, and it is the firmware's choice:
 *
 *  - "Fixed hardware": a bit in the ACPI registers, which ACPICA turns into a call to a handler. The FADT says if the
 *    machine has these (a flag that is clear), and a machine with them will not describe them in the AML.
 *  - A device in the AML (PNP0C0C, PNP0C0E and PNP0C0D), which the firmware tells us about with a Notify(): its value
 *    is 0x80 for "it happened". The lid has no fixed form; whether it is open is a method on the device, _LID.
 *
 * Either way it ends up in AcpicaRaise(), which is where the rest of the system gets told.
 */

#define NOTIFY_STATUS_CHANGED   0x80

static acpica_event_handler_t event_handler;

pageable void AcpicaSetEventHandler(acpica_event_handler_t handler) {
    event_handler = handler;
}

static pageable void AcpicaRaise(enum acpica_event event) {
    switch (event) {
    case ACPICA_EVENT_POWER_BUTTON: KeLogPrintf("acpi: power button\n"); break;
    case ACPICA_EVENT_SLEEP_BUTTON: KeLogPrintf("acpi: sleep button\n"); break;
    case ACPICA_EVENT_LID_OPENED:   KeLogPrintf("acpi: lid opened\n"); break;
    case ACPICA_EVENT_LID_CLOSED:   KeLogPrintf("acpi: lid closed\n"); break;
    }

    acpica_event_handler_t handler = event_handler;
    if (handler != NULL) {
        handler(event);
    }
}

/* ---- fixed hardware buttons ---- */

indirect static pageable UINT32 PowerButtonFixedHandler(void* context) {
    (void) context;
    AcpicaRaise(ACPICA_EVENT_POWER_BUTTON);
    return ACPI_INTERRUPT_HANDLED;
}

indirect static pageable UINT32 SleepButtonFixedHandler(void* context) {
    (void) context;
    AcpicaRaise(ACPICA_EVENT_SLEEP_BUTTON);
    return ACPI_INTERRUPT_HANDLED;
}

static pageable bool InstallFixedButton(UINT32 event, ACPI_EVENT_HANDLER handler, const char* name) {
    ACPI_STATUS status = AcpiInstallFixedEventHandler(event, handler, NULL);
    if (ACPI_FAILURE(status)) {
        KeLogPrintf("acpi: couldn't install the %s handler: %s\n", name, AcpiFormatException(status));
        return false;
    }

    /* Whatever is in the status bit is from before we were listening. */
    AcpiClearEvent(event);
    status = AcpiEnableEvent(event, 0);
    if (ACPI_FAILURE(status)) {
        KeLogPrintf("acpi: couldn't enable the %s: %s\n", name, AcpiFormatException(status));
        return false;
    }
    return true;
}

/* ---- buttons that are devices ---- */

indirect static pageable void PowerButtonNotify(ACPI_HANDLE device, UINT32 value, void* context) {
    (void) device;
    (void) context;
    if (value == NOTIFY_STATUS_CHANGED) {
        AcpicaRaise(ACPICA_EVENT_POWER_BUTTON);
    }
}

indirect static pageable void SleepButtonNotify(ACPI_HANDLE device, UINT32 value, void* context) {
    (void) device;
    (void) context;
    if (value == NOTIFY_STATUS_CHANGED) {
        AcpicaRaise(ACPICA_EVENT_SLEEP_BUTTON);
    }
}

/* -1: not known, 0: closed, 1: open */
static int lid_state = -1;

/* Whether the lid is open: 1, 0, or -1 if the machine wouldn't say. */
static pageable int QueryLid(ACPI_HANDLE lid) {
    ACPI_OBJECT result;
    ACPI_BUFFER buffer = { sizeof(result), &result };
    ACPI_STATUS status = AcpiEvaluateObjectTyped(lid, "_LID", NULL, &buffer, ACPI_TYPE_INTEGER);
    if (ACPI_FAILURE(status)) {
        KeLogPrintf("acpi: _LID failed: %s\n", AcpiFormatException(status));
        return -1;
    }
    return result.Integer.Value != 0;
}

indirect static pageable void LidNotify(ACPI_HANDLE lid, UINT32 value, void* context) {
    (void) context;
    if (value != NOTIFY_STATUS_CHANGED) {
        return;
    }

    /*
     * The notification doesn't say which way it went, as it is only that the state has changed, so ask. And it is
     * not unheard of for the firmware to send it twice, or when nothing is different.
     */
    int state = QueryLid(lid);
    if (state < 0 || state == lid_state) {
        return;
    }
    lid_state = state;
    AcpicaRaise(state ? ACPICA_EVENT_LID_OPENED : ACPICA_EVENT_LID_CLOSED);
}

struct button_kind {
    ACPI_NOTIFY_HANDLER handler;
    bool is_lid;
};

static pageablerodata const struct button_kind power_button_kind = { PowerButtonNotify, false };
static pageablerodata const struct button_kind sleep_button_kind = { SleepButtonNotify, false };
static pageablerodata const struct button_kind lid_kind = { LidNotify, true };

indirect static pageable ACPI_STATUS HandleButtonDevice(ACPI_HANDLE device, UINT32 level, void* context, void** result) {
    (void) level;
    (void) result;
    const struct button_kind* kind = context;
    ACPI_STATUS status = AcpiInstallNotifyHandler(device, ACPI_DEVICE_NOTIFY, kind->handler, NULL);
    if (ACPI_FAILURE(status)) {
        KeLogPrintf("acpi: couldn't install a Notify handler: %s\n", AcpiFormatException(status));
    }
    if (kind->is_lid) {
        lid_state = QueryLid(device);
        KeLogPrintf("acpi: the lid is %s\n", lid_state < 0 ? "in an unknown state" : (lid_state ? "open" : "closed"));
    }
    return AE_OK;
}

/* ---- setting it all up ---- */

/*
 * Has to be after the namespace is loaded (AcpiInitializeObjects()), so that the devices are there to be found, and
 * before AcpiUpdateAllGpes(), so that what the firmware raises through a GPE (which is how the lid gets to us) has
 * a handler waiting.
 */
pageable void AcpicaInitEvents(void) {
    if (!(AcpiGbl_FADT.Flags & ACPI_FADT_POWER_BUTTON)) {
        InstallFixedButton(ACPI_EVENT_POWER_BUTTON, PowerButtonFixedHandler, "power button");
    } else {
        AcpiGetDevices("PNP0C0C", HandleButtonDevice, (void*) &power_button_kind, NULL);
    }

    if (!(AcpiGbl_FADT.Flags & ACPI_FADT_SLEEP_BUTTON)) {
        InstallFixedButton(ACPI_EVENT_SLEEP_BUTTON, SleepButtonFixedHandler, "sleep button");
    } else {
        AcpiGetDevices("PNP0C0E", HandleButtonDevice, (void*) &sleep_button_kind, NULL);
    }

    /* A lid is always a device. There may be none. */
    AcpiGetDevices("PNP0C0D", HandleButtonDevice, (void*) &lid_kind, NULL);
}
