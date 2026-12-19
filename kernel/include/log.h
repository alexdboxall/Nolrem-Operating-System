#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

void KeInitLog(void);
void KeLogPrintf(const char* format, ...);

/* Mutes or unmutes everything KeLogPrintf prints. Returns what it was before. */
bool KeLogSetMuted(bool muted);

/* Totals since boot: calls to KeLogPrintf, characters sent, and time spent in it (performance counter ticks, low 32 bits). */
void KeGetLogStats(uint32_t* calls, uint32_t* chars, uint32_t* ticks);
