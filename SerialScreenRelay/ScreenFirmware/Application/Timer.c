#include "Timer.h"

/**
  * @brief  从systick中获取当前ms数
  * @param  None
  * @retval 当前已运行的ms数
  */
u32 GetCurTimerCount(void)
{
	return GetTick();
}


/**
  * @brief  重置用户的Timer计数
  * @param  None
  * @retval None
  */
void ResetTimerCount(u32 *pCount)
{
	*pCount = GetTick();
}


/**
  * @brief  获取两次Timer计数的差值
  * @param  None
  * @retval Timer计数差值, 单位ms
  */
u32 GetTimerTickDelta(const u32 u32LastCount, const u32 u32CurCount)
{
    u32 u32Delta = 0;
    u32Delta = (u32CurCount >= u32LastCount) ? (u32CurCount - u32LastCount) : (0XFFFFFFFF - u32LastCount + u32CurCount + 1);
    
    return u32Delta;
}


///**
//  * @brief  重置用户的Timer计数
//  * @param  None
//  * @retval None
//  */
//void ResetTimerCountUs(uint32_t *pCountUs)
//{
//	*pCountUs = htim1.Instance->CNT;
//}


///**
//  * @brief  从用户定义的tim中获取当前us数
//  * @param  None
//  * @retval 当前已运行的us计数
//  */
//uint32_t GetCurTimerCountUs(void)
//{
//  return htim1.Instance->CNT;
//}


///**
//  * @brief  获取两次Timer计数的差值
//  * @param  None
//  * @retval Timer计数差值, 单位us
//  */
//uint32_t GetTimerTickDeltaUs(const uint32_t u32LastCount, const uint32_t u32CurCount)
//{
//    uint32_t u32Delta = 0;
//    u32Delta = (u32CurCount >= u32LastCount) ? (u32CurCount - u32LastCount) : (0xFFFFFFFF - u32LastCount + u32CurCount + 1);
//    
//    return u32Delta;
//}

