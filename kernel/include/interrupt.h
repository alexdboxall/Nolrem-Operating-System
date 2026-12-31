#pragma once

#include <stdint.h>
#include <arch.h>

void KeHandleInterrupt(int num, irqcontext_t ctxt);
void KeRegisterInterruptHandler(int num, void(*handler)(irqcontext_t));

void KeAcquireIrqPrevent(void);
void KeReleaseIrqPrevent(void);

/* For the idle loop only: see irqctrl.c. */
uint32_t KeOpenIrqsForIdle(void);
void KeCloseIrqsAfterIdle(uint32_t held);