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

	VmFlushReport();
	VmFlushCmd();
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
 *  16 个字 = 32 字节，sys_write_vp 内部走"整双字批量写"路径，
 *  一次总线占用就搬完，不会让 GUI 刷新掉帧。
 *  调用频率建议 <= 每 10ms 一次（跟随通信节拍），再高没有意义，
 *  因为 DGUS 的 UI 刷新周期本身就是 15~16.7ms。
 *----------------------------------------------------------------------------*/
void VmFlushReport(void)
{
	sys_write_vp(VM_REPORT_BASE, (u8 *)s_u16Report, VM_REPORT_WORDS);
}


const u8 *VmReportBuffer(void)
{
	return (const u8 *)s_u16Report;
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
