#ifndef TIMER_H
#define TIMER_H

#include "sys.h"

u32 GetCurTimerCount(void);
void ResetTimerCount(u32 *pCount);
u32 GetTimerTickDelta(const u32 u32LastCount, const u32 u32CurCount);

//void ResetTimerCountUs(uint32_t *pCountUs);
//uint32_t GetCurTimerCountUs(void);
//uint32_t GetTimerTickDeltaUs(const uint32_t u32LastCount, const uint32_t u32CurCount);

#endif
