#include "screen_link.h"
#include "screen_protocol.h"
#include "screen_config.h"
#include "rtc.h"

/*==============================================================================
 *  screen_link.c  ——  串口屏通信链路实现（主机侧，2026-12-16 精简协议）
 *
 *  【每 10ms 一次问答】
 *      MCU 请求：5 个点位检测（ID 0x65~0x69，各 1 字节）
 *                + 运行上报 0x6A~0x6F（各 2 字节）+ 0xA0 流程状态（1 字节）
 *                + 当前 RTC 时间 0x80（6 字节 年(0~99) 月 日 时 分 秒）
 *                + 若有保存确认待发（ID 0xE4，1 字节子码）
 *      屏应答：4 个操作员控制状态（ID 0x01/0x03/0x04/0x05，各 1 字节）
 *                + 若有屏侧校时：ID 0x20~0x25（各 1 字节 年(0~99) 月 日 时 分 秒）
 *                + 若有保存事件：配置项（ID 0x06~0x15）+ ID 0xC8 子码
 *
 *  【配置保存的幂等处理】
 *  屏侧在收到 E4 前会持续重发同一份配置 + C8。MCU 收到 C8 后：
 *      1) 把本次帧里解析出的配置项更新到运行配置
 *      2) 与 Flash 已保存值比较：相同不擦写；不同才擦写（ScreenConfig）
 *      3) 置 E4 待发送子码，下一帧请求带上 E4
 *  Flash 操作放在主循环里做（不在串口中断里擦写），中断侧只记录事件。
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  出厂配置（与 HMI 变量表默认值一致；Flash 有效时用 Flash 值覆盖）
 *----------------------------------------------------------------------------*/
static const uint32_t s_au32DefaultCfg[SCREEN_CFG_COUNT] =
{
    30U,        /* 0 清洗流程间隔(分钟) */
    20U,        /* 1 阀门时间设定(秒) */
    0U,         /* 2 震球时间(秒) */
    1U,         /* 3 发球次数 */
    10U,        /* 4 发球时长(秒) */
    1U,         /* 5 收球次数 */
    20U,        /* 6 收球时长(秒) */
    0U,         /* 7 收球间隔(秒) */
    20U,        /* 8 发球阀打开到收球阀打开时间间隔(秒) */
    30U,        /* 9 发球阀开合超时报警(秒) */
    35U,        /* 10 收球阀开合超时报警(秒) */
    5U,         /* 11 水流开关延迟关闭时间(分钟) */
    1U,         /* 12 设备ID */
    2U,         /* 13 Modbus通讯地址 */
    9600U,      /* 14 Modbus波特率(实际值) */
    0U          /* 15 Modbus校验方式 */
};


/*------------------------------------------------------------------------------
 *  内部状态
 *----------------------------------------------------------------------------*/
static UART_HandleTypeDef *s_pHuart = 0;

static uint8_t s_u8RxBuf[SCREEN_LINK_RX_BUF_SIZE];
static uint8_t s_u8TxBuf[SCREEN_LINK_TX_BUF_SIZE];

static volatile uint8_t  s_bTxBusy = 0U;
static uint8_t  s_bWaitingReply = 0U;
static uint32_t s_u32LastTxTick = 0U;
static uint32_t s_u32TxTick = 0U;
static uint32_t s_u32TxBusyTick = 0U;
static uint32_t s_u32LastOkTick = 0U;      /* 上次收到合法应答的时刻（3s 中断判定） */
static volatile uint8_t s_bCommLost = 0U;

static uint8_t s_au8PointInput[SCREEN_POINT_COUNT];

/* 每帧上报的运行快照（由主循环刷新） */
static ScreenLinkReport_t s_report;

/* 屏 -> MCU 校时：0x20~0x25 各 1 字节，收齐 6 项后交给主循环写 RTC
 *   s_au8RtcSetRx   中断上下文逐项拼装缓冲
 *   s_u8RtcSetMask  已收到的项位图（bit0=年 ... bit5=秒）
 *   s_au8RtcSetPending / s_bRtcSetPending  收齐后的快照（中断 -> 主循环）
 * 六项可能分在不同应答帧到达，凑齐 0x3F 才提交，避免时间被拆成两半。 */
static volatile uint8_t s_au8RtcSetRx[6];
static volatile uint8_t s_u8RtcSetMask = 0U;
static volatile uint8_t s_au8RtcSetPending[6];
static volatile uint8_t s_bRtcSetPending = 0U;

/* 最近一次已写入 RTC 的校时值（屏会连续重发若干帧，相同值不重复写） */
static uint8_t s_au8RtcLast[6];
static uint8_t s_bRtcLastValid = 0U;

/* 最近一次已上报给屏的 RTC 时间（年 0~99/月/日/时/分/秒）
 * 0x80 仅在时间变化时携带（正常走时约每秒一次），避免每 10ms 帧重复带 6 字节。 */
static uint8_t s_au8RtcSent[6];
static uint8_t s_bRtcSentValid = 0U;

/* 中断 -> 主循环：待处理的 C8 保存事件（带一份完整配置快照） */
static volatile uint8_t  s_bEventPending = 0U;
static volatile uint8_t  s_u8EventSubcode = 0U;
static volatile uint32_t s_au32PendingCfg[SCREEN_CFG_COUNT];
static uint32_t s_au32SaveWork[SCREEN_CFG_COUNT];

/* 主循环 -> 组帧：待发送的 E4 子码 */
static uint8_t s_u8AckPending = 0U;

/* 报警异常索引（ID 0x90）：待发索引（0=无）、本次请求是否已带上、是否在等应答确认
 *   只发一次：请求带 0x90 后置 in-flight，收到屏应答帧即确认，清待发；
 *   应答超时/丢失则待发保持，下一帧自动重发（屏侧 1s 内同索引去重）。 */
static volatile uint8_t s_u8AlarmPending = 0U;
static volatile uint8_t s_bAlarmInFlight = 0U;
static uint8_t s_bAlarmAdded = 0U;

static ScreenStatus_t   s_status;
static ScreenLinkDiag_t s_diag;


/*------------------------------------------------------------------------------
 *  串口帧 ID 0x06~0x15 -> 配置数组下标 0~15
 *----------------------------------------------------------------------------*/
static uint8_t CfgIdToIndex(uint8_t u8Id)
{
    return (uint8_t)(u8Id - SCREEN_ID_CFG_FIRST);
}


/*------------------------------------------------------------------------------
 *  Modbus 波特率索引 -> 实际波特率（1/2/3）
 *  返回 0 表示非法索引（暂不更新）
 *----------------------------------------------------------------------------*/
static uint32_t DecodeBaudIndex(uint8_t u8Index)
{
    if (u8Index == 1U)
    {
        return 9600U;
    }
    if (u8Index == 2U)
    {
        return 19200U;
    }
    if (u8Index == 3U)
    {
        return 115200U;
    }
    return 0U;
}


/*------------------------------------------------------------------------------
 *  组请求帧
 *  返回 0 表示组帧失败，此时本周期不发。
 *----------------------------------------------------------------------------*/
static uint16_t BuildRequest(void)
{
    ScreenWriter_t writer;
    uint8_t u8I;
    uint8_t u8Val;
    uint8_t u8RtcChanged;
    uint8_t au8Buf[6];
    uint16_t u16Len;
    static const uint8_t s_au8RptId[SCREEN_ID_RPT_COUNT] =
    {
        SCREEN_ID_RPT_COUNTDOWN, SCREEN_ID_RPT_LAUNCH_CNT,
        SCREEN_ID_RPT_LAUNCH_TIME, SCREEN_ID_RPT_INTERVAL_SEC,
        SCREEN_ID_RPT_COLLECT_TIME, SCREEN_ID_RPT_CLEAN_TOTAL
    };

    ScreenWriterBegin(&writer, s_u8TxBuf, SCREEN_LINK_TX_BUF_SIZE);

    /* 5 个点位检测状态：ID 0x65~0x69，值 0/1，各 1 字节 */
    for (u8I = 0U; u8I < SCREEN_POINT_COUNT; u8I++)
    {
        u8Val = (s_au8PointInput[u8I] != 0U) ? 1U : 0U;
        if (ScreenWriterAddItem(&writer,
                                (uint8_t)(SCREEN_ID_POINT_FIRST + u8I),
                                &u8Val, 1U) == 0U)
        {
            return 0U;
        }
    }

    /* 运行上报：ID 0x6A~0x6F，2 字节大端 */
    for (u8I = 0U; u8I < SCREEN_ID_RPT_COUNT; u8I++)
    {
        au8Buf[0] = (uint8_t)(s_report.au16Report[u8I] >> 8);
        au8Buf[1] = (uint8_t)(s_report.au16Report[u8I] & 0x00FFU);
        if (ScreenWriterAddItem(&writer, s_au8RptId[u8I], au8Buf, 2U) == 0U)
        {
            return 0U;
        }
    }

    /* 设备流程状态：ID 0xA0，1 字节 */
    u8Val = s_report.u8StateCode;
    if (ScreenWriterAddItem(&writer, SCREEN_ID_STATE_CODE, &u8Val, 1U) == 0U)
    {
        return 0U;
    }

    /* 当前 RTC 时间：ID 0x80，6 字节（年 0~99 / 月 / 日 / 时 / 分 / 秒）
     * 屏侧无 RTC 硬件，靠 MCU 送时间作为校准页加载初值与最近时间缓存。
     * 2026-12-24 定稿：仅当时间与上次上报不同（正常走时约每秒一次；
     * 校时写入导致跳变时下一帧立即带上）才附加，其余帧省略以节省总线。
     * 读取失败（极少）时省略本项，不阻塞其余数据。 */
    if (RtcGetDateTime(&au8Buf[0], &au8Buf[1], &au8Buf[2],
                       &au8Buf[3], &au8Buf[4], &au8Buf[5]) == 0U)
    {
        /* 不附加 0x80 */
    }
    else
    {
        u8RtcChanged = 0U;
        if (s_bRtcSentValid == 0U)
        {
            u8RtcChanged = 1U;
        }
        else
        {
            for (u8I = 0U; u8I < 6U; u8I++)
            {
                if (s_au8RtcSent[u8I] != au8Buf[u8I])
                {
                    u8RtcChanged = 1U;
                    break;
                }
            }
        }

        if (u8RtcChanged != 0U)
        {
            if (ScreenWriterAddItem(&writer,
                                    SCREEN_ID_RTC_TIME, au8Buf, 6U) == 0U)
            {
                return 0U;
            }
            for (u8I = 0U; u8I < 6U; u8I++)
            {
                s_au8RtcSent[u8I] = au8Buf[u8I];
            }
            s_bRtcSentValid = 1U;
        }
    }

    /* 保存确认（若待发）：ID 0xE4，1 字节子码 */
    if (s_u8AckPending != 0U)
    {
        u8Val = s_u8AckPending;
        if (ScreenWriterAddItem(&writer,
                                SCREEN_ID_EVENT_ACK,
                                &u8Val, 1U) == 0U)
        {
            return 0U;
        }
    }

    /* 报警异常索引（若待发）：ID 0x90，1 字节；只发一次，收到屏应答即清 */
    if (s_u8AlarmPending != 0U)
    {
        u8Val = s_u8AlarmPending;
        if (ScreenWriterAddItem(&writer,
                                SCREEN_ID_ALARM_INDEX,
                                &u8Val, 1U) == 0U)
        {
            s_bAlarmAdded = 0U;
            return 0U;
        }
        s_bAlarmAdded = 1U;
    }
    else
    {
        s_bAlarmAdded = 0U;
    }

    u16Len = ScreenWriterEnd(&writer);
    return u16Len;
}


/*------------------------------------------------------------------------------
 *  发送一帧请求
 *----------------------------------------------------------------------------*/
static void SendRequest(void)
{
    uint16_t u16Len;
    uint32_t u32Now;

    if ((s_pHuart == 0) || (s_bTxBusy != 0U))
    {
        return;
    }

    u16Len = BuildRequest();
    if (u16Len == 0U)
    {
        s_diag.u8LastError = SCREEN_ERR_PARSE;
        return;
    }

    u32Now = HAL_GetTick();
    if (HAL_UART_Transmit_DMA(s_pHuart, s_u8TxBuf, u16Len) == HAL_OK)
    {
        s_bTxBusy       = 1U;
        s_u32TxBusyTick = u32Now;
        s_bWaitingReply = 1U;
        s_u32TxTick     = u32Now;

        /* 本帧是否带了 0x90（应答到达后据此确认屏已收到报警索引） */
        s_bAlarmInFlight = s_bAlarmAdded;

        /* E4 是"本次保存完成"的一次性回应；若屏没收到，屏会继续发 C8，
         * MCU 收到重复 C8 后会再次置位并重发 E4。 */
        s_u8AckPending = 0U;
    }
    else
    {
        s_diag.u8LastError = SCREEN_ERR_TX_BUSY;
    }
}


/*------------------------------------------------------------------------------
 *  处理中断侧上报的 C8 保存事件（主循环上下文）
 *  先拷贝快照再清 pending 标志，避免与中断写入冲突。
 *----------------------------------------------------------------------------*/
static void ProcessConfigEvent(void)
{
    uint8_t u8I;
    uint8_t u8Subcode;

    if (s_bEventPending == 0U)
    {
        return;
    }

    u8Subcode = s_u8EventSubcode;
    for (u8I = 0U; u8I < SCREEN_CFG_COUNT; u8I++)
    {
        s_au32SaveWork[u8I] = s_au32PendingCfg[u8I];
    }
    s_bEventPending = 0U;           /* 允许中断捕获下一帧重复的 C8 */

    if (ScreenConfigSaveIfChanged(s_au32SaveWork) == 0U)
    {
        s_diag.u8ConfigSaveErr = 1U;
    }
    else
    {
        s_diag.u8ConfigSaveErr = 0U;
    }

    /* 当前阶段默认返回成功，无论 Flash 是否真的写入成功都回 E4；
     * 失败已记录在 diag.u8ConfigSaveErr 中供后续处理。 */
    s_u8AckPending = u8Subcode;
}


/*------------------------------------------------------------------------------
 *  处理中断侧上报的 0x20~0x25 校时事件（主循环上下文）
 *  6 字节：年(0~99) 月 日 时 分 秒；写入 RTC 并记录结果到 diag
 *  屏侧会连续重发同一组值若干帧：与上次写入值相同则跳过，避免走时回退。
 *----------------------------------------------------------------------------*/
static void ProcessRtcEvent(void)
{
    uint8_t au8Buf[6];
    uint8_t u8I;
    uint8_t bSame;

    if (ScreenLinkTakeRtcSet(au8Buf) == 0U)
    {
        return;
    }

    /* 屏侧为可靠会在约 0.5s 内连续重发同一校时值；
     * 与上一次已写入的值相同则忽略，避免反复写 RTC 造成走时回退。 */
    bSame = (s_bRtcLastValid != 0U) ? 1U : 0U;
    if (bSame != 0U)
    {
        for (u8I = 0U; u8I < 6U; u8I++)
        {
            if (au8Buf[u8I] != s_au8RtcLast[u8I])
            {
                bSame = 0U;
                break;
            }
        }
    }
    if (bSame != 0U)
    {
        return;
    }

    if (RtcSetDateTime(au8Buf[0], au8Buf[1], au8Buf[2],
                       au8Buf[3], au8Buf[4], au8Buf[5]) != 0U)
    {
        for (u8I = 0U; u8I < 6U; u8I++)
        {
            s_au8RtcLast[u8I] = au8Buf[u8I];
        }
        s_bRtcLastValid = 1U;
        if (s_diag.u8RtcSetOk < 0xFFU)
        {
            s_diag.u8RtcSetOk++;
        }
    }
    else
    {
        if (s_diag.u8RtcSetErr < 0xFFU)
        {
            s_diag.u8RtcSetErr++;
        }
    }
}


/*==============================================================================
 *  对外接口
 *============================================================================*/

void ScreenLinkInit(UART_HandleTypeDef *pHuart)
{
    uint8_t u8I;
    uint32_t u32Now;

    s_pHuart = pHuart;

    for (u8I = 0U; u8I < SCREEN_POINT_COUNT; u8I++)
    {
        s_au8PointInput[u8I] = 0U;
    }

    s_report.u8StateCode = 0U;
    for (u8I = 0U; u8I < SCREEN_ID_RPT_COUNT; u8I++)
    {
        s_report.au16Report[u8I] = 0U;
    }

    s_status.u8CleanState        = 0U;
    s_status.u8LaunchValveState  = 0U;
    s_status.u8CollectValveState = 0U;
    s_status.u8RunMode           = 2U;      /* HMI 默认：自动（K4-2） */

    /* 配置初值：优先 MCU Flash 已保存值，否则出厂默认值 */
    ScreenConfigInit();
    if (ScreenConfigIsValid() != 0U)
    {
        const uint32_t *pSaved = ScreenConfigGetSaved();
        for (u8I = 0U; u8I < SCREEN_CFG_COUNT; u8I++)
        {
            s_status.au32Config[u8I] = pSaved[u8I];
        }
    }
    else
    {
        for (u8I = 0U; u8I < SCREEN_CFG_COUNT; u8I++)
        {
            s_status.au32Config[u8I] = s_au32DefaultCfg[u8I];
        }
    }

    s_diag.u16RxOk          = 0U;
    s_diag.u16Lost          = 0U;
    s_diag.u16CrcErr        = 0U;
    s_diag.u8LastError      = SCREEN_ERR_NONE;
    s_diag.u8ConfigSaveErr  = 0U;
    s_diag.u8RtcSetOk       = 0U;
    s_diag.u8RtcSetErr      = 0U;

    s_bTxBusy       = 0U;
    s_bWaitingReply = 0U;
    s_bCommLost     = 0U;
    s_bEventPending = 0U;
    s_u8EventSubcode = 0U;
    s_u8AckPending  = 0U;
    s_u8AlarmPending  = 0U;
    s_bAlarmInFlight  = 0U;
    s_bAlarmAdded     = 0U;
    s_u8RtcSetMask   = 0U;
    s_bRtcSetPending = 0U;
    s_bRtcLastValid  = 0U;
    for (u8I = 0U; u8I < 6U; u8I++)
    {
        s_au8RtcSetRx[u8I]      = 0U;
        s_au8RtcSetPending[u8I] = 0U;
        s_au8RtcLast[u8I]       = 0U;
    }

    u32Now          = HAL_GetTick();
    s_u32LastTxTick = u32Now;
    s_u32TxTick     = u32Now;
    s_u32TxBusyTick = u32Now;
    s_u32LastOkTick = u32Now;

    if (s_pHuart != 0)
    {
        (void)HAL_UARTEx_ReceiveToIdle_DMA(s_pHuart,
                                           s_u8RxBuf,
                                           SCREEN_LINK_RX_BUF_SIZE);
    }
}


void ScreenLinkProcess(void)
{
    uint32_t u32Now;

    /* ---- 1. 处理配置保存与校时事件（主循环上下文，Flash 擦写放这里） ---- */
    ProcessConfigEvent();
    ProcessRtcEvent();

    u32Now = HAL_GetTick();

    /* ---- 2. 应答超时判定 ---- */
    if ((s_bWaitingReply != 0U) &&
        ((uint32_t)(u32Now - s_u32TxTick) >= SCREEN_LINK_TIMEOUT_MS))
    {
        s_bWaitingReply    = 0U;
        s_bAlarmInFlight   = 0U;    /* 应答超时：待发保持，下一帧重发 0x90 */
        s_diag.u8LastError = SCREEN_ERR_TIMEOUT;

        if (s_diag.u16Lost < 0xFFFFU)
        {
            s_diag.u16Lost++;
        }
    }

    /* ---- 2.1 通信中断判定：3s 无任何合法应答（Q3） ---- */
    if (s_bCommLost == 0U)
    {
        if ((uint32_t)(u32Now - s_u32LastOkTick) >= SCREEN_LINK_COMM_TIMEOUT_MS)
        {
            s_bCommLost = 1U;
        }
    }

    /* ---- 3. DMA 发送卡死保护 ---- */
    if ((s_bTxBusy != 0U) &&
        ((uint32_t)(u32Now - s_u32TxBusyTick) > 20U))
    {
        s_bTxBusy = 0U;
    }

    /* ---- 4. 周期调度 ----
     * 只有"上一帧已收到应答(或已判超时) 且 发送 DMA 空闲"才发下一帧，
     * 避免大帧还没收完下一帧就挤出去；常规帧仍是严格 10ms 周期。 */
    if ((s_bWaitingReply == 0U) && (s_bTxBusy == 0U) &&
        ((uint32_t)(u32Now - s_u32LastTxTick) >= SCREEN_LINK_PERIOD_MS))
    {
        s_u32LastTxTick = u32Now;
        SendRequest();
    }
}


void ScreenLinkOnRxEvent(uint16_t u16Size)
{
    ScreenPayload_t payload;
    const uint8_t *pData;
    uint8_t  u8Id;
    uint8_t  u8Bytes;
    uint8_t  u8Pos;
    uint8_t  u8Next;
    uint8_t  u8EventC8;
    uint8_t  u8I;
    uint8_t  u8Idx;
    uint32_t u32Val;
    uint16_t u16Expected;

    if ((u16Size == 0U) || (u16Size > SCREEN_LINK_RX_BUF_SIZE))
    {
        return;
    }

    if (ScreenProtocolParseReply(s_u8RxBuf, u16Size, &payload) == 0U)
    {
        if (s_diag.u16CrcErr < 0xFFFFU)
        {
            s_diag.u16CrcErr++;
        }
        s_diag.u8LastError = SCREEN_ERR_CRC;
        return;
    }

    u8EventC8 = 0U;
    u8Pos = 0U;
    while (ScreenItemNext(payload.pPayload,
                          payload.u8PayloadLen,
                          u8Pos,
                          &u8Id,
                          &u8Bytes,
                          &pData,
                          &u8Next) != 0U)
    {
        /* ---- 操作员控制状态 ---- */
        if (u8Id == SCREEN_ID_CLEAN_STATE)
        {
            if (u8Bytes == 1U)
            {
                s_status.u8CleanState = pData[0];
            }
        }
        else if (u8Id == SCREEN_ID_LAUNCH_VALVE)
        {
            if (u8Bytes == 1U)
            {
                s_status.u8LaunchValveState = pData[0];
            }
        }
        else if (u8Id == SCREEN_ID_COLLECT_VALVE)
        {
            if (u8Bytes == 1U)
            {
                s_status.u8CollectValveState = pData[0];
            }
        }
        else if (u8Id == SCREEN_ID_RUN_MODE)
        {
            if (u8Bytes == 1U)
            {
                s_status.u8RunMode = pData[0];
            }
        }
        /* ---- 配置项 ID 0x06~0x15 ---- */
        else if ((u8Id >= SCREEN_ID_CFG_FIRST) && (u8Id <= SCREEN_ID_CFG_LAST))
        {
            u8Idx = CfgIdToIndex(u8Id);
            /* idx 0~11 是 2 字节；idx 12~15 是 1 字节 */
            u16Expected = (u8Idx < 12U) ? 2U : 1U;
            if ((uint16_t)u8Bytes == u16Expected)
            {
                if (u8Idx < 12U)
                {
                    u32Val = (((uint32_t)pData[0] << 8) | (uint32_t)pData[1]);
                }
                else
                {
                    u32Val = (uint32_t)pData[0];
                }

                if (u8Idx == SCREEN_CFG_MODBUS_BAUD)
                {
                    /* 1/2/3 -> 9600/19200/115200（32 位存，115200 不溢出）；非法索引忽略，保持原值 */
                    uint32_t u32Baud = DecodeBaudIndex((uint8_t)u32Val);
                    if (u32Baud != 0UL)
                    {
                        s_status.au32Config[u8Idx] = u32Baud;
                    }
                }
                else
                {
                    s_status.au32Config[u8Idx] = u32Val;
                }
            }
        }
        /* ---- 保存事件 ---- */
        else if (u8Id == SCREEN_ID_EVENT_SAVE)
        {
            if (u8Bytes == 1U)
            {
                u8EventC8 = pData[0];
            }
        }
        /* ---- 校时（屏 -> MCU）：ID 0x20~0x25，各 1 字节，
         *      依次为 年(0~99) 月 日 时 分 秒；收齐 6 项才提交 ---- */
        else if ((u8Id >= SCREEN_ID_RTC_SET_FIRST) &&
                 (u8Id <= SCREEN_ID_RTC_SET_LAST))
        {
            if (u8Bytes == 1U)
            {
                u8I = (uint8_t)(u8Id - SCREEN_ID_RTC_SET_FIRST);
                s_au8RtcSetRx[u8I] = pData[0];
                s_u8RtcSetMask |= (uint8_t)(1U << u8I);
                if ((s_u8RtcSetMask == 0x3FU) && (s_bRtcSetPending == 0U))
                {
                    for (u8I = 0U; u8I < 6U; u8I++)
                    {
                        s_au8RtcSetPending[u8I] = s_au8RtcSetRx[u8I];
                    }
                    s_bRtcSetPending = 1U;
                    s_u8RtcSetMask   = 0U;   /* 下一组校时重新累计 */
                }
            }
        }

        u8Pos = u8Next;
    }

    if (s_diag.u16RxOk < 0xFFFFU)
    {
        s_diag.u16RxOk++;
    }

    /* 收到合法应答帧 = 屏已处理完该请求（屏先处理全部项再应答）：
     * 若该请求带了 0x90，说明屏已收到报警索引，清待发，后续帧不再携带 */
    if (s_bAlarmInFlight != 0U)
    {
        s_bAlarmInFlight = 0U;
        s_u8AlarmPending = 0U;
    }

    s_diag.u16Lost     = 0U;
    s_diag.u8LastError = SCREEN_ERR_NONE;
    s_bWaitingReply    = 0U;
    s_u32LastOkTick    = HAL_GetTick();
    s_bCommLost        = 0U;

    /* 本帧带了保存事件：把当前完整配置快照交给主循环保存并回 E4。
     * 若上一份还没被主循环取走，就不覆盖（屏会持续重发，下一帧仍在）。 */
    if ((u8EventC8 != 0U) && (s_bEventPending == 0U))
    {
        for (u8I = 0U; u8I < SCREEN_CFG_COUNT; u8I++)
        {
            s_au32PendingCfg[u8I] = s_status.au32Config[u8I];
        }
        s_u8EventSubcode = u8EventC8;
        s_bEventPending  = 1U;
    }
}


void ScreenLinkSetPointInput(uint8_t u8Index, uint8_t u8Value)
{
    if (u8Index >= SCREEN_POINT_COUNT)
    {
        return;
    }
    s_au8PointInput[u8Index] = (u8Value != 0U) ? 1U : 0U;
}


uint8_t ScreenLinkGetPointInput(uint8_t u8Index)
{
    if (u8Index >= SCREEN_POINT_COUNT)
    {
        return 0U;
    }
    return s_au8PointInput[u8Index];
}


void ScreenLinkSetReport(const ScreenLinkReport_t *pReport)
{
    uint8_t u8I;

    if (pReport == 0)
    {
        return;
    }
    s_report.u8StateCode = pReport->u8StateCode;
    for (u8I = 0U; u8I < SCREEN_ID_RPT_COUNT; u8I++)
    {
        s_report.au16Report[u8I] = pReport->au16Report[u8I];
    }
}


void ScreenLinkNotifyAlarm(uint8_t u8AlarmIndex)
{
    if ((u8AlarmIndex >= SCREEN_ALARM_COLLECT_CLOSE) &&
        (u8AlarmIndex <= SCREEN_ALARM_LAUNCH_OPEN))
    {
        s_u8AlarmPending = u8AlarmIndex;
    }
}


uint8_t ScreenLinkTakeRtcSet(uint8_t *pOut6)
{
    uint8_t u8I;

    if ((pOut6 == 0) || (s_bRtcSetPending == 0U))
    {
        return 0U;
    }
    for (u8I = 0U; u8I < 6U; u8I++)
    {
        pOut6[u8I] = s_au8RtcSetPending[u8I];
    }
    s_bRtcSetPending = 0U;
    return 1U;
}


uint8_t ScreenLinkIsCommLost(void)
{
    return (s_bCommLost != 0U) ? 1U : 0U;
}


uint8_t ScreenLinkIsUp(void)
{
    return (s_bCommLost == 0U) ? 1U : 0U;
}


const ScreenStatus_t *ScreenLinkGetStatus(void)
{
    return &s_status;
}


const ScreenLinkDiag_t *ScreenLinkGetDiag(void)
{
    return &s_diag;
}


uint32_t ScreenLinkGetConfig(uint8_t u8Index)
{
    if (u8Index >= SCREEN_CFG_COUNT)
    {
        return 0UL;
    }
    return s_status.au32Config[u8Index];
}


/*==============================================================================
 *  HAL 回调
 *============================================================================*/

void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *huart, uint16_t Size)
{
    if ((s_pHuart != 0) && (huart == s_pHuart))
    {
        /* 【前提】USART2_RX 的 DMA 必须是 NORMAL 模式（usart.c / ioc）。
         * 半传输事件不是一帧结束：82B 的大帧（上电同步/保存全部配置）
         * 超过 128B 缓冲的一半（64B）时 DMA 会先报 HT。此时若重装接收，
         * 后半帧会被截掉且下一帧错位，大帧永远解析不了、屏的待确认状态
         * 也永远清不掉。这里直接忽略 HT，继续等 IDLE/TC。 */
        if (HAL_UARTEx_GetRxEventType(huart) == HAL_UART_RXEVENT_HT)
        {
            return;
        }

        ScreenLinkOnRxEvent(Size);

        /* 只有 NORMAL 模式 + IDLE 结束后 HAL 才会把 RxState 复位为 READY，
         * 这里的重装才会真正生效并把 DMA 写指针拉回 s_u8RxBuf[0]。 */
        (void)HAL_UARTEx_ReceiveToIdle_DMA(s_pHuart,
                                           s_u8RxBuf,
                                           SCREEN_LINK_RX_BUF_SIZE);
    }
}


/* 帧错误/噪声/溢出会由 HAL 中止 DMA 接收并回调这里；不重新装载的话，
 * 一次干扰之后这个方向就再也收不到帧了（表现为一直超时丢包）。 */
void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if ((s_pHuart != 0) && (huart == s_pHuart))
    {
        (void)HAL_UARTEx_ReceiveToIdle_DMA(s_pHuart,
                                           s_u8RxBuf,
                                           SCREEN_LINK_RX_BUF_SIZE);
    }
}


void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    if ((s_pHuart != 0) && (huart == s_pHuart))
    {
        s_bTxBusy = 0U;
    }
}
