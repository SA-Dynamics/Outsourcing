#include "rtc.h"

/*==============================================================================
 *  rtc.c  ——  MCU 侧 RTC 驱动
 *
 *  硬件：PC14/PC15 接 32.768kHz 晶振（CubeMX 中已配成 LSE），VBAT 由
 *        BAT54C + 电池供电，掉电后 RTC 继续走时。
 *
 *  【预分频】
 *      LSE: 32768 / (Asynch+1) / (Synch+1) = 32768 / 128 / 256 = 1Hz
 *      LSI: 32000 / 128 / 250 = 1Hz（降级时近似值）
 *
 *  【注意】HAL_RTC_Init 只在“日历尚未初始化”时才写 PRER；
 *  电池保持期间修改预分频不会生效，也不应该生效（不能重置用户时间）。
 *============================================================================*/

RTC_HandleTypeDef hrtc;

/* 1 = 已降级为 LSI */
static uint8_t s_u8UsingLsi = 0U;


/*------------------------------------------------------------------------------
 *  日期合法性检查与辅助
 *----------------------------------------------------------------------------*/
static uint8_t RtcIsLeapYear(uint16_t u16Year)
{
    if ((u16Year % 4U) != 0U)
    {
        return 0U;
    }
    if ((u16Year % 100U) != 0U)
    {
        return 1U;
    }
    return ((u16Year % 400U) == 0U) ? 1U : 0U;
}


static uint8_t RtcDaysInMonth(uint16_t u16Year, uint8_t u8Month)
{
    static const uint8_t s_au8Days[12] =
    {
        31U, 28U, 31U, 30U, 31U, 30U, 31U, 31U, 30U, 31U, 30U, 31U
    };

    if ((u8Month < 1U) || (u8Month > 12U))
    {
        return 0U;
    }
    if ((u8Month == 2U) && (RtcIsLeapYear(u16Year) != 0U))
    {
        return 29U;
    }
    return s_au8Days[u8Month - 1U];
}


/* 蔡勒变形：返回 1=周一 ... 7=周日（RTC_WEEKDAY_MONDAY..SUNDAY） */
static uint8_t RtcWeekDay(uint16_t u16Year, uint8_t u8Month, uint8_t u8Day)
{
    static const uint8_t s_au8T[12] =
    {
        0U, 3U, 2U, 5U, 0U, 3U, 5U, 1U, 4U, 6U, 2U, 4U
    };
    uint16_t u16Y;
    uint8_t  u8W;

    u16Y = u16Year;
    if (u8Month < 3U)
    {
        u16Y--;
    }
    u8W = (uint8_t)((u16Y + (u16Y / 4U) - (u16Y / 100U) + (u16Y / 400U)
                    + s_au8T[u8Month - 1U] + u8Day) % 7U);   /* 0=周日 */
    if (u8W == 0U)
    {
        return 7U;
    }
    return u8W;
}


static uint8_t RtcValidate(uint8_t u8Year2, uint8_t u8Month, uint8_t u8Day,
                           uint8_t u8Hour, uint8_t u8Min, uint8_t u8Sec)
{
    uint16_t u16Year;

    if (u8Year2 > 99U)
    {
        return 0U;
    }
    u16Year = (uint16_t)(2000U + (uint16_t)u8Year2);
    if ((u8Month < 1U) || (u8Month > 12U))
    {
        return 0U;
    }
    if ((u8Day < 1U) || (u8Day > RtcDaysInMonth(u16Year, u8Month)))
    {
        return 0U;
    }
    if ((u8Hour > 23U) || (u8Min > 59U) || (u8Sec > 59U))
    {
        return 0U;
    }
    return 1U;
}


static void RtcWriteInternal(uint8_t u8Year2, uint8_t u8Month, uint8_t u8Day,
                             uint8_t u8Hour, uint8_t u8Min, uint8_t u8Sec)
{
    RTC_TimeTypeDef sTime;
    RTC_DateTypeDef sDate;

    sDate.Year    = u8Year2;
    sDate.Month   = u8Month;
    sDate.Date    = u8Day;
    sDate.WeekDay = RtcWeekDay((uint16_t)(2000U + u8Year2), u8Month, u8Day);
    (void)HAL_RTC_SetDate(&hrtc, &sDate, RTC_FORMAT_BIN);

    sTime.Hours          = u8Hour;
    sTime.Minutes        = u8Min;
    sTime.Seconds        = u8Sec;
    sTime.TimeFormat     = RTC_HOURFORMAT_24;
    sTime.SubSeconds     = 0U;
    sTime.SecondFraction = 255U;
    sTime.DayLightSaving = RTC_DAYLIGHTSAVING_NONE;
    sTime.StoreOperation = RTC_STOREOPERATION_RESET;
    (void)HAL_RTC_SetTime(&hrtc, &sTime, RTC_FORMAT_BIN);
}


/* 首次上电（备份域被复位）时，日历寄存器是 2000-01-01 00:00:00 左右；
 * 这里给一个确定、可见的默认时间，等 HMI 校时后会被覆盖。 */
static void RtcSetDefaultIfNeeded(void)
{
    RTC_TimeTypeDef sTime;
    RTC_DateTypeDef sDate;

    /* HAL 要求先读 Time 再读 Date；备份域首次上电时年份/月份为 0 */
    if (HAL_RTC_GetTime(&hrtc, &sTime, RTC_FORMAT_BIN) != HAL_OK)
    {
        return;
    }
    if (HAL_RTC_GetDate(&hrtc, &sDate, RTC_FORMAT_BIN) != HAL_OK)
    {
        return;
    }
    if ((sDate.Year == 0U) || (sDate.Month == 0U))
    {
        RtcWriteInternal(26U, 1U, 1U, 0U, 0U, 0U);
    }
}


/*------------------------------------------------------------------------------
 *  初始化
 *----------------------------------------------------------------------------*/
void MX_RTC_Init(void)
{
    hrtc.Instance          = RTC;
    hrtc.Init.HourFormat   = RTC_HOURFORMAT_24;
    hrtc.Init.AsynchPrediv = 127U;      /* LSE 默认分频；MspInit 里可能按 LSI 调整 */
    hrtc.Init.SynchPrediv  = 255U;
    hrtc.Init.OutPut       = RTC_OUTPUT_DISABLE;
    hrtc.Init.OutPutPolarity = RTC_OUTPUT_POLARITY_HIGH;
    hrtc.Init.OutPutType   = RTC_OUTPUT_TYPE_OPENDRAIN;

    if (HAL_RTC_Init(&hrtc) != HAL_OK)
    {
        /* RTC 初始化失败不阻塞整机运行（无时间戳仍可清洗），只记录降级状态 */
        s_u8UsingLsi = 1U;
        return;
    }

    RtcSetDefaultIfNeeded();
}


/*------------------------------------------------------------------------------
 *  HAL MSP：时钟源选择 + 分频设置
 *
 *  HAL_RTC_Init 会在写 PRER 之前调用本函数，所以在这里修改
 *  hrtc.Init.AsynchPrediv / SynchPrediv 是生效的（仅首次日历初始化时）。
 *----------------------------------------------------------------------------*/
void HAL_RTC_MspInit(RTC_HandleTypeDef *rtcHandle)
{
    uint32_t u32Start;

    if (rtcHandle->Instance == RTC)
    {
        __HAL_RCC_PWR_CLK_ENABLE();
        HAL_PWR_EnableBkUpAccess();

        /* 先尝试 LSE（外部 32.768kHz，精度高）。
         * 这里不用 HAL_RCC_OscConfig（内部固定等 LSE_STARTUP_TIMEOUT=5s，
         * 晶振异常时会拖慢上电），改为最多等 1.5s。 */
        __HAL_RCC_LSE_CONFIG(RCC_LSE_ON);
        u32Start = HAL_GetTick();
        while ((__HAL_RCC_GET_FLAG(RCC_FLAG_LSERDY) == 0U) &&
               ((uint32_t)(HAL_GetTick() - u32Start) < 1500U))
        {
        }

        if (__HAL_RCC_GET_FLAG(RCC_FLAG_LSERDY) != 0U)
        {
            __HAL_RCC_RTC_CONFIG(RCC_RTCCLKSOURCE_LSE);
            rtcHandle->Init.AsynchPrediv = 127U;
            rtcHandle->Init.SynchPrediv  = 255U;
            s_u8UsingLsi = 0U;
        }
        else
        {
            /* LSE 起振失败（晶振坏/未焊/负载不对）→ 降级 LSI，保证有走时 */
            __HAL_RCC_LSI_ENABLE();
            u32Start = HAL_GetTick();
            while ((__HAL_RCC_GET_FLAG(RCC_FLAG_LSIRDY) == 0U) &&
                   ((uint32_t)(HAL_GetTick() - u32Start) < 100U))
            {
            }
            __HAL_RCC_RTC_CONFIG(RCC_RTCCLKSOURCE_LSI);
            rtcHandle->Init.AsynchPrediv = 127U;
            rtcHandle->Init.SynchPrediv  = 249U;    /* 32000/128/250 = 1Hz */
            s_u8UsingLsi = 1U;
        }

        __HAL_RCC_RTC_ENABLE();
    }
}


void HAL_RTC_MspDeInit(RTC_HandleTypeDef *rtcHandle)
{
    if (rtcHandle->Instance == RTC)
    {
        __HAL_RCC_RTC_DISABLE();
    }
}


/*------------------------------------------------------------------------------
 *  对外接口
 *----------------------------------------------------------------------------*/
uint8_t RtcSetDateTime(uint8_t u8Year2, uint8_t u8Month, uint8_t u8Day,
                       uint8_t u8Hour, uint8_t u8Min, uint8_t u8Sec)
{
    if (!RtcValidate(u8Year2, u8Month, u8Day, u8Hour, u8Min, u8Sec))
    {
        return 0U;
    }

    RtcWriteInternal(u8Year2, u8Month, u8Day, u8Hour, u8Min, u8Sec);
    return 1U;
}


uint8_t RtcGetDateTime(uint8_t *pYear2, uint8_t *pMonth, uint8_t *pDay,
                       uint8_t *pHour, uint8_t *pMin, uint8_t *pSec)
{
    RTC_TimeTypeDef sTime;
    RTC_DateTypeDef sDate;

    /* HAL 要求先读 Time 再读 Date，才能解锁影子寄存器 */
    if (HAL_RTC_GetTime(&hrtc, &sTime, RTC_FORMAT_BIN) != HAL_OK)
    {
        return 0U;
    }
    if (HAL_RTC_GetDate(&hrtc, &sDate, RTC_FORMAT_BIN) != HAL_OK)
    {
        return 0U;
    }

    if (pYear2 != 0) { *pYear2 = sDate.Year; }
    if (pMonth != 0) { *pMonth = sDate.Month; }
    if (pDay   != 0) { *pDay   = sDate.Date; }
    if (pHour  != 0) { *pHour  = sTime.Hours; }
    if (pMin   != 0) { *pMin   = sTime.Minutes; }
    if (pSec   != 0) { *pSec   = sTime.Seconds; }
    return 1U;
}


uint8_t RtcIsLseRunning(void)
{
    return (s_u8UsingLsi == 0U) ? 1U : 0U;
}
