#include "clean_process.h"
#include "device_io.h"
#include "screen_link.h"
#include "main.h"

/*==============================================================================
 *  clean_process.c  ——  胶球在线清洗主流程状态机
 *
 *  状态流转（自动模式，运行开关 PC2=1）：
 *
 *      INIT_LAUNCH -> INIT_COLLECT -> STANDBY
 *                                     |
 *            (自动+运行)              v
 *      LAUNCH_OPEN -> LAUNCH_HOLD -> LAUNCH_CLOSE
 *          -> COLLECT_OPEN -> COLLECT_HOLD -> COLLECT_CLOSE
 *          -> INTERVAL(倒计时，仅自动) -> 下一轮 LAUNCH_OPEN
 *
 *      任何到位超时 -> FAULT（两阀断开、报警输出；运行开关打到停止后清除）
 *
 *  定时都基于 HAL_GetTick()（1ms），比较一律用差值，天数为 u32 回绕安全。
 *============================================================================*/

/* 超时默认值（配置为 0 时的兜底，与 HMI 默认值一致） */
#define CP_DEF_LAUNCH_TIMEOUT_S     30U
#define CP_DEF_COLLECT_TIMEOUT_S    35U

/* 状态编码 */
typedef enum
{
    ST_INIT_LAUNCH = 0,
    ST_INIT_COLLECT,
    ST_STANDBY,
    ST_LAUNCH_OPEN,
    ST_LAUNCH_HOLD,
    ST_LAUNCH_CLOSE,
    ST_COLLECT_OPEN,
    ST_COLLECT_HOLD,
    ST_COLLECT_CLOSE,
    ST_INTERVAL,
    ST_FAULT
} CleanState_e;

/* 运行模式（与 SCREEN_ID_RUN_MODE 一致） */
#define CP_MODE_REMOTE      0U
#define CP_MODE_MANUAL      1U
#define CP_MODE_AUTO        2U

/* 运行状态 */
static uint8_t  s_u8State;
static uint8_t  s_u8ActiveMode;         /* 锁存的模式（自动运行中不被 HMI 切换） */
static uint32_t s_u32StateTick;         /* 进入当前状态的时刻 */
static uint32_t s_u32HoldStartTick;     /* 发球/收球保持开始时刻（测时长） */
static uint32_t s_u32CountdownTick;     /* 倒计时秒节拍 */
static uint32_t s_u32LastRunTick;       /* 10ms 调度节拍 */
static uint16_t s_u16CountdownSec;      /* 间隔剩余秒数 */

/* 手动模式开阀超时保护 */
static uint8_t  s_u8ManLaunchCmd;
static uint8_t  s_u8ManCollectCmd;
static uint32_t s_u32ManLaunchTick;
static uint32_t s_u32ManCollectTick;

/* 统计与报告 */
static uint16_t s_u16LaunchCount;
static uint16_t s_u16CleanTotal;
static uint16_t s_u16LastLaunchTime;
static uint16_t s_u16LastCollectTime;
static CleanReport_t s_report;


/*------------------------------------------------------------------------------
 *  工具
 *----------------------------------------------------------------------------*/
static uint16_t CpCfgSec(uint8_t u8Idx)
{
    uint16_t u16Val;

    u16Val = ScreenLinkGetConfig(u8Idx);
    if (u16Val > 36000U)
    {
        u16Val = 36000U;
    }
    return u16Val;
}


static uint16_t CpLaunchTimeoutSec(void)
{
    uint16_t u16Val = CpCfgSec(SCREEN_CFG_LAUNCH_TIMEOUT);
    return (u16Val == 0U) ? CP_DEF_LAUNCH_TIMEOUT_S : u16Val;
}


static uint16_t CpCollectTimeoutSec(void)
{
    uint16_t u16Val = CpCfgSec(SCREEN_CFG_COLLECT_TIMEOUT);
    return (u16Val == 0U) ? CP_DEF_COLLECT_TIMEOUT_S : u16Val;
}


static uint8_t CpIsBusyState(uint8_t u8State)
{
    return ((u8State >= ST_LAUNCH_OPEN) && (u8State <= ST_COLLECT_CLOSE)) ? 1U : 0U;
}


static uint8_t CpStateToCode(uint8_t u8State)
{
    switch (u8State)
    {
    case ST_LAUNCH_OPEN:
        return CP_CODE_LAUNCH_OPEN;
    case ST_LAUNCH_HOLD:
        return CP_CODE_LAUNCH_FEED;
    case ST_LAUNCH_CLOSE:
        return CP_CODE_LAUNCH_CLOSE;
    case ST_COLLECT_OPEN:
        return CP_CODE_COLLECT_OPEN;
    case ST_COLLECT_HOLD:
        return CP_CODE_COLLECT_FEED;
    case ST_COLLECT_CLOSE:
        return CP_CODE_COLLECT_CLOSE;
    case ST_INTERVAL:
        return CP_CODE_INTERVAL;
    default:
        return CP_CODE_STANDBY;
    }
}


static void CpEnterState(uint8_t u8NewState)
{
    s_u8State      = u8NewState;
    s_u32StateTick = HAL_GetTick();
}


static void CpResetManualTimers(void)
{
    s_u8ManLaunchCmd  = 0U;
    s_u8ManCollectCmd = 0U;
    s_u32ManLaunchTick  = HAL_GetTick();
    s_u32ManCollectTick = HAL_GetTick();
}


static void CpEnterStandby(void)
{
    s_u16CountdownSec = 0U;
    s_u8ActiveMode    = 0xFFU;          /* 待机时允许重新同步 HMI 模式 */
    CpResetManualTimers();
    DeviceIoSetValve(0U, 0U);
    DeviceIoSetRunSignal(0U);
    CpEnterState(ST_STANDBY);
}


static void CpEnterFault(void)
{
    DeviceIoSetValve(0U, 0U);
    DeviceIoSetRunSignal(0U);
    CpEnterState(ST_FAULT);
}


/* 向上取整：剩余 1~60 秒显示 1 分钟，仅 0 秒显示 0（K1-4 规则） */
static uint16_t CpCountdownMinutes(uint16_t u16Sec)
{
    if (u16Sec == 0U)
    {
        return 0U;
    }
    return (uint16_t)((u16Sec + 59U) / 60U);
}


/*------------------------------------------------------------------------------
 *  初始化
 *----------------------------------------------------------------------------*/
void CleanProcessInit(void)
{
    s_u16LaunchCount      = 0U;
    s_u16CleanTotal       = 0U;
    s_u16LastLaunchTime   = 0U;
    s_u16LastCollectTime  = 0U;
    s_u16CountdownSec     = 0U;
    s_u32LastRunTick      = HAL_GetTick();
    s_u8ActiveMode        = 0xFFU;
    s_u32HoldStartTick    = s_u32LastRunTick;
    s_u32CountdownTick    = s_u32LastRunTick;
    CpResetManualTimers();

    /* 上电检查：从发球阀关点位开始 */
    CpEnterState(ST_INIT_LAUNCH);

    s_report.u8StateCode     = CP_CODE_STANDBY;
    s_report.u16CountdownMin = 0U;
    s_report.u16LaunchCount  = 0U;
    s_report.u16LaunchTime   = 0U;
    s_report.u16IntervalSec  = 0U;
    s_report.u16CollectTime  = 0U;
    s_report.u16CleanTotal   = 0U;
}


/*------------------------------------------------------------------------------
 *  主处理（10ms）
 *----------------------------------------------------------------------------*/
void CleanProcessProcess(void)
{
    uint32_t u32Now;
    const ScreenStatus_t *pStatus;
    uint8_t u8RunSwitch;
    uint8_t u8CommLost;
    uint8_t u8Mode;
    uint32_t u32Elapsed;
    uint32_t u32DeltaSec;
    uint32_t u32Tmp;
    uint8_t u8CmdL;
    uint8_t u8CmdC;

    u32Now = HAL_GetTick();
    if ((uint32_t)(u32Now - s_u32LastRunTick) < 10U)
    {
        return;
    }
    s_u32LastRunTick = u32Now;

    pStatus     = ScreenLinkGetStatus();
    u8RunSwitch = DeviceIoGetInput(DIO_IN_RUN_SWITCH);
    u8CommLost  = ScreenLinkIsCommLost();
    u8Mode      = pStatus->u8RunMode;

    /* ---- 0. 待机/上电检查期间同步 HMI 模式；运行中锁存（Q4） ---- */
    if ((s_u8State == ST_STANDBY) || (s_u8State == ST_INIT_LAUNCH) ||
        (s_u8State == ST_INIT_COLLECT))
    {
        s_u8ActiveMode = u8Mode;
    }

    /* ---- 1. 物理停止（PC2=0）：立即停止当前所有动作（Q6） ---- */
    if ((u8RunSwitch == 0U) && (s_u8State != ST_INIT_LAUNCH) &&
        (s_u8State != ST_INIT_COLLECT))
    {
        if (s_u8State != ST_STANDBY)
        {
            /* 运行中/间隔/故障 -> 立即回待机：关阀、清倒计时、清故障锁存 */
            CpEnterStandby();
        }
        else
        {
            /* 已处于待机：保持两阀断开，清掉手动命令计时 */
            DeviceIoSetValve(0U, 0U);
            DeviceIoSetRunSignal(0U);
            s_u16CountdownSec = 0U;
            CpResetManualTimers();
        }
    }

    /* ---- 2. 通信中断（3s）：终止自动/手动动作，保证安全 ---- */
    if ((u8CommLost != 0U) && (CpIsBusyState(s_u8State) != 0U))
    {
        CpEnterStandby();
    }
    if ((u8CommLost != 0U) && (s_u8State == ST_INTERVAL))
    {
        CpEnterStandby();
    }

    /* ---- 3. 状态机 ---- */
    switch (s_u8State)
    {
    case ST_INIT_LAUNCH:
        /* 上电检查：两阀都检查关点位（Q10）；先看发球阀 */
        DeviceIoSetValve(0U, 0U);
        if (DeviceIoGetInput(DIO_IN_LAUNCH_CLOSED) != 0U)
        {
            if (DeviceIoGetInput(DIO_IN_COLLECT_CLOSED) != 0U)
            {
                CpEnterState(ST_STANDBY);
            }
            else
            {
                CpEnterState(ST_INIT_COLLECT);
            }
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >=
                 ((uint32_t)CpLaunchTimeoutSec() * 1000UL))
        {
            CpEnterFault();
        }
        break;

    case ST_INIT_COLLECT:
        DeviceIoSetValve(0U, 0U);
        if (DeviceIoGetInput(DIO_IN_COLLECT_CLOSED) != 0U)
        {
            CpEnterState(ST_STANDBY);
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >=
                 ((uint32_t)CpCollectTimeoutSec() * 1000UL))
        {
            CpEnterFault();
        }
        break;

    case ST_STANDBY:
        DeviceIoSetRunSignal(0U);
        if ((u8RunSwitch != 0U) && (u8CommLost == 0U) &&
            (s_u8ActiveMode == CP_MODE_MANUAL))
        {
            /* 手动模式：HMI 0x1504/0x1506 直接开关阀 + 开到位超时保护（Q15） */
            u8CmdL = (pStatus->u8LaunchValveState != 0U) ? 1U : 0U;
            u8CmdC = (pStatus->u8CollectValveState != 0U) ? 1U : 0U;

            if (u8CmdL != s_u8ManLaunchCmd)
            {
                s_u8ManLaunchCmd  = u8CmdL;
                s_u32ManLaunchTick = u32Now;
            }
            if (u8CmdC != s_u8ManCollectCmd)
            {
                s_u8ManCollectCmd  = u8CmdC;
                s_u32ManCollectTick = u32Now;
            }

            if ((u8CmdL != 0U) && (DeviceIoGetInput(DIO_IN_LAUNCH_OPEN) == 0U) &&
                ((uint32_t)(u32Now - s_u32ManLaunchTick) >=
                 ((uint32_t)CpLaunchTimeoutSec() * 1000UL)))
            {
                CpEnterFault();
                break;
            }
            if ((u8CmdC != 0U) && (DeviceIoGetInput(DIO_IN_COLLECT_OPEN) == 0U) &&
                ((uint32_t)(u32Now - s_u32ManCollectTick) >=
                 ((uint32_t)CpCollectTimeoutSec() * 1000UL)))
            {
                CpEnterFault();
                break;
            }

            DeviceIoSetValve(u8CmdL, u8CmdC);
        }
        else
        {
            DeviceIoSetValve(0U, 0U);
            CpResetManualTimers();

            /* 自动模式 + 运行开关闭合：启动一轮清洗 */
            if ((u8RunSwitch != 0U) && (u8CommLost == 0U) &&
                (s_u8ActiveMode == CP_MODE_AUTO))
            {
                CpEnterState(ST_LAUNCH_OPEN);
            }
        }
        break;

    case ST_LAUNCH_OPEN:
        DeviceIoSetValve(1U, 0U);
        if (DeviceIoGetInput(DIO_IN_LAUNCH_OPEN) != 0U)
        {
            s_u32HoldStartTick = u32Now;
            CpEnterState(ST_LAUNCH_HOLD);
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >=
                 ((uint32_t)CpLaunchTimeoutSec() * 1000UL))
        {
            CpEnterFault();
        }
        break;

    case ST_LAUNCH_HOLD:
        DeviceIoSetValve(1U, 0U);
        if ((uint32_t)(u32Now - s_u32StateTick) >=
            ((uint32_t)CpCfgSec(SCREEN_CFG_LAUNCH_TIME) * 1000UL))
        {
            CpEnterState(ST_LAUNCH_CLOSE);
        }
        break;

    case ST_LAUNCH_CLOSE:
        DeviceIoSetValve(0U, 0U);
        if (DeviceIoGetInput(DIO_IN_LAUNCH_CLOSED) != 0U)
        {
            u32Elapsed = (uint32_t)(u32Now - s_u32HoldStartTick) / 1000UL;
            if (u32Elapsed > 65535UL)
            {
                u32Elapsed = 65535UL;
            }
            s_u16LastLaunchTime = (uint16_t)u32Elapsed;
            if (s_u16LaunchCount < 0xFFFFU)
            {
                s_u16LaunchCount++;
            }
            CpEnterState(ST_COLLECT_OPEN);
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >=
                 ((uint32_t)CpLaunchTimeoutSec() * 1000UL))
        {
            CpEnterFault();
        }
        break;

    case ST_COLLECT_OPEN:
        DeviceIoSetValve(0U, 1U);
        if (DeviceIoGetInput(DIO_IN_COLLECT_OPEN) != 0U)
        {
            s_u32HoldStartTick = u32Now;
            CpEnterState(ST_COLLECT_HOLD);
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >=
                 ((uint32_t)CpCollectTimeoutSec() * 1000UL))
        {
            CpEnterFault();
        }
        break;

    case ST_COLLECT_HOLD:
        DeviceIoSetValve(0U, 1U);
        if ((uint32_t)(u32Now - s_u32StateTick) >=
            ((uint32_t)CpCfgSec(SCREEN_CFG_COLLECT_TIME) * 1000UL))
        {
            CpEnterState(ST_COLLECT_CLOSE);
        }
        break;

    case ST_COLLECT_CLOSE:
        DeviceIoSetValve(0U, 0U);
        if (DeviceIoGetInput(DIO_IN_COLLECT_CLOSED) != 0U)
        {
            u32Elapsed = (uint32_t)(u32Now - s_u32HoldStartTick) / 1000UL;
            if (u32Elapsed > 65535UL)
            {
                u32Elapsed = 65535UL;
            }
            s_u16LastCollectTime = (uint16_t)u32Elapsed;
            if (s_u16CleanTotal < 0xFFFFU)
            {
                s_u16CleanTotal++;
            }

            /* 收球阀关闭完成后开始计时（Q1，仅自动模式）；
             * 间隔换算成秒后限制在 uint16 范围内（最多约 18 小时） */
            u32Tmp = (uint32_t)CpCfgSec(SCREEN_CFG_INTERVAL) * 60UL;
            if (u32Tmp > 65535UL)
            {
                u32Tmp = 65535UL;
            }
            s_u16CountdownSec  = (uint16_t)u32Tmp;
            s_u32CountdownTick = u32Now;
            CpEnterState(ST_INTERVAL);
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >=
                 ((uint32_t)CpCollectTimeoutSec() * 1000UL))
        {
            CpEnterFault();
        }
        break;

    case ST_INTERVAL:
        DeviceIoSetValve(0U, 0U);
        DeviceIoSetRunSignal(0U);

        if (s_u16CountdownSec != 0U)
        {
            u32DeltaSec = (uint32_t)(u32Now - s_u32CountdownTick) / 1000UL;
            if (u32DeltaSec >= 1UL)
            {
                s_u32CountdownTick += u32DeltaSec * 1000UL;
                if (u32DeltaSec >= (uint32_t)s_u16CountdownSec)
                {
                    s_u16CountdownSec = 0U;
                }
                else
                {
                    s_u16CountdownSec = (uint16_t)(s_u16CountdownSec - (uint16_t)u32DeltaSec);
                }
            }
        }

        if (s_u16CountdownSec == 0U)
        {
            /* 倒计时归零：开始下一轮 */
            CpEnterState(ST_LAUNCH_OPEN);
        }
        break;

    case ST_FAULT:
        DeviceIoSetValve(0U, 0U);
        DeviceIoSetRunSignal(0U);
        /* 故障锁存：只在运行开关打到停止（上面第 1 步）后清除 */
        break;

    default:
        CpEnterStandby();
        break;
    }

    /* ---- 4. 输出与上报 ---- */
    DeviceIoSetRunSignal((CpIsBusyState(s_u8State) != 0U) ? 1U : 0U);
    DeviceIoSetAlarm(((s_u8State == ST_FAULT) || (u8CommLost != 0U)) ? 1U : 0U);
    DeviceIoSetLocalAlarm(((s_u8State == ST_FAULT) || (u8CommLost != 0U)) ? 1U : 0U);

    s_report.u8StateCode     = CpStateToCode(s_u8State);
    s_report.u16CountdownMin = CpCountdownMinutes(s_u16CountdownSec);
    s_report.u16LaunchCount  = s_u16LaunchCount;
    s_report.u16LaunchTime   = s_u16LastLaunchTime;
    s_report.u16IntervalSec  = s_u16CountdownSec;
    s_report.u16CollectTime  = s_u16LastCollectTime;
    s_report.u16CleanTotal   = s_u16CleanTotal;
}


const CleanReport_t *CleanProcessGetReport(void)
{
    return &s_report;
}


uint8_t CleanProcessIsRunning(void)
{
    return CpIsBusyState(s_u8State);
}


uint8_t CleanProcessIsFault(void)
{
    return (s_u8State == ST_FAULT) ? 1U : 0U;
}
