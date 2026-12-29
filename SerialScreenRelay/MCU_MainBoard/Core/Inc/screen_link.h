#ifndef SCREEN_LINK_H
#define SCREEN_LINK_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include "stm32f4xx_hal.h"

/*==============================================================================
 *  screen_link.h  ——  串口屏通信链路（主机侧一问一答调度）
 *
 *  【一次问答】
 *  MCU 每 10ms 发一帧请求：
 *      始终带 5 个点位检测状态：ID 0x65~0x69 = 0x3500/02/04/06/08，
 *      每条 1 字节；
 *      运行上报：ID 0x6A~0x6F（2 字节）与 ID 0xA0 流程状态（1 字节），
 *      由 CleanProcess 运行快照提供；
 *      当前 RTC 时间：ID 0x80（6 字节 年(0~99) 月 日 时 分 秒）；
 *      若有待发送的保存确认，再带 ID 0xE4（子码 1/2/3）。
 *  屏应答：
 *      始终带 4 个操作员控制状态 ID 0x01/0x03/0x04/0x05；
 *      屏侧时间校准确认后：ID 0x20~0x25（各 1 字节 年(0~99) 月 日 时 分 秒）；
 *      若有待确认保存事件，附带配置数据 ID 0x06~0x15 + ID 0xC8 子码。
 *
 *  【时序】115200，8N1（10 bit/字节）
 *      常规帧：请求约 60B(5.2ms) + 应答 22B(1.9ms) ≈ 7.1ms，10ms 周期够用。
 *      最大帧（上电同步/保存全部配置 + 屏侧校时 6 项）：
 *          请求 60B + 应答约 100B ≈ 13.9ms + 屏侧处理
 *      因此超时窗口取 25ms；发送调度在"上一帧已结束"且距上次发送
 *      >= 10ms 时进行 —— 常规帧仍严格 10ms，只有大帧当拍会略拉长，
 *      不会出现上一帧还在收、下一帧已经发出去的重叠。
 *
 *  【通信中断】双方约定 3s 无有效帧判通信中断（Q3）：
 *      本链路用距上次合法应答的时间判断，ScreenLinkIsCommLost()=1，
 *      ScreenLinkIsUp()=0；恢复收到一帧后立即清除。
 *============================================================================*/

#define SCREEN_LINK_BAUD            115200U
#define SCREEN_LINK_PERIOD_MS       10U
#define SCREEN_LINK_TIMEOUT_MS      25U      /* 覆盖最大帧(60+100B≈14ms) + 屏侧处理余量 */
#define SCREEN_LINK_COMM_TIMEOUT_MS 3000U    /* 通信中断判定：3s 无有效应答 */

#define SCREEN_LINK_RX_BUF_SIZE     128U     /* 整帧上限 128 字节 */
#define SCREEN_LINK_TX_BUF_SIZE     128U


/*------------------------------------------------------------------------------
 *  串口帧地址 ID（与屏侧 DeviceHandler/ConfigManager 对应）
 *----------------------------------------------------------------------------*/
#define SCREEN_ID_CLEAN_STATE       0x01U    /* 0x1500 清洗状态 0关/1开 */
#define SCREEN_ID_LAUNCH_VALVE      0x03U    /* 0x1504 发球阀状态 0关/1开 */
#define SCREEN_ID_COLLECT_VALVE     0x04U    /* 0x1506 收球阀状态 0关/1开 */
#define SCREEN_ID_RUN_MODE          0x05U    /* 0x1508 控制方式 0远程/1手动/2自动 */

#define SCREEN_ID_CFG_FIRST         0x06U    /* 0x2002 起，配置项 idx 0~15 */
#define SCREEN_ID_CFG_LAST          0x15U
#define SCREEN_ID_CFG_CLEAN_FIRST   0x06U
#define SCREEN_ID_CFG_CLEAN_LAST    0x12U    /* 含 0x201A 设备ID */
#define SCREEN_ID_CFG_MODBUS_FIRST  0x13U
#define SCREEN_ID_CFG_MODBUS_LAST   0x15U

#define SCREEN_ID_EVENT_SAVE        0xC8U    /* 屏 -> MCU：保存配置事件 */
#define SCREEN_ID_EVENT_ACK         0xE4U    /* MCU -> 屏：保存确认 */

#define SCREEN_ID_POINT_FIRST       0x65U    /* 0x3500 起 5 个点位检测 */
#define SCREEN_ID_POINT_LAST        0x69U
#define SCREEN_POINT_COUNT          5U

#define SCREEN_ID_RPT_COUNTDOWN     0x6AU    /* 0x3510 下次清洗倒计时(分钟) */
#define SCREEN_ID_RPT_LAUNCH_CNT    0x6BU    /* 0x3512 发球次数 */
#define SCREEN_ID_RPT_LAUNCH_TIME   0x6CU    /* 0x3514 发球时长(秒) */
#define SCREEN_ID_RPT_INTERVAL_SEC  0x6DU    /* 0x3516 间隔时长(秒/剩余秒) */
#define SCREEN_ID_RPT_COLLECT_TIME  0x6EU    /* 0x3518 收球时长(秒) */
#define SCREEN_ID_RPT_CLEAN_TOTAL   0x6FU    /* 0x351A 清洗次数总计 */
#define SCREEN_ID_RPT_COUNT         6U
#define SCREEN_ID_RPT_FIRST         0x6AU

#define SCREEN_ID_STATE_CODE        0xA0U    /* 设备流程状态 0~7（1 字节） */

/* 报警异常索引（2026-12-25）：MCU -> 屏 ID 0x90，1 字节，索引与屏侧文本一一对应：
 *   1 Collect ball valve closing timeout   收球阀关点位异常
 *   2 Collect ball valve opening timeout   收球阀开点位异常
 *   3 Launch ball valve closing timeout    发球阀关点位异常
 *   4 Launch ball valve opening timeout    发球阀开点位异常
 * 只发一次：在请求帧里携带直到收到屏的应答帧（屏先处理完再应答，应答即确认），
 * 收到后自动清除待发标志，不再连续发送；若应答丢失则下一帧自动重发一次。 */
#define SCREEN_ID_ALARM_INDEX       0x90U
#define SCREEN_ALARM_COLLECT_CLOSE  1U
#define SCREEN_ALARM_COLLECT_OPEN   2U
#define SCREEN_ALARM_LAUNCH_CLOSE   3U
#define SCREEN_ALARM_LAUNCH_OPEN    4U

/* RTC 相关（2026-12-24 定稿：屏无 RTC 硬件）：
 *   MCU -> 屏 0x80：当前 RTC 时间，6 字节：年(0~99) 月 日 时 分 秒，每帧携带；
 *   屏 -> MCU 0x20~0x25：HMI 校准后下发，各 1 字节依次为 年(0~99) 月 日 时 分 秒。 */
#define SCREEN_ID_RTC_TIME          0x80U    /* MCU -> 屏：当前 RTC（6 字节） */
#define SCREEN_ID_RTC_SET_FIRST     0x20U    /* 屏 -> MCU：校时首项（年） */
#define SCREEN_ID_RTC_SET_LAST      0x25U    /* 屏 -> MCU：校时末项（秒） */
#define SCREEN_ID_RTC_SET_COUNT     6U

#define SCREEN_SUBCODE_CLEAN        1U
#define SCREEN_SUBCODE_MODBUS       2U
#define SCREEN_SUBCODE_ALL          3U


/*------------------------------------------------------------------------------
 *  配置项索引（0~15，串口帧 ID = 0x06 + idx；与屏侧 ConfigManager 一致）
 *----------------------------------------------------------------------------*/
#define SCREEN_CFG_INTERVAL         0U   /* 0x2002 清洗流程间隔(分钟) */
#define SCREEN_CFG_VALVE_TIME       1U   /* 0x2004 阀门时间设定(秒) */
#define SCREEN_CFG_SHAKE_TIME       2U   /* 0x2006 震球时间(秒) */
#define SCREEN_CFG_LAUNCH_COUNT     3U   /* 0x2008 清洗流程内-发球次数 */
#define SCREEN_CFG_LAUNCH_TIME      4U   /* 0x200A 发球时长(秒) */
#define SCREEN_CFG_COLLECT_COUNT    5U   /* 0x200C 收球次数 */
#define SCREEN_CFG_COLLECT_TIME     6U   /* 0x200E 收球时长(秒) */
#define SCREEN_CFG_COLLECT_GAP      7U   /* 0x2010 收球间隔(秒) */
#define SCREEN_CFG_VALVE_DELAY      8U   /* 0x2012 发球阀打开到收球阀打开间隔(秒) */
#define SCREEN_CFG_LAUNCH_TIMEOUT   9U   /* 0x2014 发球阀开合超时报警(秒) */
#define SCREEN_CFG_COLLECT_TIMEOUT  10U  /* 0x2016 收球阀开合超时报警(秒) */
#define SCREEN_CFG_FLOW_DELAY       11U  /* 0x2018 水流开关延迟关闭(分钟) */
#define SCREEN_CFG_DEVICE_ID        12U  /* 0x201A 设备ID */
#define SCREEN_CFG_MODBUS_ADDR      13U  /* 0x2030 Modbus通讯地址 */
#define SCREEN_CFG_MODBUS_BAUD      14U  /* 0x2032 Modbus波特率(已解码为实际值) */
#define SCREEN_CFG_MODBUS_PARITY    15U  /* 0x2036 Modbus校验方式 0/1/2 */


/*------------------------------------------------------------------------------
 *  通信状态快照
 *  u8*State 是操作员在 HMI 上的控制意图；au32Config 是最近一次收到的配置。
 *  au32Config 默认值见 screen_link.c 的出厂配置表（波特率 115200 需 32 位存）。
 *----------------------------------------------------------------------------*/
typedef struct
{
    uint8_t  u8CleanState;          /* ID 0x01：清洗状态 0关/1开 */
    uint8_t  u8LaunchValveState;    /* ID 0x03：发球阀状态 0关/1开 */
    uint8_t  u8CollectValveState;   /* ID 0x04：收球阀状态 0关/1开 */
    uint8_t  u8RunMode;             /* ID 0x05：控制方式 0远程/1手动/2自动 */
    uint32_t au32Config[16];        /* 配置区（已解码；波特率 9600/19200/115200） */
} ScreenStatus_t;


typedef struct
{
    uint8_t  u8StateCode;           /* 0xA0 流程状态 0~7 */
    uint16_t au16Report[SCREEN_ID_RPT_COUNT];  /* 0x6A~0x6F 依次对应 */
} ScreenLinkReport_t;


typedef struct
{
    uint16_t u16RxOk;               /* 累计校验通过的应答帧数 */
    uint16_t u16Lost;               /* 累计超时未应答次数 */
    uint16_t u16CrcErr;             /* 累计 CRC 错误次数 */
    uint8_t  u8LastError;           /* 最近一次错误码 */
    uint8_t  u8ConfigSaveErr;       /* 1 = 最近一次配置写 Flash 失败 */
    uint8_t  u8RtcSetOk;            /* 最近一次校时成功次数（饱和） */
    uint8_t  u8RtcSetErr;           /* 最近一次校时失败次数（参数非法/写失败） */
} ScreenLinkDiag_t;

#define SCREEN_ERR_NONE             0U
#define SCREEN_ERR_TIMEOUT          1U
#define SCREEN_ERR_CRC              2U
#define SCREEN_ERR_PARSE            3U
#define SCREEN_ERR_TX_BUSY          4U


/*------------------------------------------------------------------------------
 *  初始化（必须在 MX_USART2_UART_Init() 之后调用）
 *----------------------------------------------------------------------------*/
void ScreenLinkInit(UART_HandleTypeDef *pHuart);

/* 主循环调用，内部完成周期调度、超时判定、配置 Flash 保存 */
void ScreenLinkProcess(void);

/* 接收事件入口（由 HAL_UARTEx_RxEventCallback 转调，中断上下文） */
void ScreenLinkOnRxEvent(uint16_t u16Size);

/* 设置/读取 MCU 点位检测输入（0~4 对应 ID 0x65~0x69，值 0/1） */
void     ScreenLinkSetPointInput(uint8_t u8Index, uint8_t u8Value);
uint8_t  ScreenLinkGetPointInput(uint8_t u8Index);

/* 设置每帧上报的运行快照（由主循环在每次发帧前刷新） */
void ScreenLinkSetReport(const ScreenLinkReport_t *pReport);

/* 上报一次报警异常索引（1~4，见 SCREEN_ALARM_xxx）：主循环上下文调用。
 * 内部置待发标志，请求帧携带 0x90，直到收到屏应答帧后自动清除（只发一次）；
 * 若通信中断则保持待发，恢复后补发。 */
void ScreenLinkNotifyAlarm(uint8_t u8AlarmIndex);

/* 取出屏侧 0x20~0x25 下发的待写入 RTC 校时数据（6 字节：年(0~99) 月 日 时 分 秒）；
 * 返回 1=有，0=无（主循环上下文调用，ISR 侧收齐 6 项后置 pending） */
uint8_t ScreenLinkTakeRtcSet(uint8_t *pOut6);

/* 状态查询 */
uint8_t  ScreenLinkIsUp(void);          /* 1=通信正常，0=通信中断（3s 无有效帧） */
uint8_t  ScreenLinkIsCommLost(void);    /* 1=通信中断（与 IsUp 相反） */
const ScreenStatus_t *ScreenLinkGetStatus(void);
const ScreenLinkDiag_t *ScreenLinkGetDiag(void);
uint32_t ScreenLinkGetConfig(uint8_t u8Index);

#ifdef __cplusplus
}
#endif

#endif /* SCREEN_LINK_H */
