#include "VariableManager.h"
#include "sys.h"

/*==============================================================================
 *  VariableManager.c  ——  VP 变量影子缓存实现
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  影子缓存
 *
 *  【必须放 xdata 且不能定义时赋初值】
 *  T5L 的 32KB 数据 RAM 映射在 MOVX 0x8000-0xFFFF，要在 sys_init() 之后
 *  才能访问。写成 "static xdata u16 s_u16Report[16] = {0};" 编译器会把
 *  初始化代码放在启动段，早于 sys_init() 执行，写进去无效甚至跑飞。
 *  初值统一在 VariableManagerInit() 里赋。
 *
 *  【C51 是大端】u16 数组在内存里就是"高字节在前、低字节在后"，
 *  与 DGUS 变量空间的 D3->D0 排列完全一致，所以下面可以直接把
 *  (const u8*)s_u16Report 当作帧数据发出，不需要逐字拆字节。
 *----------------------------------------------------------------------------*/
static xdata u16 s_u16Report[VM_REPORT_WORDS];
static xdata u16 s_u16Cmd[VM_CMD_WORDS];


/*------------------------------------------------------------------------------
 *  初始化
 *
 *  上报区初值按"上电默认状态"给：待机、无报警、手动模式。
 *  参数区初值来自操作手册第八章的出厂设置。
 *----------------------------------------------------------------------------*/
void VariableManagerInit(void)
{
	u8 u8I;

	for (u8I = 0; u8I < VM_REPORT_WORDS; u8I++)
	{
		s_u16Report[u8I] = 0;
	}

	for (u8I = 0; u8I < VM_CMD_WORDS; u8I++)
	{
		s_u16Cmd[u8I] = 0;
	}

	/* 上电默认状态 */
	s_u16Report[REPORT_CLEAN_STATE] = CLEAN_STATE_IDLE;
	s_u16Report[REPORT_STAGE]       = STAGE_IDLE;
	s_u16Report[REPORT_LAUNCH_VALVE]= VALVE_STATE_CLOSED;
	s_u16Report[REPORT_COLLECT_VALVE] = VALVE_STATE_CLOSED;
	s_u16Report[REPORT_RUN_MODE]    = RUN_MODE_MANUAL;
	s_u16Report[REPORT_ALARM_CODE]  = ALARM_NONE;

	/* 出厂参数（操作手册第八章）
	 * 这些值随后会被 MCU 下发的参数覆盖，先给出去是为了让界面
	 * 在第一次通信建立之前也有合理显示，不会是一片 0。 */
	s_u16Cmd[CMD_PARAM_INTERVAL]      = 30;		/* 清洗间隔 30 分钟 */
	s_u16Cmd[CMD_PARAM_LAUNCH_TIMES]  = 1;		/* 每次发球 1 遍 */
	s_u16Cmd[CMD_PARAM_LAUNCH_TIME]   = 10;		/* 发球时长 10 秒 */
	s_u16Cmd[CMD_PARAM_COLLECT_TIME]  = 10;		/* 收球时长 10 秒 */
	s_u16Cmd[CMD_PARAM_SHAKE_TIME]    = 0;		/* 震球 0 秒 */
	s_u16Cmd[CMD_PARAM_GAP_TIME]      = 15;		/* 发球-收球间隔 15 秒 */
	s_u16Cmd[CMD_PARAM_LAUNCH_ALM]    = 15;		/* 发球超时 10+5 秒 */
	s_u16Cmd[CMD_PARAM_COLLECT_ALM]   = 15;		/* 收球超时 10+5 秒 */

	/* 【这里故意不调用 VmFlushReport()/VmFlushCmd()】
	 *
	 * 上电整块写 VP 会把 0x1500-0x150F 全部覆盖成上面这些默认值。
	 * 这在"屏侧是 0x15xx 唯一写入者"时是对的，但在当前阶段是错的：
	 *
	 *   1) 界面变量的初值由 DGUS 组态工程负责（控件的初始值、
	 *      数据变量控件的初显值都在 .BIN 里），C51 上电再覆盖一次，
	 *      等于把组态配好的初值冲掉；
	 *   2) 更隐蔽的是 VlushReport 是**整块 16 字**写，即使只改 1 个字，
	 *      也会把其余 15 个字连带覆盖成影子里的值。表现出来就是
	 *      "MCU 只发了一条命令，屏上好几个不相关的变量一起变了"。
	 *
	 * 所以本阶段约定：屏侧对 0x15xx 只读不写，应答时用 VmReadReport()
	 * 直接从 VP 取界面此刻的真实值。等真正接入业务流程、屏侧需要
	 * 驱动界面刷新时，再在这里把两行 Flush 打开（并保证屏侧是所有
	 * 写入者），否则会出现"两个写入者互相覆盖"的抖动。
	 */
}


/*==============================================================================
 *  上报区
 *============================================================================*/

u16 VmReportGet(u8 u8Index)
{
	if (u8Index >= REPORT_INDEX_COUNT)
	{
		return 0;
	}
	return s_u16Report[u8Index];
}


void VmReportSet(u8 u8Index, u16 u16Value)
{
	if (u8Index >= REPORT_INDEX_COUNT)
	{
		return;
	}
	s_u16Report[u8Index] = u16Value;
}


void VmReportSetBit(u8 u8Index, u8 u8Bit, u8 u8Value)
{
	u16 u16Temp;

	if ((u8Index >= REPORT_INDEX_COUNT) || (u8Bit > 15))
	{
		return;
	}

	u16Temp = s_u16Report[u8Index];

	if (u8Value)
	{
		u16Temp |= (u16)(1 << u8Bit);
	}
	else
	{
		u16Temp &= (u16)~(1 << u8Bit);
	}

	s_u16Report[u8Index] = u16Temp;
}


u16 VmReportGetBit(u8 u8Index, u8 u8Bit)
{
	if ((u8Index >= REPORT_INDEX_COUNT) || (u8Bit > 15))
	{
		return 0;
	}

	return (u16)((s_u16Report[u8Index] >> u8Bit) & 0x0001);
}


/*------------------------------------------------------------------------------
 *  整块刷到 VP
 *
 *  VM_REPORT_WORDS = 32 字（16 个槽 x 每槽 2 字）= 64 字节，
 *  覆盖 0x1500-0x151F。sys_write_vp 内部走"整双字批量写"路径，
 *  一次总线占用就搬完，不会让 GUI 刷新掉帧。
 *  调用频率建议 <= 每 10ms 一次（跟随通信节拍），再高没有意义，
 *  因为 DGUS 的 UI 刷新周期本身就是 15~16.7ms。
 *
 *  【当前阶段不调用】原因见 VariableManagerInit 末尾的说明。
 *----------------------------------------------------------------------------*/
void VmFlushReport(void)
{
	sys_write_vp(VM_REPORT_BASE, (u8 *)s_u16Report, VM_REPORT_WORDS);
}


const u8 *VmReportBuffer(void)
{
	return (const u8 *)s_u16Report;
}


/*------------------------------------------------------------------------------
 *  直接从 VP 读上报区
 *
 *  【第三个参数是"字"，不是"字节"，而且这里读的是"连续字"】
 *  sys_read_vp(addr, buf, len) 一次读 len 个**连续**的 VP 字（len 字 = 2*len 字节）。
 *  注意：现场的地址是偶数递增的（0x1500/0x1502/0x1504…），
 *  读到的 buf 却是连续的 VP 字，两者不是一回事：
 *
 *      buf[0..1] = VP 0x1500    <- 槽 0
 *      buf[2..3] = VP 0x1501    <- 空置的保留字
 *      buf[4..5] = VP 0x1502    <- 槽 1
 *      buf[6..7] = VP 0x1503    <- 空置
 *      ...
 *
 *  所以调用方要按"每 4 字节取前 2 字节"来挑，不能直接把 buf 连续切片
 *  当 5 个槽发出去（那样会整体错位一格）。详见 DeviceHandler.c 的 SendReply。
 *
 *  传 5 表示读 5 个字 = 10 字节 = 只覆盖 0x1500-0x1504（槽 0 到槽 2）。
 *  要覆盖 5 个槽必须传 10（20 字节，0x1500-0x1509）。
 *  最容易犯的错是把字节数传进去：传 10 当"10 字节"用，实际读了 20 字节。
 *
 *  【读到的就是 VP 里的原始大端字节流】
 *  sys_read_vp 内部按 DATA3/DATA2、DATA1/DATA0 的顺序往 buf 里塞，
 *  高字节在前，与帧要求的顺序完全一致，不需要再交换。
 *  这一点和 STM32（小端）相反，那边必须手工拆字节。
 *
 *  【本函数会被串口中断打断，为什么安全】
 *  UART2 的 ISR 只读 SBUF 并推进协议状态机，不碰 RAMMODE/DATA/APP_EN，
 *  所以不会破坏正在进行的总线搬运。这是 sys.c 里"中断里不碰 VP"那条
 *  铁律的另一面：只要中断侧不碰，主程序侧就可以放心搬。
 *----------------------------------------------------------------------------*/
void VmReadReport(u8 *pBuf, u8 u8Words)
{
	if (u8Words > VM_REPORT_WORDS)
	{
		u8Words = VM_REPORT_WORDS;		/* 越界保护：最多读到上报区末尾 */
	}

	sys_read_vp(VM_REPORT_BASE, pBuf, (u16)u8Words);
}


/*==============================================================================
 *  命令区
 *============================================================================*/

u16 VmCmdGet(u8 u8Index)
{
	if (u8Index >= VM_CMD_WORDS)
	{
		return 0;
	}
	return s_u16Cmd[u8Index];
}


void VmCmdSet(u8 u8Index, u16 u16Value)
{
	if (u8Index >= VM_CMD_WORDS)
	{
		return;
	}
	s_u16Cmd[u8Index] = u16Value;
}


void VmFlushCmd(void)
{
	sys_write_vp(VM_CMD_BASE, (u8 *)s_u16Cmd, VM_CMD_WORDS);
}


const u8 *VmCmdBuffer(void)
{
	return (const u8 *)s_u16Cmd;
}
