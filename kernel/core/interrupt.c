#include <arch.h>
#include <common.h>
#include <log.h>

static void(*irq_handlers[16])(irqcontext_t) = {0};

void KeHandleInterrupt(int num, irqcontext_t ctxt) {
    if (irq_handlers[num] != NULL) {
        irq_handlers[num](ctxt);
    }
}

export pageable void KeRegisterInterruptHandler(int num, void(*handler)(irqcontext_t)) {
    irq_handlers[num] = handler;
}