#pragma once

#include "CLIPDRAW/api.h"

#define CHARGE_TO_CURRENT    0
#define CHARGE_TO_ELSE       1
#define CHARGE_TO_KERNEL     2
#define CHARGE_TO_IDLE       3

struct thread;
void KeChargeToFromNow(int who, struct thread* elsethr, bool lock);

void KeAcquireScheduler(void);
void KeReleaseScheduler(void);
void KeSchedule(void);

void KeInitScheduler(void);
void KeLowPriorityBackgroundThread(void*);
bool KeIsSchedulingInitialised(void);

void KeAssertSchedulerHeld(void);
void KePostMessageIrq(struct msg msg);
void KeProcessIrqPostMessage(void);

void KeBeginNewThread(void);

uint64_t KeGetTimeSpentInSystem(void);
uint64_t KeGetTimeSpentInIdle(void);