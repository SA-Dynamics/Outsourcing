#include "DeviceHandler.h"
#include "Protocol.h"
#include "Uart2.h"
#include "VariableManager.h"
#include "ConfigManager.h"
#include "Timer.h"

/*==============================================================================
 *  DeviceHandler.c  ——  请求接收、应答组帧与屏内显示逻辑（屏侧）
 *
 *  【数据流向】
 *      MCU 请求帧
 *         |  解析 0x65~0x69 -> VP 0x3500/02/04/06/08（值变化才写）
 *         |  解析 0x6A~0x6F -> VP 0x3510/12/14/16/18/1A（值变化才写）
 *         |  解析 0xA0      -> 流程状态：0x1602/0x1604 当前位 700ms 闪烁；
 *         |                    0x1600 小球动画 1s 左移循环
 *         |  解析 0x80      -> 缓存 MCU 当前 RTC（6 字节 年(0~99) 月 日 时 分 秒），
 *         |                    并写入 DGUS 系统 RTC 0x0010（主界面实时显示）
 *         |  解析 0xE4      -> 通知 ConfigManager 清除待确认事件
 *         v
 *      组应答帧
 *         |  始终带 4 个操作员控制状态（ID 0x01/0x03/0x04/0x05）
 *         |  若 HMI 校准确认：附带 0x20~0x25（各 1 字节 年(0~99) 月 日 时 分 秒）
 *         |  有待确认事件时附带配置数据 + 0xC8 子码
 *         v
 *       UART2 发出
 *
 *  【按键闸门（2026-12-25）】
 *      HMI 按键控件只写 0x1700~0x1706（清洗/复位/发球阀开/收球阀开），
 *      每 50ms 读一次并在 BtnSyncProcess() 里转发到 0x1500~0x1506：
 *        - 0x1508=1（手动）：透传（目标值变化才写一次）；
 *        - 0x1508=2（自动）/ 0（远程）：不写目标，并把被按下的 0x1700~0x1706
 *          周期复位成 0（HMI 按钮回弹；不积压，切回手动不补发旧按键）。
 *      0x1500~0x1506 由此变成 C51 独占写入，HMI 不再直接写。
 *
 *  【应答帧最大情况（上电同步 / 保存全部配置 + 校时）】
 *      4 状态项 : 4 * (2+1) = 12 字节
 *      6 校时项 : 6 * (2+1) = 18 字节
 *      13 清洗项: 12*4 + 3 = 51 字节
 *      3 Modbus : 3 * 3 = 9 字节
 *      0xC8     : 3 字节
 *      数据区 LEN = 93 字节，整帧 100 字节 <= 128 字节。
 *
 *  【RTC（2026-12-25 定稿：屏无 RTC 硬件）】
 *      - 当前时间来源：MCU 请求帧 ID 0x80（秒变化时才携带，约 1s 一次，6 字节
 *        年(0~99)/月/日/时/分/秒）。
 *      - 主界面实时显示：系统变量 0x0010（4 字：年 月 日 星期 时 分 秒 保留）。
 *        屏自身无 RTC 硬件不会自走，C51 每次收到 0x80 即写一次 0x0010
 *        （VmWriteSysRtc，星期由 C51 按 0=周一..6=周日计算），因此主界面约每秒跳一次。
 *      - 校准页 0x2102~0x210C 仍不自动跟随，只在 HMI 写 0x2100=0x0D0D 时
 *        用 0x80 缓存填一次。
 *      - 加载（仅触发时填一次）：HMI 写 0x2100 = 0x0D0D -> C51 清 0，用 0x80 缓存
 *        重填 0x2102~0x210C（年 +2000）；之后界面保持用户看到的值，不再跟随。
 *      - 校准下发：HMI 写 0x210E = 0x0D0D -> C51 清 0，读取并校验 0x2102~0x210C，
 *        年份减去 2000 后经 ID 0x20~0x25（各 1 字节）在后续应答中连续附带
 *        约 50 帧（0.5s），由 MCU 写入 RTC（MCU 侧对相同值去重）。
 *
 *  【通信中断】
 *      3s（宏 LINK_TIMEOUT_MS）内未收到合法请求帧 -> 内部标志 s_bLinkLost = 1；
 *      一旦收到合法帧立即清 0。**不占用 VP**（2026-12-25 取消 0x1510），
 *      供脚本/接口查询用 DeviceHandlerIsLinkAlive()。
 *
 *  【报警页（2026-12-25 新增：MCU 0x90 报警异常索引；8 页 × 7 条 = 56 条）】
 *      - MCU 检测到异常时在请求帧里带 ID 0x90（1 字节索引 1~4），只发一次
 *        （收到本端应答即停，见 screen_link.c）；索引与英文文本：
 *          1 Collect ball valve closing timeout
 *          2 Collect ball valve opening timeout
 *          3 Launch ball valve closing timeout
 *          4 Launch ball valve opening timeout
 *      - 本端收到后把一条记录拼成字符串写入报警页 VP（中英文各一套，同一全局序号）：
 *          英文页 0x4000~0x4E00：ASCII "YYYY-MM-DD HH:MM:SS <英文文本>"
 *          中文页 0x5000~0x5E00：GBK  "YYYY-MM-DD HH:MM:SS <中文文本>"
 *             中文文本每字 2 字节：收球阀关超时 / 收球阀开超时 /
 *             发球阀关超时 / 发球阀开超时（共 6 字 = 12 字节）
 *          时间取最近一次 0x80 缓存
 *        两套页面各 8 页 × 7 条，基地址步进 0x200、页内每条 0x40 字(128 字节)，
 *        全局序号 0~55（0=第1页第1条），新来的永远排第 1 条，旧的整体后移，
 *        第 56 条（第8页第7条）被挤出；中英文页同步维护。
 *      - 断电保持：56 条记录（6 字节时间 + 1 字节索引，中英文共用索引）写屏内
 *        NOR Flash（字地址 0x200 起，256 字 = 512 字节，独立于配置区 0x000），
 *        上电 AlarmInit() 读回并重建 56 条中英文文本。
 *      - 重发去重：同一索引 1s 内再次收到视为 MCU 重发（应答丢失导致），不重复新增。
 *      - 清空：HMI 写 VP 0x1400 = 0x0D0D -> 屏清 0、清空 56 条 RAM 记录、
 *        分批清空 56 条中英文显示并把空记录写回 Flash（掉电后仍为空）。
 *      - VP 刷新策略：报警新增/清空只改 RAM 并置“显示待刷”标志，由 1ms 维护
 *        每次写 1 组（英文 + 中文各 1 条，从第 0 条开始顺序刷），避免阻塞应答。
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  操作员控制状态：串口帧 ID 与 VP 字偏移（相对 0x1500）
 *      ID 0x01 -> 0x1500 清洗状态
 *      ID 0x03 -> 0x1504 发球阀状态
 *      ID 0x04 -> 0x1506 收球阀状态
 *      ID 0x05 -> 0x1508 控制方式
 *  （0x1502 槽位已删除，所以这里不是连续 ID）
 *----------------------------------------------------------------------------*/
#define STATUS_ITEM_COUNT       4

#define ID_POINT_FIRST          0x65
#define ID_POINT_LAST           0x69
#define ID_REPORT_FIRST         0x6A
#define ID_REPORT_LAST          0x6F
#define ID_RTC_SET_FIRST        0x20    /* 屏 -> MCU 校时 6 项（各 1 字节） */
#define ID_RTC_SET_LAST         0x25
#define ID_RTC_SET_COUNT        6
#define ID_RTC_TIME             0x80    /* MCU -> 屏 当前 RTC（6 字节） */
#define ID_STATE_CODE           0xA0
#define ID_ALARM                0x90    /* MCU -> 屏 报警异常索引 1~4（1 字节） */

/* 报警页落盘：屏内 NOR Flash 字地址 0x200（字节偏移 0x400），避开配置区 0x000
 * 布局：2 头 + 56 条 × 4 字 + 2 CRC = 228 字，按 256 字（512 字节，占满 0xFF00
 * 缓存区一次写入）对齐写，尾部补 0  */
#define ALARM_FLASH_ADDR        0x000200UL
#define ALARM_FLASH_WORDS       256U    /* 一次写出长度（228 有效 + 28 补 0） */
#define ALARM_REC_WORDS         226U    /* 2 头 + 56*4 记录，CRC 覆盖到此 */
#define ALARM_FLASH_MAGIC       0x414CU /* 'AL' */
#define ALARM_FLASH_VERSION     0x0100U
#define ALARM_CRC_IDX           226U    /* CRC 存放字下标 [226]/[227] */
#define ALARM_DEDUP_MS          1000UL  /* 同索引重发去重窗口 */
#define ALARM_CLEAR_POLL_MS     100UL   /* 0x1400 清空触发轮询周期 */

#define LINK_TIMEOUT_MS         3000UL  /* Q3：屏侧 3s 无请求帧判通信中断 */
#define BTN_POLL_MS             50UL    /* 按键输入区 0x1700~0x1706 扫描周期 */
#define STATUS_BLINK_MS         700UL   /* 0x1602/0x1604 位背景闪烁半周期 */
#define BALL_STEP_MS            1000UL  /* 0x1600 小球动画左移周期 */
#define RTC_POLL_MS             100UL   /* 0x2100~0x210E 校准页轮询 */
#define RTC_RESEND_REPLIES      50U     /* 校时连续附带帧数（约 0.5s） */

static const u8 code s_au8StatusId[STATUS_ITEM_COUNT] =
{
	0x01, 0x03, 0x04, 0x05
};

static const u8 code s_au8StatusWordOff[STATUS_ITEM_COUNT] =
{
	0, 4, 6, 8
};

/* 0x1500~0x1508 共 9 字 = 18 字节的大端 VP 快照 */
static xdata u8 s_au8StatusVp[VM_STATUS_SPAN_WORDS * 2];

/* 点位/上报缓存：只在数值变化时写 VP，减少总线占用 */
static xdata u8  s_au8PointCache[VM_INPUT_COUNT];
static xdata u16 s_au16ReportCache[VM_REPORT_COUNT];

/* 链路状态 */
static u32 s_u32LastRxTick;
static u8  s_bLinkLost;

/* 按键转发：0x1700~0x1706 -> 0x1500~0x1506（仅手动模式透传） */
static xdata u16 s_au16BtnRegs[VM_BTN_WORDS];
static xdata u8  s_au8BtnFwd[VM_BTN_COUNT];     /* 上一次按键值影子，0xFF=未知 */
static u32 s_u32BtnPollTick;

/* 流程状态显示 */
static u8  s_u8StateCode;
static u8  s_bStateValid;
static u16 s_u16StatusWord;
static u8  s_bBlinkOn;
static u32 s_u32BlinkTick;

/* 小球动画 */
static u8  s_bBallActive;
static u16 s_u16BallAnim;
static u32 s_u32BallTick;

/* RTC：MCU 0x80 送来的最近一次当前时间缓存（年 0~99, 月, 日, 时, 分, 秒）
 * 2026-12-24 定稿：不自动跟随 MCU 时间刷新 0x2102~0x210C，
 * 仅在 HMI 写 0x2100=0x0D0D 触发加载时，用该缓存重填一次。 */
static u8  s_au8McuRtc[6];
static u8  s_bMcuRtcValid;
/* 待下发 MCU 的 0x20~0x25 数据（年 0~99, 月, 日, 时, 分, 秒） */
static u8  s_au8RtcSend[6];
static u8  s_bRtcSendPending;
static u8  s_u8RtcResend;
static u32 s_u32RtcPollTick;
/* 0x2100~0x210E 一次总线快照（15 字，偶数下标有效）：
 *   [0]=0x2100加载触发 [2/4/6/8/10/12]=0x2102~0x210C 年月日时分秒 [14]=0x210E下发触发 */
static xdata u16 s_au16RtcRegs[15];
static xdata u16 s_au16RtcFields[6];

/* 报警页（第 1 页 7 条）：RAM 记录 [年 月 日 时 分 秒 索引] + 拼串缓冲 + 落盘缓冲 */
static xdata u8  s_au8AlarmRec[VM_ALARM_MAX_COUNT][7];
static xdata u8  s_au8AlarmBuf[VM_ALARM_ENTRY_BYTES];
static xdata u16 s_au16AlarmFlash[ALARM_FLASH_WORDS];
static u8  s_u8AlarmLastIdx;
static u32 s_u32AlarmLastTick;
static u8  s_bAlarmDirty;
static u8  s_bAlarmViewDirty;          /* 1=有报警行待刷进 VP（每次刷 1 条） */
static u8  s_u8AlarmViewIdx;           /* 下一条要刷的全局序号 0~55 */
static u32 s_u32AlarmClearTick;        /* 0x1400 清空触发轮询计时 */
static xdata u8 s_au8AlarmClear[2];    /* 0x1400 读回缓冲 */


/*------------------------------------------------------------------------------
 *  内部：状态码 -> 0x1602/0x1604 的位掩码
 *      0x00 待机    -> bit0      0x01 发球阀开 -> bit1
 *      0x02 发射小球 -> bit2     0x03 发球阀关 -> bit3
 *      0x04 收球阀开 -> bit4     0x05 收回小球 -> bit5
 *      0x06 收球阀关 -> bit6     0x07 流程间隔 -> bit8
 *      （bit7 收球间隔当前无对应 0xA0 状态，预留）
 *----------------------------------------------------------------------------*/
static u16 StateBitMask(u8 u8Code)
{
	if (u8Code <= 6)
	{
		return (u16)(1U << u8Code);
	}
	if (u8Code == 7)
	{
		return (u16)(1U << 8);
	}
	return 1U;
}


/*------------------------------------------------------------------------------
 *  内部：流程状态变化处理
 *----------------------------------------------------------------------------*/
static void OnStateCode(u8 u8Code)
{
	if (u8Code > 7)
	{
		return;
	}
	if ((s_bStateValid != 0) && (u8Code == s_u8StateCode))
	{
		return;
	}

	s_u8StateCode  = u8Code;
	s_bStateValid  = 1;
	s_u16StatusWord = StateBitMask(u8Code);

	/* 进入新状态：立刻点亮该状态位背景，并重新开始 700ms 闪烁计时 */
	s_bBlinkOn = 1;
	ResetTimerCount(&s_u32BlinkTick);
	VmWriteStatusBits(s_u16StatusWord);

	/* 小球动画：发球阀开~收球阀关（状态 1~6）期间运行；
	 * 待机/流程间隔/未知状态停止并复位到 0x0001。 */
	if ((u8Code >= 1) && (u8Code <= 6))
	{
		if (s_bBallActive == 0)
		{
			s_bBallActive = 1;
			s_u16BallAnim = 0x0001;
			VmWriteBallAnim(s_u16BallAnim);
			ResetTimerCount(&s_u32BallTick);
		}
	}
	else
	{
		if (s_bBallActive != 0)
		{
			s_bBallActive = 0;
			s_u16BallAnim = 0x0001;
			VmWriteBallAnim(s_u16BallAnim);
		}
	}
}


/*------------------------------------------------------------------------------
 *  内部：把校准页 0x2102~0x210C 的 6 个 u16 转成下发字节
 *      年：2026 -> 26（HMI 显示含 +2000；若填 0~99 也按已偏移处理）
 *      返回 1=合法可下发，0=非法（不发送）
 *----------------------------------------------------------------------------*/
static u8 RtcFieldsToBytes(const u16 *pFields, u8 *pOut6)
{
	u16 u16Year;

	u16Year = pFields[0];
	if ((u16Year >= 2000U) && (u16Year <= 2099U))
	{
		u16Year -= 2000U;
	}
	else if (u16Year > 99U)
	{
		return 0;
	}

	if ((pFields[1] < 1U) || (pFields[1] > 12U))
	{
		return 0;
	}
	if ((pFields[2] < 1U) || (pFields[2] > 31U))
	{
		return 0;
	}
	if ((pFields[3] > 23U) || (pFields[4] > 59U) || (pFields[5] > 59U))
	{
		return 0;
	}

	pOut6[0] = (u8)u16Year;
	pOut6[1] = (u8)pFields[1];
	pOut6[2] = (u8)pFields[2];
	pOut6[3] = (u8)pFields[3];
	pOut6[4] = (u8)pFields[4];
	pOut6[5] = (u8)pFields[5];
	return 1;
}


/*------------------------------------------------------------------------------
 *  内部：把 MCU 当前时间缓存写入 0x2102~0x210C（年 +2000）
 *      仅在 0x2100 触发加载时调用一次，不自动跟随。
 *----------------------------------------------------------------------------*/
static void RtcWriteDisplayFromCache(void)
{
	u8 i;
	u16 u16Year;

	if (s_bMcuRtcValid == 0)
	{
		return;
	}

	u16Year = (u16)s_au8McuRtc[0];
	if (u16Year <= 99U)
	{
		u16Year += 2000U;
	}
	s_au16RtcFields[0] = u16Year;
	for (i = 1; i < 6; i++)
	{
		s_au16RtcFields[i] = (u16)s_au8McuRtc[i];
	}

	VmWriteRtcFields(s_au16RtcFields);
}


/*------------------------------------------------------------------------------
 *  内部：每 100ms 读 0x2100~0x210E 一次，处理校准页加载/下发
 *      1) 0x210E = 0x0D0D：读取当前 6 项，校验通过则转 6 字节并连续下发；
 *      2) 0x2100 = 0x0D0D：清 0，从 MCU 缓存重填 6 项（仅触发时填一次，
 *         不自动跟随 MCU 时间刷新）。
 *----------------------------------------------------------------------------*/
static void RtcPollProcess(void)
{
	u8 i;

	VmReadRtcRegs(s_au16RtcRegs);

	/* 用当前读到的 6 项更新工作副本（偶数地址步进：0x2102 + i*2 -> 下标 2+i*2） */
	for (i = 0; i < 6; i++)
	{
		s_au16RtcFields[i] = s_au16RtcRegs[2 + i * 2];
	}

	/* ---- 1. 下发触发（先用当前读到的值，避免被后续覆盖） ---- */
	if (s_au16RtcRegs[14] == VM_RTC_TRIG_MAGIC)
	{
		VmClearRtcTrig(VM_RTC_SET_TRIG_VP);

		if (RtcFieldsToBytes(s_au16RtcFields, s_au8RtcSend) != 0)
		{
			s_bRtcSendPending = 1;
			s_u8RtcResend = RTC_RESEND_REPLIES;
		}
		/* 非法值：不发送，保持界面值由用户修正 */
	}

	/* ---- 2. 加载触发：从 MCU 最近一次 0x80 缓存重填一次 ---- */
	if (s_au16RtcRegs[0] == VM_RTC_TRIG_MAGIC)
	{
		VmClearRtcTrig(VM_RTC_LOAD_TRIG_VP);
		RtcWriteDisplayFromCache();
	}
}


/*------------------------------------------------------------------------------
 *  内部：报警页（0x4000 起 7 条，每条 0x40 字 = 128 字节）
 *----------------------------------------------------------------------------*/
static u8 AlarmPut2(u8 xdata *pDst, u8 u8Pos, u8 u8Val)
{
	pDst[u8Pos++] = (u8)('0' + (u8)(u8Val / 10U));
	pDst[u8Pos++] = (u8)('0' + (u8)(u8Val % 10U));
	return u8Pos;
}


static u8 AlarmPutStr(u8 xdata *pDst, u8 u8Pos, char code *pSrc)
{
	while (*pSrc != '\0')
	{
		pDst[u8Pos++] = (u8)(*pSrc);
		pSrc++;
	}
	return u8Pos;
}


/* 按索引追加英文报警文本（GBK 编码下 ASCII 与 GBK 一致） */
static u8 AlarmPutText(u8 xdata *pDst, u8 u8Pos, u8 u8Idx)
{
	if (u8Idx == 1U)
	{
		u8Pos = AlarmPutStr(pDst, u8Pos, "Collect ball valve closing timeout");
	}
	else if (u8Idx == 2U)
	{
		u8Pos = AlarmPutStr(pDst, u8Pos, "Collect ball valve opening timeout");
	}
	else if (u8Idx == 3U)
	{
		u8Pos = AlarmPutStr(pDst, u8Pos, "Launch ball valve closing timeout");
	}
	else if (u8Idx == 4U)
	{
		u8Pos = AlarmPutStr(pDst, u8Pos, "Launch ball valve opening timeout");
	}
	return u8Pos;
}


/* 中文报警文本（GBK 编码，每条 6 字 = 12 字节）：
 *   索引 1: 收球阀关超时  CA D5 C7 F2 B7 A7 B9 D8 B3 AC CA B1
 *   索引 2: 收球阀开超时  CA D5 C7 F2 B7 A7 BF AA B3 AC CA B1
 *   索引 3: 发球阀关超时  B7 A2 C7 F2 B7 A7 B9 D8 B3 AC CA B1
 *   索引 4: 发球阀开超时  B7 A2 C7 F2 B7 A7 BF AA B3 AC CA B1 */
static code u8 s_au8CnText[4][12] =
{
	{ 0xCA, 0xD5, 0xC7, 0xF2, 0xB7, 0xA7, 0xB9, 0xD8, 0xB3, 0xAC, 0xCA, 0xB1 },
	{ 0xCA, 0xD5, 0xC7, 0xF2, 0xB7, 0xA7, 0xBF, 0xAA, 0xB3, 0xAC, 0xCA, 0xB1 },
	{ 0xB7, 0xA2, 0xC7, 0xF2, 0xB7, 0xA7, 0xB9, 0xD8, 0xB3, 0xAC, 0xCA, 0xB1 },
	{ 0xB7, 0xA2, 0xC7, 0xF2, 0xB7, 0xA7, 0xBF, 0xAA, 0xB3, 0xAC, 0xCA, 0xB1 }
};


/* 按索引追加中文报警文本（GBK，每字 2 字节） */
static u8 AlarmPutCnText(u8 xdata *pDst, u8 u8Pos, u8 u8Idx)
{
	u8 i;
	u8 u8Row;

	if ((u8Idx < 1U) || (u8Idx > 4U))
	{
		return u8Pos;
	}
	u8Row = (u8)(u8Idx - 1U);
	for (i = 0; i < 12U; i++)
	{
		pDst[u8Pos++] = s_au8CnText[u8Row][i];
	}
	return u8Pos;
}


/* 写时间前缀 "YYYY-MM-DD HH:MM:SS "（20 字节），返回下一个写入位置 */
static u8 AlarmPutDateTime(u8 xdata *pDst, u8 xdata *pRec)
{
	u8  u8Pos;
	u16 u16Year;

	u8Pos = 0;
	u16Year = (u16)pRec[0];
	if (u16Year <= 99U)
	{
		u16Year += 2000U;
	}
	pDst[u8Pos++] = (u8)('0' + (u8)(u16Year / 1000U));
	u16Year %= 1000U;
	pDst[u8Pos++] = (u8)('0' + (u8)(u16Year / 100U));
	u8Pos = AlarmPut2(pDst, u8Pos, (u8)(u16Year % 100U));

	pDst[u8Pos++] = '-';
	u8Pos = AlarmPut2(pDst, u8Pos, pRec[1]);
	pDst[u8Pos++] = '-';
	u8Pos = AlarmPut2(pDst, u8Pos, pRec[2]);
	pDst[u8Pos++] = ' ';
	u8Pos = AlarmPut2(pDst, u8Pos, pRec[3]);
	pDst[u8Pos++] = ':';
	u8Pos = AlarmPut2(pDst, u8Pos, pRec[4]);
	pDst[u8Pos++] = ':';
	u8Pos = AlarmPut2(pDst, u8Pos, pRec[5]);
	pDst[u8Pos++] = ' ';
	return u8Pos;
}


/* 由一条记录 [yy mm dd hh mi ss idx] 生成英文 128 字节显示串：
 *   "YYYY-MM-DD HH:MM:SS <English text>"，其余补空格；索引 0 表示空行（全空格） */
static void AlarmBuildEntry(u8 xdata *pDst, u8 xdata *pRec)
{
	u8  i;
	u8  u8Pos;

	for (i = 0; i < VM_ALARM_ENTRY_BYTES; i++)
	{
		pDst[i] = ' ';
	}
	if (pRec[6] == 0U)
	{
		return;
	}

	u8Pos = AlarmPutDateTime(pDst, pRec);
	u8Pos = AlarmPutText(pDst, u8Pos, pRec[6]);
}


/* 由一条记录生成中文 128 字节显示串（GBK）：
 *   "YYYY-MM-DD HH:MM:SS <中文文本>"，其余补空格；索引 0 表示空行（全空格） */
static void AlarmBuildEntryCn(u8 xdata *pDst, u8 xdata *pRec)
{
	u8  i;
	u8  u8Pos;

	for (i = 0; i < VM_ALARM_ENTRY_BYTES; i++)
	{
		pDst[i] = ' ';
	}
	if (pRec[6] == 0U)
	{
		return;
	}

	u8Pos = AlarmPutDateTime(pDst, pRec);
	u8Pos = AlarmPutCnText(pDst, u8Pos, pRec[6]);
}


/* 把 56 条记录写进 NOR Flash（带 magic/version/CRC，256 字一次写） */
static void AlarmSaveFlash(void)
{
	u8  i;
	u16 u16W;
	u16 u16Crc;

	s_au16AlarmFlash[0] = ALARM_FLASH_MAGIC;
	s_au16AlarmFlash[1] = ALARM_FLASH_VERSION;
	for (i = 0; i < (u8)VM_ALARM_MAX_COUNT; i++)
	{
		s_au16AlarmFlash[2U + (u16)i * 4U + 0U] =
			(u16)(((u16)s_au8AlarmRec[i][0] << 8) | (u16)s_au8AlarmRec[i][1]);
		s_au16AlarmFlash[2U + (u16)i * 4U + 1U] =
			(u16)(((u16)s_au8AlarmRec[i][2] << 8) | (u16)s_au8AlarmRec[i][3]);
		s_au16AlarmFlash[2U + (u16)i * 4U + 2U] =
			(u16)(((u16)s_au8AlarmRec[i][4] << 8) | (u16)s_au8AlarmRec[i][5]);
		s_au16AlarmFlash[2U + (u16)i * 4U + 3U] = (u16)s_au8AlarmRec[i][6];
	}
	/* 尾部补 0 到整次写出长度（u16 循环，避免 u8 装不下 256） */
	for (u16W = (u16)ALARM_REC_WORDS; u16W < (u16)ALARM_FLASH_WORDS; u16W++)
	{
		s_au16AlarmFlash[u16W] = 0;
	}
	u16Crc = ProtocolCrc16((const u8 *)s_au16AlarmFlash, (u16)(ALARM_REC_WORDS * 2U));
	s_au16AlarmFlash[ALARM_CRC_IDX] = u16Crc;
	s_au16AlarmFlash[ALARM_CRC_IDX + 1U] = (u16)(~u16Crc);

	ConfigFlashWrite(ALARM_FLASH_ADDR, (u8 *)s_au16AlarmFlash, ALARM_FLASH_WORDS);
}


/* 标记 56 条显示待刷，由 1ms 维护每次写 1 条（避免一次写 56 条阻塞应答） */
static void AlarmMarkViewAll(void)
{
	s_u8AlarmViewIdx  = 0;
	s_bAlarmViewDirty = 1;
}


/* 按 RAM 第 idx 条（0~55）生成文本并写 VP（英文页 + 中文页各一条；空记录 = 全空格） */
static void AlarmFlushRow(u8 u8Idx)
{
	AlarmBuildEntry(s_au8AlarmBuf, s_au8AlarmRec[u8Idx]);
	VmWriteAlarmEntry(u8Idx, s_au8AlarmBuf);
	AlarmBuildEntryCn(s_au8AlarmBuf, s_au8AlarmRec[u8Idx]);
	VmWriteAlarmCnEntry(u8Idx, s_au8AlarmBuf);
}


/* 清空 56 条记录（RAM）+ 标记整片重刷 + 下次落盘写空 Flash */
static void AlarmClearAll(void)
{
	u8 i;
	u8 j;

	for (i = 0; i < (u8)VM_ALARM_MAX_COUNT; i++)
	{
		for (j = 0; j < 7U; j++)
		{
			s_au8AlarmRec[i][j] = 0;
		}
	}
	s_u8AlarmLastIdx = 0;
	s_bAlarmDirty = 1;
	AlarmMarkViewAll();
}


/* 上电：从 NOR Flash 读回 56 条记录并标记整片重刷（Flash 无效则全部为空行） */
static void AlarmInit(void)
{
	u8  i;
	u8  bOk;
	u16 u16Crc;

	for (i = 0; i < (u8)VM_ALARM_MAX_COUNT; i++)
	{
		s_au8AlarmRec[i][0] = 0;
		s_au8AlarmRec[i][1] = 0;
		s_au8AlarmRec[i][2] = 0;
		s_au8AlarmRec[i][3] = 0;
		s_au8AlarmRec[i][4] = 0;
		s_au8AlarmRec[i][5] = 0;
		s_au8AlarmRec[i][6] = 0;
	}
	s_u8AlarmLastIdx  = 0;
	s_u32AlarmLastTick = GetCurTimerCount();
	s_bAlarmDirty = 0;
	ResetTimerCount(&s_u32AlarmClearTick);

	ConfigFlashRead(ALARM_FLASH_ADDR, (u8 *)s_au16AlarmFlash, ALARM_FLASH_WORDS);

	bOk = 0;
	if ((s_au16AlarmFlash[0] == ALARM_FLASH_MAGIC) &&
	    (s_au16AlarmFlash[1] == ALARM_FLASH_VERSION))
	{
		u16Crc = ProtocolCrc16((const u8 *)s_au16AlarmFlash, (u16)(ALARM_REC_WORDS * 2U));
		if ((s_au16AlarmFlash[ALARM_CRC_IDX] == u16Crc) &&
		    (s_au16AlarmFlash[ALARM_CRC_IDX + 1U] == (u16)(~u16Crc)))
		{
			bOk = 1;
		}
	}

	if (bOk != 0)
	{
		for (i = 0; i < (u8)VM_ALARM_MAX_COUNT; i++)
		{
			s_au8AlarmRec[i][0] = (u8)(s_au16AlarmFlash[2U + (u16)i * 4U + 0U] >> 8);
			s_au8AlarmRec[i][1] = (u8)(s_au16AlarmFlash[2U + (u16)i * 4U + 0U] & 0x00FFU);
			s_au8AlarmRec[i][2] = (u8)(s_au16AlarmFlash[2U + (u16)i * 4U + 1U] >> 8);
			s_au8AlarmRec[i][3] = (u8)(s_au16AlarmFlash[2U + (u16)i * 4U + 1U] & 0x00FFU);
			s_au8AlarmRec[i][4] = (u8)(s_au16AlarmFlash[2U + (u16)i * 4U + 2U] >> 8);
			s_au8AlarmRec[i][5] = (u8)(s_au16AlarmFlash[2U + (u16)i * 4U + 2U] & 0x00FFU);
			s_au8AlarmRec[i][6] = (u8)(s_au16AlarmFlash[2U + (u16)i * 4U + 3U] & 0x00FFU);
		}
	}

	/* 56 条 VP 显示由 1ms 维护逐条重建（启动时不一次性写 56 条） */
	AlarmMarkViewAll();
}


/* 收到 MCU 0x90 报警索引：新增一条并整体后移，新记录永远在全局第 0 条（第一页第一行） */
static void AlarmOnIndex(u8 u8Idx)
{
	u8 i;

	if ((u8Idx < 1U) || (u8Idx > 4U))
	{
		return;
	}

	/* 同一索引 1s 内再次到达：视为 MCU 未收到应答后的重发，不重复记录 */
	if ((u8Idx == s_u8AlarmLastIdx) &&
	    (TimerIsTimeout(s_u32AlarmLastTick, ALARM_DEDUP_MS) == 0))
	{
		return;
	}
	s_u8AlarmLastIdx = u8Idx;
	ResetTimerCount(&s_u32AlarmLastTick);

	/* 1) RAM 记录后移（原第 56 条被挤出） */
	for (i = (u8)(VM_ALARM_MAX_COUNT - 1U); i > 0U; i--)
	{
		s_au8AlarmRec[i][0] = s_au8AlarmRec[i - 1U][0];
		s_au8AlarmRec[i][1] = s_au8AlarmRec[i - 1U][1];
		s_au8AlarmRec[i][2] = s_au8AlarmRec[i - 1U][2];
		s_au8AlarmRec[i][3] = s_au8AlarmRec[i - 1U][3];
		s_au8AlarmRec[i][4] = s_au8AlarmRec[i - 1U][4];
		s_au8AlarmRec[i][5] = s_au8AlarmRec[i - 1U][5];
		s_au8AlarmRec[i][6] = s_au8AlarmRec[i - 1U][6];
	}
	/* 2) 新记录：当前 MCU 时间（0x80 缓存）+ 索引 */
	for (i = 0; i < 6U; i++)
	{
		s_au8AlarmRec[0][i] = (s_bMcuRtcValid != 0) ? s_au8McuRtc[i] : 0U;
	}
	s_au8AlarmRec[0][6] = u8Idx;

	/* 3) 整片显示待重刷（1ms 维护从第 0 条开始逐条写，新报警最先显示） */
	AlarmMarkViewAll();

	/* 4) 置脏标志：由 1ms 维护写 NOR Flash，避免占用收帧应答时间 */
	s_bAlarmDirty = 1;
}


/* 轮询 0x1400：值为 0x0D0D 时清 0 并清空全部报警（显示 + 存储） */
static void AlarmPollClear(void)
{
	sys_read_vp(VM_ALARM_CLEAR_VP, s_au8AlarmClear, 1);

	if ((s_au8AlarmClear[0] == (u8)((u16)VM_ALARM_CLEAR_MAGIC >> 8)) &&
	    (s_au8AlarmClear[1] == (u8)((u16)VM_ALARM_CLEAR_MAGIC & 0x00FFU)))
	{
		VmClearAlarmTrig();
		AlarmClearAll();
	}
}


/*------------------------------------------------------------------------------
 *  内部：按键转发 0x1700~0x1706 -> 0x1500~0x1506（每 50ms 一次）
 *      0x1700 清洗 -> 0x1500，0x1702 复位 -> 0x1502，
 *      0x1704 发球阀开 -> 0x1504，0x1706 收球阀开 -> 0x1506。
 *      仅 0x1508=1（手动）时把按键值(0/1)写到目标地址（变化才写一次）；
 *      自动(2)/远程(0)：不写目标，并周期把被按下的按键变量本身复位成 0，
 *        - 自动态按下的按键立即被“吃掉”并回弹（HMI 按钮不会停在按下态），
 *          不会积压到切回手动时才动作；
 *        - 自动态按钮即使被按下，MCU 收到的 0x1500~0x1506 保持不变。
 *----------------------------------------------------------------------------*/
static void BtnSyncProcess(void)
{
	u8  i;
	u8  u8Val;
	u8  u8Mode;
	static idata u16 s_u16Tmp;

	VmReadBtnArea(s_au16BtnRegs);

	/* 控制方式 0x1508 低字节：取最近一次应答读回的 0x1500~0x1508 快照 */
	u8Mode = s_au8StatusVp[VM_MODE_WORD_OFF * 2 + 1];

	if (u8Mode != VM_MODE_MANUAL)
	{
		/* 自动/远程：按键不生效；被按下的按键变量周期清 0（只在非 0 时写） */
		s_u16Tmp = 0;
		for (i = 0; i < VM_BTN_COUNT; i++)
		{
			if (s_au16BtnRegs[(u16)i * 2U] != 0)
			{
				sys_write_vp((u16)(VM_BTN_BASE + (u16)i * 2U),
				             (u8 *)&s_u16Tmp, 1);
			}
			/* 按键变量已回 0：影子同步为 0，切回手动时不补发旧按键 */
			s_au8BtnFwd[i] = 0;
		}
		return;
	}

	for (i = 0; i < VM_BTN_COUNT; i++)
	{
		u8Val = (s_au16BtnRegs[(u16)i * 2U] != 0) ? 1 : 0;
		if (s_au8BtnFwd[i] == u8Val)
		{
			continue;
		}
		s_u16Tmp = (u16)u8Val;
		sys_write_vp((u16)(VM_STATUS_BASE + (u16)i * 2U),
		             (u8 *)&s_u16Tmp, 1);
		s_au8BtnFwd[i] = u8Val;
	}
}


/*------------------------------------------------------------------------------
 *  内部：每 1ms 的界面/链路维护
 *----------------------------------------------------------------------------*/
static void DeviceUiTick1ms(void)
{
	/* 1. 3s 通信中断判定（只置内部标志，不写 VP） */
	if (s_bLinkLost == 0)
	{
		if (TimerIsTimeout(s_u32LastRxTick, LINK_TIMEOUT_MS) != 0)
		{
			s_bLinkLost = 1;
		}
	}

	/* 2. 状态位背景闪烁：每 700ms 交替显示/清除当前状态位 */
	if (TimerIsPeriod(&s_u32BlinkTick, STATUS_BLINK_MS) != 0)
	{
		s_bBlinkOn = (s_bBlinkOn != 0) ? 0 : 1;
		VmWriteStatusBits((s_bBlinkOn != 0) ? s_u16StatusWord : 0);
	}

	/* 3. 小球动画：运行期间 1s 左移一次，bit15 后回 bit0 */
	if (s_bBallActive != 0)
	{
		if (TimerIsPeriod(&s_u32BallTick, BALL_STEP_MS) != 0)
		{
			if (s_u16BallAnim == 0x8000U)
			{
				s_u16BallAnim = 0x0001;
			}
			else
			{
				s_u16BallAnim = (u16)(s_u16BallAnim << 1);
			}
			VmWriteBallAnim(s_u16BallAnim);
		}
	}

	/* 4. 校时来源轮询 */
	if (TimerIsPeriod(&s_u32RtcPollTick, RTC_POLL_MS) != 0)
	{
		RtcPollProcess();
	}

	/* 5. 按键转发（0x1700~0x1706 -> 0x1500~0x1506，仅手动） */
	if (TimerIsPeriod(&s_u32BtnPollTick, BTN_POLL_MS) != 0)
	{
		BtnSyncProcess();
	}

	/* 6. 报警显示刷新：每次写 1 条（全局序号 0~55 顺序，整片 56 次刷完），
	 *    新报警/清空只置待刷标志，避免一次写 56 条阻塞请求应答 */
	if (s_bAlarmViewDirty != 0)
	{
		AlarmFlushRow(s_u8AlarmViewIdx);
		if (s_u8AlarmViewIdx >= (u8)(VM_ALARM_MAX_COUNT - 1U))
		{
			s_bAlarmViewDirty = 0;
		}
		else
		{
			s_u8AlarmViewIdx++;
		}
	}

	/* 7. 报警清空触发：0x1400 == 0x0D0D -> 清 0 并清空全部报警（显示 + 存储） */
	if (TimerIsPeriod(&s_u32AlarmClearTick, ALARM_CLEAR_POLL_MS) != 0)
	{
		AlarmPollClear();
	}

	/* 8. 报警记录落盘（有新报警/清空时才写，避开收帧应答时间） */
	if (s_bAlarmDirty != 0)
	{
		s_bAlarmDirty = 0;
		AlarmSaveFlash();
	}
}


/*------------------------------------------------------------------------------
 *  内部：组应答并发送
 *----------------------------------------------------------------------------*/
static void SendReply(void)
{
	static idata u8 s_au8ItemBuf[8];
	u8  u8I;
	u8  u8B;
	u8  u8Bytes;
	u8  u8Subcode;
	u8  u8Start;
	u8  u8End;
	u16 u16Len;
	u16 u16OffByte;

	/* 一次总线占用读 9 个字（0x1500~0x1508） */
	VmReadStatusArea(s_au8StatusVp);

	ProtocolReplyBegin();

	/* ---- 1. 操作员控制状态：1 字节，取 VP 低字节 ---- */
	for (u8I = 0; u8I < STATUS_ITEM_COUNT; u8I++)
	{
		u16OffByte = (u16)s_au8StatusWordOff[u8I] * 2U;
		ProtocolReplyAdd(s_au8StatusId[u8I],
		                 &s_au8StatusVp[u16OffByte + 1U], 1);
	}

	/* ---- 2. 校时 0x20~0x25（若有待发）：6 项各 1 字节 ---- */
	if (s_bRtcSendPending != 0)
	{
		for (u8I = 0; u8I < ID_RTC_SET_COUNT; u8I++)
		{
			ProtocolReplyAdd((u8)(ID_RTC_SET_FIRST + u8I),
			                 &s_au8RtcSend[u8I], 1);
		}
		if (s_u8RtcResend > 0)
		{
			s_u8RtcResend--;
		}
		if (s_u8RtcResend == 0)
		{
			s_bRtcSendPending = 0;
		}
	}

	/* ---- 3. 待确认事件：配置数据 + 0xC8 子码 ---- */
	if (ConfigManagerIsPending())
	{
		u8Subcode = ConfigManagerGetPendingSubcode();

		if (u8Subcode == CFG_SUBCODE_CLEAN)
		{
			u8Start = 0;
			u8End   = (u8)(VM_CONFIG_CLEAN_COUNT - 1U);     /* 0~12 */
		}
		else if (u8Subcode == CFG_SUBCODE_MODBUS)
		{
			u8Start = VM_CONFIG_CLEAN_COUNT;                /* 13 */
			u8End   = (u8)(VM_CONFIG_COUNT - 1U);           /* 15 */
		}
		else
		{
			u8Start = 0;
			u8End   = (u8)(VM_CONFIG_COUNT - 1U);           /* 0~15 */
		}

		for (u8I = u8Start; u8I <= u8End; u8I++)
		{
			u8Bytes = ConfigManagerItemBytes(u8I);
			if (u8Bytes == 0)
			{
				continue;
			}
			for (u8B = 0; u8B < u8Bytes; u8B++)
			{
				s_au8ItemBuf[u8B] = ConfigManagerItemByte(u8I, u8B);
			}
			/* 配置项 ID：idx 0~15 -> 0x06~0x15 */
			ProtocolReplyAdd((u8)(0x06U + u8I), s_au8ItemBuf, u8Bytes);
		}

		s_au8ItemBuf[0] = u8Subcode;
		ProtocolReplyAdd(CFG_ID_EVENT_SAVE, s_au8ItemBuf, 1);
	}

	u16Len = ProtocolReplyEnd();
	Uart2SendBuf(ProtocolReplyBuf(), u16Len);
}


void DeviceHandlerInit(void)
{
	u8 i;

	s_u32LastRxTick = GetCurTimerCount();
	s_bLinkLost = 0;

	s_u8StateCode  = 0;
	s_bStateValid  = 0;
	s_u16StatusWord = 1U;
	s_bBlinkOn = 1;
	ResetTimerCount(&s_u32BlinkTick);

	s_bBallActive = 0;
	s_u16BallAnim = 0x0001;
	ResetTimerCount(&s_u32BallTick);

	s_bMcuRtcValid   = 0;
	s_bRtcSendPending = 0;
	s_u8RtcResend    = 0;
	ResetTimerCount(&s_u32RtcPollTick);

	/* 按键转发：影子置“未知”，模拟量的初值由第一次扫描确定 */
	for (i = 0; i < VM_BTN_COUNT; i++)
	{
		s_au8BtnFwd[i] = 0xFF;
	}
	for (i = 0; i < VM_BTN_WORDS; i++)
	{
		s_au16BtnRegs[i] = 0;
	}
	ResetTimerCount(&s_u32BtnPollTick);

	for (i = 0; i < VM_INPUT_COUNT; i++)
	{
		s_au8PointCache[i] = 0xFF;
	}
	for (i = 0; i < VM_REPORT_COUNT; i++)
	{
		s_au16ReportCache[i] = 0xFFFF;
	}
	for (i = 0; i < 6; i++)
	{
		s_au8McuRtc[i]     = 0;
		s_au8RtcSend[i]    = 0;
		s_au16RtcFields[i] = 0;
	}
	for (i = 0; i < 15; i++)
	{
		s_au16RtcRegs[i] = 0;
	}

	/* 报警页：上电从 NOR Flash 恢复 7 条记录并重建 0x4000 起显示 */
	AlarmInit();

	/* 上电给界面一个确定的初始显示：英文/中文状态显示 bit0（待机），
	 * 小球复位到 0x0001；随后由 MCU 0xA0 状态覆盖。 */
	VmWriteStatusBits(0x0001U);
	VmWriteBallAnim(0x0001U);
}


/*------------------------------------------------------------------------------
 *  内部：解析一个数据项并写 VP/内部状态
 *----------------------------------------------------------------------------*/
static void HandleItem(u8 u8Id, u8 u8Bytes, const u8 *pData)
{
	u8  u8Idx;
	u16 u16Val;

	if ((u8Id >= ID_POINT_FIRST) && (u8Id <= ID_POINT_LAST))
	{
		/* 点位状态：1 字节 -> VP 0x3500 + idx*2（变化才写） */
		if (u8Bytes == 1U)
		{
			u8Idx = (u8)(u8Id - ID_POINT_FIRST);
			u16Val = (u16)pData[0];
			if (s_au8PointCache[u8Idx] != u16Val)
			{
				s_au8PointCache[u8Idx] = (u8)u16Val;
				VmWriteInputPoint(u8Idx, pData[0]);
			}
		}
	}
	else if ((u8Id >= ID_REPORT_FIRST) && (u8Id <= ID_REPORT_LAST))
	{
		/* 运行上报：2 字节大端 -> VP 0x3510 + idx*2（变化才写） */
		if (u8Bytes == 2U)
		{
			u8Idx = (u8)(u8Id - ID_REPORT_FIRST);
			u16Val = ((u16)pData[0] << 8) | (u16)pData[1];
			if (s_au16ReportCache[u8Idx] != u16Val)
			{
				s_au16ReportCache[u8Idx] = u16Val;
				VmWriteReportValue(u8Idx, u16Val);
			}
		}
	}
	else if (u8Id == ID_STATE_CODE)
	{
		/* 设备流程状态：1 字节，驱动 0x1600/0x1602/0x1604 */
		if (u8Bytes == 1U)
		{
			OnStateCode(pData[0]);
		}
	}
	else if (u8Id == ID_ALARM)
	{
		/* MCU 报警异常索引：1 字节 1~4，写入 0x4000 起报警页（新来排第一） */
		if (u8Bytes == 1U)
		{
			AlarmOnIndex(pData[0]);
		}
	}
	else if (u8Id == ID_RTC_TIME)
	{
		/* MCU 当前 RTC：6 字节 年(0~99) 月 日 时 分 秒
		 * 1) 缓存一份，供校准页 0x2100 触发加载；
		 * 2) 写 DGUS 系统变量 0x0010，驱动主界面实时 RTC 控件（屏无 RTC 硬件，
		 *    不自走，靠 MCU 每秒一帧 0x80 刷新）。 */
		if (u8Bytes == 6U)
		{
			for (u8Idx = 0; u8Idx < 6U; u8Idx++)
			{
				s_au8McuRtc[u8Idx] = pData[u8Idx];
			}
			s_bMcuRtcValid = 1;
			VmWriteSysRtc(s_au8McuRtc);
		}
	}
	else if (u8Id == CFG_ID_EVENT_ACK)
	{
		/* MCU 保存确认：同子码则清除待确认事件 */
		if (u8Bytes == 1U)
		{
			ConfigManagerOnAck(pData[0]);
		}
	}
}


/*------------------------------------------------------------------------------
 *  每 1ms 调用：界面/链路维护 -> 取帧 -> 解析 -> 应答
 *----------------------------------------------------------------------------*/
void DeviceHandlerProcess(void)
{
	const u8 *pFrame;
	const u8 *pData;
	u8  u8PayloadLen;
	u8  u8Pos;
	u8  u8Next;
	u8  u8Id;
	u8  u8Bytes;

	/* 与是否收到帧无关的周期维护：断链标志、闪烁、动画、校时轮询 */
	DeviceUiTick1ms();

	pFrame = ProtocolPoll(&u8PayloadLen);
	if (pFrame == 0)
	{
		return;
	}

	/* 至少要有 1 个数据项头（ID + 长度 = 2 字节） */
	if (u8PayloadLen < PROTO_ITEM_MIN)
	{
		return;
	}

	/* 收到合法请求帧：刷新心跳并清除通信中断标志 */
	s_u32LastRxTick = GetCurTimerCount();
	if (s_bLinkLost != 0)
	{
		s_bLinkLost = 0;
	}

	u8Pos = 0;
	while (ProtocolItemNext(pFrame, u8PayloadLen, u8Pos,
	                        &u8Id, &u8Bytes, &pData, &u8Next) != 0)
	{
		HandleItem(u8Id, u8Bytes, pData);
		u8Pos = u8Next;
	}

	/* 无论请求里带的是点位状态、上报、状态码还是 E4 确认，都必须应答（一问一答 + 心跳） */
	SendReply();
}


u8 DeviceHandlerIsLinkAlive(void)
{
	return (s_bLinkLost == 0) ? 1 : 0;
}
