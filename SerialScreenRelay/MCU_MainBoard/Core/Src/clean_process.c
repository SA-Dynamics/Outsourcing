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
 *      任何到位超时 -> ST_FAULT（两阀断开、报警输出、记录报警码并置“需复位”标志）
 *
 *  【报警复位子状态机 F1（2026-12-25 定稿：F1-0 默认方案）】
 *      - 入口：ST_FAULT 后操作员把 PC2 打到停止 -> 清故障回 STANDBY（“需复位”标志保留）；
 *              再打到运行 -> 先按上次报警类型执行复位自检，而不是直接起流程；
 *      - 开点位异常（F1-1，左半幅）：关阀→查关点位→开阀→查开点位→关阀→查关点位→完成；
 *      - 关点位异常（F1-2，右半幅）：开阀→查开点位→关阀→查关点位→完成；
 *      - 每步超时沿用该阀配置 0x2014(发球阀30s)/0x2016(收球阀35s)；
 *      - 任一步未检测到预期点位 -> 转 ST_FAULT 锁存（“持续报警需检修”），报警码按失败点位更新；
 *      - 复位期间报警输出保持、运行信号熄灭，HMI 按钮/模式切换一律不生效（互锁 F1-3）；
 *      - 复位成功 -> 清报警码与“需复位”标志，回 STANDBY，按当前模式继续（自动则立即起首轮）；
 *      - 复位中途 PC2 打到停止 / 通信中断 -> 立即关阀回 STANDBY，“需复位”标志保留，下次运行重试。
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
    ST_FAULT,
    ST_RST_CLOSE_A,     /* 复位第1步（仅开点位异常）：关阀 -> 等关点位 */
    ST_RST_OPEN,        /* 复位：开阀 -> 等开点位 */
    ST_RST_CLOSE_B      /* 复位末步：关阀 -> 等关点位 -> 复位完成 */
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

/* 报警与复位（F1） */
static uint8_t  s_u8FaultCode;          /* 最近一次报警码 CP_FLT_xxx */
static uint8_t  s_u8NeedReset;          /* 1 = 下次启动先执行复位自检子状态机 */
static uint8_t  s_u8RstValve;           /* 复位对象：0 发球阀 / 1 收球阀 */


/*------------------------------------------------------------------------------
 *  工具
 *----------------------------------------------------------------------------*/
static uint16_t CpCfgSec(uint8_t u8Idx)
{
    uint16_t u16Val;

    u16Val = (uint16_t)ScreenLinkGetConfig(u8Idx);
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


/* 是否处于报警复位自检子状态机（F1） */
static uint8_t CpIsResetState(uint8_t u8State)
{
    return ((u8State >= ST_RST_CLOSE_A) && (u8State <= ST_RST_CLOSE_B)) ? 1U : 0U;
}


/* 报警码 -> 阀：0 发球阀 / 1 收球阀；开点位异常=1 / 关点位异常=0 */
static uint8_t CpFaultIsCollect(uint8_t u8Code)
{
    return ((u8Code == CP_FLT_COLLECT_OPEN) || (u8Code == CP_FLT_COLLECT_CLOSE)) ? 1U : 0U;
}


static uint8_t CpFaultIsOpen(void)
{
    return ((s_u8FaultCode == CP_FLT_LAUNCH_OPEN) ||
            (s_u8FaultCode == CP_FLT_COLLECT_OPEN)) ? 1U : 0U;
}


/* 复位对象阀的到位点位/超时（发球阀 0x2014、收球阀 0x2016） */
static uint8_t CpRstValveOpenSeen(void)
{
    return (s_u8RstValve == 0U) ? DeviceIoGetInput(DIO_IN_LAUNCH_OPEN)
                                : DeviceIoGetInput(DIO_IN_COLLECT_OPEN);
}


static uint8_t CpRstValveClosedSeen(void)
{
    return (s_u8RstValve == 0U) ? DeviceIoGetInput(DIO_IN_LAUNCH_CLOSED)
                                : DeviceIoGetInput(DIO_IN_COLLECT_CLOSED);
}


static uint32_t CpRstTimeoutMs(void)
{
    return ((s_u8RstValve == 0U) ? CpLaunchTimeoutSec() : CpCollectTimeoutSec()) * 1000UL;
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


/* 报警码 -> 屏侧 0x90 报警索引（屏报警文本索引，见 screen_link.h）
 *   1 收球阀关 / 2 收球阀开 / 3 发球阀关 / 4 发球阀开 */
static uint8_t CpFaultToAlarmIndex(uint8_t u8Code)
{
    switch (u8Code)
    {
    case CP_FLT_COLLECT_CLOSE: return SCREEN_ALARM_COLLECT_CLOSE;
    case CP_FLT_COLLECT_OPEN:  return SCREEN_ALARM_COLLECT_OPEN;
    case CP_FLT_LAUNCH_CLOSE:  return SCREEN_ALARM_LAUNCH_CLOSE;
    case CP_FLT_LAUNCH_OPEN:   return SCREEN_ALARM_LAUNCH_OPEN;
    default:                   return 0U;
    }
}


static void CpEnterFault(uint8_t u8Code)
{
    uint8_t u8Alarm;

    s_u8FaultCode = u8Code;
    s_u8NeedReset = 1U;                 /* 下次 PC2 打到运行先走复位自检 */

    /* 通知屏记录一条报警（ID 0x90）：链路侧只发一次，收到屏应答即停 */
    u8Alarm = CpFaultToAlarmIndex(u8Code);
    if (u8Alarm != 0U)
    {
        ScreenLinkNotifyAlarm(u8Alarm);
    }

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
    s_u8FaultCode         = CP_FLT_NONE;
    s_u8NeedReset         = 0U;
    s_u8RstValve          = 0U;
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
    if ((u8CommLost != 0U) && ((CpIsBusyState(s_u8State) != 0U) ||
                               (s_u8State == ST_INTERVAL) ||
                               (CpIsResetState(s_u8State) != 0U)))
    {
        /* 复位中途断链：关阀回待机，“需复位”标志保留，下次运行重试 */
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
            CpEnterFault(CP_FLT_LAUNCH_CLOSE);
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
            CpEnterFault(CP_FLT_COLLECT_CLOSE);
        }
        break;

    case ST_STANDBY:
        DeviceIoSetRunSignal(0U);

        /* 上次故障后的首次运行：先按报警类型执行复位自检（F1），
         * 期间不响应手动按钮、不启动自动流程 */
        if ((u8RunSwitch != 0U) && (u8CommLost == 0U) && (s_u8NeedReset != 0U))
        {
            s_u8RstValve = CpFaultIsCollect(s_u8FaultCode);
            if (CpFaultIsOpen() != 0U)
            {
                /* 开点位异常（F1-1）：关阀->查关->开阀->查开->关阀->查关 */
                CpEnterState(ST_RST_CLOSE_A);
            }
            else
            {
                /* 关点位异常（F1-2）：开阀->查开->关阀->查关 */
                CpEnterState(ST_RST_OPEN);
            }
            break;
        }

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
                CpEnterFault(CP_FLT_LAUNCH_OPEN);
                break;
            }
            if ((u8CmdC != 0U) && (DeviceIoGetInput(DIO_IN_COLLECT_OPEN) == 0U) &&
                ((uint32_t)(u32Now - s_u32ManCollectTick) >=
                 ((uint32_t)CpCollectTimeoutSec() * 1000UL)))
            {
                CpEnterFault(CP_FLT_COLLECT_OPEN);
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
            CpEnterFault(CP_FLT_LAUNCH_OPEN);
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
            CpEnterFault(CP_FLT_LAUNCH_CLOSE);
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
            CpEnterFault(CP_FLT_COLLECT_OPEN);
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
            CpEnterFault(CP_FLT_COLLECT_CLOSE);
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
        /* 故障锁存：只在运行开关打到停止（上面第 1 步）后清除；
         * 清除后再次打到运行，先在 ST_STANDBY 走复位自检（s_u8NeedReset） */
        break;

    case ST_RST_CLOSE_A:
        /* F1-1 第 1 步：关阀 -> 等关点位（失败按关点位异常锁存） */
        DeviceIoSetValve(0U, 0U);
        DeviceIoSetRunSignal(0U);
        if (CpRstValveClosedSeen() != 0U)
        {
            CpEnterState(ST_RST_OPEN);
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >= CpRstTimeoutMs())
        {
            CpEnterFault((s_u8RstValve == 0U) ? CP_FLT_LAUNCH_CLOSE
                                              : CP_FLT_COLLECT_CLOSE);
        }
        break;

    case ST_RST_OPEN:
        /* F1-1/F1-2：开阀 -> 等开点位（失败按开点位异常锁存） */
        if (s_u8RstValve == 0U)
        {
            DeviceIoSetValve(1U, 0U);
        }
        else
        {
            DeviceIoSetValve(0U, 1U);
        }
        DeviceIoSetRunSignal(0U);
        if (CpRstValveOpenSeen() != 0U)
        {
            CpEnterState(ST_RST_CLOSE_B);
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >= CpRstTimeoutMs())
        {
            CpEnterFault((s_u8RstValve == 0U) ? CP_FLT_LAUNCH_OPEN
                                              : CP_FLT_COLLECT_OPEN);
        }
        break;

    case ST_RST_CLOSE_B:
        /* 复位末步：关阀 -> 等关点位 -> 复位完成（失败按关点位异常锁存） */
        DeviceIoSetValve(0U, 0U);
        DeviceIoSetRunSignal(0U);
        if (CpRstValveClosedSeen() != 0U)
        {
            s_u8FaultCode = CP_FLT_NONE;
            s_u8NeedReset = 0U;
            CpEnterStandby();
        }
        else if ((uint32_t)(u32Now - s_u32StateTick) >= CpRstTimeoutMs())
        {
            CpEnterFault((s_u8RstValve == 0U) ? CP_FLT_LAUNCH_CLOSE
                                              : CP_FLT_COLLECT_CLOSE);
        }
        break;

    default:
        CpEnterStandby();
        break;
    }

    /* ---- 4. 输出与上报 ---- */
    DeviceIoSetRunSignal((CpIsBusyState(s_u8State) != 0U) ? 1U : 0U);
    DeviceIoSetAlarm(((s_u8State == ST_FAULT) || (CpIsResetState(s_u8State) != 0U) ||
                      (u8CommLost != 0U)) ? 1U : 0U);
    DeviceIoSetLocalAlarm(((s_u8State == ST_FAULT) || (CpIsResetState(s_u8State) != 0U) ||
                           (u8CommLost != 0U)) ? 1U : 0U);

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


/* F1-3 报警码：CP_FLT_xxx，0=无；复位自检成功后清 0，供日志/HMI 备用 */
uint8_t CleanProcessGetFaultCode(void)
{
    return s_u8FaultCode;
}


/* 是否处于报警复位自检（1=正在按流程图1复位） */
uint8_t CleanProcessIsResetting(void)
{
    return CpIsResetState(s_u8State);
}
