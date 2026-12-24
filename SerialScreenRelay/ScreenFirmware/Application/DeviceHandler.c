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
 *         |  解析 0xE4      -> 通知 ConfigManager 清除待确认事件
 *         v
 *      组应答帧
 *         |  始终带 4 个操作员控制状态（ID 0x01/0x03/0x04/0x05）
 *         |  有待发校时时附带 0x80（6 字节 年 月 日 时 分 秒）
 *         |  有待确认事件时附带配置数据 + 0xC8 子码
 *         v
 *       UART2 发出
 *
 *  【应答帧最大情况（上电同步 / 保存全部配置 + 校时）】
 *      4 状态项 : 4 * (2+1) = 12 字节
 *      0x80     : 2 + 6 = 8 字节
 *      13 清洗项: 12*4 + 3 = 51 字节
 *      3 Modbus : 3 * 3 = 9 字节
 *      0xC8     : 3 字节
 *      数据区 LEN = 83 字节，整帧 90 字节 <= 128 字节。
 *
 *  【校时 0x80 来源】
 *      屏侧无掉电电池；HMI 时间校准页写 DGUS RTC 0x0010（年 月 日 周 时 分 秒）。
 *      C51 每 100ms 读一次 0x0010：
 *        - 年月日时/分变化 -> 判定时间被修改
 *        - 秒变化不是 +1（跳变）-> 判定时间被修改
 *      触发后把 6 字节装入待发缓冲并在后续应答中连续附带 50 帧（约 0.5s）
 *      保证 MCU 收到；之后不再重复发送。
 *
 *  【通信中断】
 *      3s（宏 LINK_TIMEOUT_MS）内未收到合法请求帧 -> 置 VP 0x1510 = 1；
 *      一旦收到合法帧立即清 0。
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
#define ID_RTC_SET              0x80
#define ID_STATE_CODE           0xA0

#define LINK_TIMEOUT_MS         3000UL  /* Q3：屏侧 3s 无请求帧判通信中断 */
#define STATUS_BLINK_MS         700UL   /* 0x1602/0x1604 位背景闪烁半周期 */
#define BALL_STEP_MS            1000UL  /* 0x1600 小球动画左移周期 */
#define RTC_POLL_MS             100UL   /* DGUS RTC 读取轮询 */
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

/* 校时 */
static u8  s_au8RtcRaw[8];
static u8  s_au8RtcPrev[8];
static u8  s_au8RtcSend[6];
static u8  s_bRtcHasSent;
static u8  s_bRtcPending;
static u8  s_u8RtcResend;
static u32 s_u32RtcPollTick;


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
	VmWriteStateCode(u8Code);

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
 *  内部：DGUS RTC 合法性检查（0x0010 读回 8 字节：年 月 日 周 时 分 秒 保留）
 *----------------------------------------------------------------------------*/
static u8 RtcIsValid(const u8 *p)
{
	/* 屏侧无掉电电池，上电后 DGUS RTC 通常是 2000-01-01 默认值；
	 * 用年份下限过滤掉默认值，避免把 MCU 电池保持的正确时间冲掉。
	 * 只有 HMI 校准页被写入合理年份后才允许下发。 */
	if ((p[0] < 20) || (p[0] > 99))
	{
		return 0;
	}
	if ((p[1] < 1) || (p[1] > 12))
	{
		return 0;
	}
	if ((p[2] < 1) || (p[2] > 31))
	{
		return 0;
	}
	if ((p[4] > 23) || (p[5] > 59) || (p[6] > 59))
	{
		return 0;
	}
	return 1;
}


/*------------------------------------------------------------------------------
 *  内部：每 100ms 读 DGUS RTC，判断是否被 HMI 修改
 *----------------------------------------------------------------------------*/
static void RtcPollProcess(void)
{
	u8 i;
	u8 bTrigger;
	u8 u8ExpectSec;

	VmReadRtc(s_au8RtcRaw);
	if (!RtcIsValid(s_au8RtcRaw))
	{
		return;
	}

	bTrigger = 0;
	if (s_bRtcHasSent == 0)
	{
		bTrigger = 1;       /* 上电后首次读到合法时间：下发一次 */
	}
	else
	{
		/* 年/月/日/时任意变化：判定为被修改 */
		if ((s_au8RtcRaw[0] != s_au8RtcPrev[0]) ||
		    (s_au8RtcRaw[1] != s_au8RtcPrev[1]) ||
		    (s_au8RtcRaw[2] != s_au8RtcPrev[2]) ||
		    (s_au8RtcRaw[4] != s_au8RtcPrev[4]))
		{
			bTrigger = 1;
		}
		else if (s_au8RtcRaw[5] != s_au8RtcPrev[5])
		{
			/* 分变化：正常跨分应为“秒从 59 左右回到 0、分 +1”；
			 * 否则说明分被直接修改 */
			if (!((s_au8RtcRaw[5] == (u8)((s_au8RtcPrev[5] + 1U) % 60U)) &&
			      (s_au8RtcPrev[6] >= 57U) && (s_au8RtcRaw[6] <= 2U)))
			{
				bTrigger = 1;
			}
		}
		else if (s_au8RtcRaw[6] != s_au8RtcPrev[6])
		{
			/* 秒变化：正常走时应为 prev+1；跳变说明时间被重设 */
			u8ExpectSec = (u8)((s_au8RtcPrev[6] + 1U) % 60U);
			if (s_au8RtcRaw[6] != u8ExpectSec)
			{
				bTrigger = 1;
			}
		}
	}

	for (i = 0; i < 8; i++)
	{
		s_au8RtcPrev[i] = s_au8RtcRaw[i];
	}

	if (bTrigger != 0)
	{
		s_au8RtcSend[0] = s_au8RtcRaw[0];   /* 年（2 位） */
		s_au8RtcSend[1] = s_au8RtcRaw[1];   /* 月 */
		s_au8RtcSend[2] = s_au8RtcRaw[2];   /* 日 */
		s_au8RtcSend[3] = s_au8RtcRaw[4];   /* 时 */
		s_au8RtcSend[4] = s_au8RtcRaw[5];   /* 分 */
		s_au8RtcSend[5] = s_au8RtcRaw[6];   /* 秒 */
		s_bRtcPending   = 1;
		s_u8RtcResend   = RTC_RESEND_REPLIES;
		s_bRtcHasSent   = 1;
	}
}


/*------------------------------------------------------------------------------
 *  内部：每 1ms 的界面/链路维护
 *----------------------------------------------------------------------------*/
static void DeviceUiTick1ms(void)
{
	/* 1. 3s 通信中断判定 */
	if (s_bLinkLost == 0)
	{
		if (TimerIsTimeout(s_u32LastRxTick, LINK_TIMEOUT_MS) != 0)
		{
			s_bLinkLost = 1;
			VmWriteLinkLost(1);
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

	/* ---- 2. 校时 0x80（若有待发） ---- */
	if (s_bRtcPending != 0)
	{
		ProtocolReplyAdd(ID_RTC_SET, s_au8RtcSend, 6);
		if (s_u8RtcResend > 0)
		{
			s_u8RtcResend--;
		}
		if (s_u8RtcResend == 0)
		{
			s_bRtcPending = 0;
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

	s_bRtcHasSent = 0;
	s_bRtcPending = 0;
	s_u8RtcResend = 0;
	ResetTimerCount(&s_u32RtcPollTick);

	for (i = 0; i < VM_INPUT_COUNT; i++)
	{
		s_au8PointCache[i] = 0xFF;
	}
	for (i = 0; i < VM_REPORT_COUNT; i++)
	{
		s_au16ReportCache[i] = 0xFFFF;
	}
	for (i = 0; i < 8; i++)
	{
		s_au8RtcRaw[i]  = 0;
		s_au8RtcPrev[i] = 0;
	}
	for (i = 0; i < 6; i++)
	{
		s_au8RtcSend[i] = 0;
	}

	/* 上电给界面一个确定的初始显示：英文/中文状态显示 bit0（待机），
	 * 小球复位到 0x0001；随后由 MCU 0xA0 状态覆盖。 */
	VmWriteStatusBits(0x0001U);
	VmWriteBallAnim(0x0001U);
	VmWriteLinkLost(0);
	VmWriteStateCode(0);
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
		VmWriteLinkLost(0);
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
