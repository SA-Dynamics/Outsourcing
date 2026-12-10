#include "DeviceHandler.h"
#include "Protocol.h"
#include "Uart2.h"
#include "VariableManager.h"

/*==============================================================================
 *  DeviceHandler.c  ——  命令处理与应答调度实现
 *
 *  【主从一问一答的责任划分】
 *  这一层是"从机"，任何时候都不主动发数据。只有收到合法请求帧，
 *  才组一帧应答。所以它没有定时器、没有重发逻辑，逻辑非常短。
 *
 *  相反的，主机(MCU)侧要负责：定时发、超时重发、断线判定。见 MCU 工程。
 *============================================================================*/

/* 连续多久没收到合法帧就判定通信中断（毫秒） */
#define COMMUNICATION_TIMEOUT_MS    200

/* 上一次收到的命令字，用于"同一条命令只执行一次"的边沿检测 */
static u16 s_u16LastCmd = COMMAND_NONE;

/* 最近一次收到合法帧的时刻，用于断线判定 */
static u32 s_u32LastRxTick = 0;

/* 是否已建立过通信（上电后第一次收到帧才算通） */
static u8  s_bLinkEverUp = 0;


/*------------------------------------------------------------------------------
 *  内部：把一个数据项写入命令区影子缓存
 *
 *  只接受落在 0x3500-0x350F 的数据项，其它地址一律忽略。
 *  这样做的原因：屏侧没有理由接受 MCU 往任意 VP 地址写数据，
 *  一旦开放就等于放弃了对界面的控制权，一个 bug 就能把界面冲乱。
 *  如果以后确实需要 MCU 直写某些界面变量（比如让 MCU 控制某个图标的显示），
 *  在这里显式加白名单，不要改成"全部接受"。
 *----------------------------------------------------------------------------*/
static void ApplyCommandItem(u16 u16Addr, const u8 *pData, u8 u8Bytes)
{
	u8  u8I;
	u16 u16Index;
	u16 u16Value;

	if ((u16Addr < VM_CMD_BASE) ||
	    (u16Addr >= (u16)(VM_CMD_BASE + VM_CMD_WORDS)))
	{
		return;                         /* 不在命令区，丢弃 */
	}

	u16Index = (u16)(u16Addr - VM_CMD_BASE);

	/* 帧里的数据是"高字节在前"，这里逐字组装成 u16。
	 * 注意：不要图省事用指针强转整段拷贝 —— u8Bytes 可能是奇数长度
	 * 的边界情况（虽然协议要求偶数），逐字组装最稳。 */
	for (u8I = 0; u8I < u8Bytes; u8I += 2)
	{
		if ((u16Index + (u8I >> 1)) >= VM_CMD_WORDS)
		{
			break;
		}

		u16Value = ((u16)pData[u8I] << 8) | (u16)pData[u8I + 1];
		VmCmdSet((u8)(u16Index + (u8I >> 1)), u16Value);
	}
}


/*------------------------------------------------------------------------------
 *  内部：执行命令
 *
 *  【防重复触发】
 *  MCU 每 10ms 都发一帧，如果命令字一直保持 "启动"，这里每帧都会执行。
 *  所以上层用"与上次不同才执行"的边沿检测。
 *  协议约定：MCU 发完一条命令后，下一帧必须把命令字清 0；
 *  若要连续两次执行同一命令，中间也必须插一帧 0。
 *
 *  【这里的业务逻辑是骨架】
 *  目前只做了状态字的翻转，真正的清洗流程状态机在 ParamSettings.c
 *  或后续的 CleanProcess.c 里实现。这样分层的好处是：协议层与流程解耦，
 *  换流程不用动通信代码。
 *----------------------------------------------------------------------------*/
static void ExecuteCommand(u16 u16Cmd)
{
	switch (u16Cmd)
	{
	case COMMAND_START_CLEAN:
		if (VmReportGet(REPORT_CLEAN_STATE) == CLEAN_STATE_IDLE)
		{
			VmReportSet(REPORT_CLEAN_STATE, CLEAN_STATE_RUNNING);
			VmReportSet(REPORT_STAGE, STAGE_LAUNCH_OPEN);
			VmReportSet(REPORT_LAUNCH_DONE, 0);
		}
		break;

	case COMMAND_STOP_CLEAN:
		VmReportSet(REPORT_CLEAN_STATE, CLEAN_STATE_IDLE);
		VmReportSet(REPORT_STAGE, STAGE_IDLE);
		VmReportSet(REPORT_COUNTDOWN, 0);
		break;

	case COMMAND_RESET_ALARM:
		VmReportSet(REPORT_ALARM_CODE, ALARM_NONE);
		VmReportSet(REPORT_ALARM_MAP_H, 0);
		VmReportSet(REPORT_ALARM_MAP_L, 0);
		VmReportSet(REPORT_CLEAN_STATE, CLEAN_STATE_IDLE);
		break;

	case COMMAND_SAVE_PARAM:
		/* TODO: 通过 VP 0x0008 的 NOR_FLASH_RW_CMD 写片内数据库
		 *       参数区 16 字 = 32 字节，一次写完即可。 */
		VmReportSet(REPORT_PARAM_VERSION,
		            (u16)(VmReportGet(REPORT_PARAM_VERSION) + 1));
		break;

	case COMMAND_LOAD_PARAM:
		/* TODO: 从片内数据库读回，填入命令区缓存后 VmFlushCmd() */
		break;

	case COMMAND_VALVE_MANUAL:
		/* 手动操作阀门属于安全相关动作，只在 RUN_MODE_MANUAL 下允许。
		 * 参数 1 的含义：bit7-4 = 阀编号(0 发球,1 收球)，bit0 = 1 开 / 0 关。 */
		if (VmReportGet(REPORT_RUN_MODE) == RUN_MODE_MANUAL)
		{
			VmReportSet(REPORT_STAGE, STAGE_IDLE);
			VmReportSet(REPORT_CLEAN_STATE, CLEAN_STATE_MANUAL);
		}
		break;

	case COMMAND_NONE:
	default:
		break;                          /* 心跳帧，不做动作 */
	}
}


/*------------------------------------------------------------------------------
 *  内部：组应答帧
 *
 *  应答固定携带"上报区 16 个字"作为一个数据项：
 *      地址 0x1500，长度 32 字节
 *  帧总长 = 2(头) + 1(长度) + 3(项头) + 32(数据) + 2(CRC) + 2(尾) = 42 字节
 *  @115200 传输约 3.6ms，配合请求帧 1.6ms，往返 5.2ms，
 *  在 10ms 周期下余量约 4.8ms，留有充分裕度。
 *
 *  如果以后状态字不够用，两个选择：
 *      1) 增加第二个数据项（地址 0x1510），帧长变成 78 字节，往返约 8.7ms，余量变小；
 *      2) 提升波特率到 460800 后可以随意扩。
 *  不要直接把这一个数据项的长度加到 64 字节 —— 帧会超 128 字节上限。
 *----------------------------------------------------------------------------*/
static void SendReply(void)
{
	u16 u16Len;

	ProtocolReplyBegin();
	ProtocolReplyAdd(VM_REPORT_BASE,
	                 VmReportBuffer(),
	                 (u8)(VM_REPORT_WORDS * 2));
	u16Len = ProtocolReplyEnd();

	Uart2SendBuf(ProtocolReplyBuf(), u16Len);
}


/*------------------------------------------------------------------------------
 *  初始化
 *----------------------------------------------------------------------------*/
void DeviceHandlerInit(void)
{
	s_u16LastCmd    = COMMAND_NONE;
	s_u32LastRxTick = GetTick();
	s_bLinkEverUp   = 0;
}


/*------------------------------------------------------------------------------
 *  处理一帧
 *----------------------------------------------------------------------------*/
void DeviceHandlerProcess(void)
{
	const u8 *pFrame;
	u8  u8PayloadLen;
	u8  u8Pos;
	u8  u8Next;
	u16 u16Addr;
	u8  u8Bytes;
	const u8 *pData;
	u16 u16Cmd;

	/* ---- 1. 取帧 ---- */
	pFrame = ProtocolPoll(&u8PayloadLen);
	if (pFrame == 0)
	{
		return;                         /* 没有新帧，立即返回 */
	}

	/* ---- 2. 遍历数据项，写入命令区 ---- */
	/* 用独立的 u8Next 承接下一项偏移，不要直接把 &u8Pos 当输出参数：
	 * 那样入参和出参指向同一个变量，虽然当前实现是先读值再用，能正常工作，
	 * 但改一次函数内部顺序就会静默出错。 */
	u8Pos = 0;
	while (ProtocolItemNext(pFrame, u8PayloadLen, u8Pos,
	                        &u16Addr, &u8Bytes, &pData, &u8Next))
	{
		ApplyCommandItem(u16Addr, pData, u8Bytes);
		u8Pos = u8Next;
	}

	/* ---- 3. 通信计数 ---- */
	VmReportSet(REPORT_FRAME_COUNT,
	            (u16)(VmReportGet(REPORT_FRAME_COUNT) + 1));
	VmReportSet(REPORT_COMM_STAT,
	            (u16)(ProtocolGetCrcErr() & 0x00FF));

	s_u32LastRxTick = GetTick();
	s_bLinkEverUp   = 1;

	/* ---- 4. 命令执行（边沿触发） ---- */
	u16Cmd = VmCmdGet(CMD_WORD);
	if (u16Cmd != s_u16LastCmd)
	{
		s_u16LastCmd = u16Cmd;
		if (u16Cmd != COMMAND_NONE)
		{
			ExecuteCommand(u16Cmd);
		}
	}

	/* ---- 5. 刷新界面 ---- */
	/* 整块刷，不是逐字刷：一次总线占用搬完 32 字节，
	 * 界面最多滞后一个 DGUS 刷新周期(约 16ms)，看不出来。 */
	VmFlushReport();
	VmFlushCmd();

	/* ---- 6. 应答 ---- */
	SendReply();
}


/*------------------------------------------------------------------------------
 *  通信存活判定
 *
 *  【为什么放在屏侧判断】
 *  MCU 掉线时，屏必须自己知道，否则界面会一直显示最后一帧的旧数据，
 *  操作员以为设备还在正常跑。判定结果用于点亮"通信中断"报警。
 *----------------------------------------------------------------------------*/
u8 DeviceHandlerIsLinkAlive(void)
{
	if (!s_bLinkEverUp)
	{
		return 0;
	}

	if ((u32)(GetTick() - s_u32LastRxTick) > COMMUNICATION_TIMEOUT_MS)
	{
		return 0;
	}

	return 1;
}
