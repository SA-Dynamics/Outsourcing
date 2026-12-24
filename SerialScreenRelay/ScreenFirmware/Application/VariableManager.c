#include "VariableManager.h"
#include "sys.h"

/*==============================================================================
 *  VariableManager.c  ——  HMI 变量地址契约与底层 VP 读写
 *============================================================================*/

void VariableManagerInit(void)
{
	/* 当前阶段不维护影子缓存；HMI 初值由组态工程负责，
	 * 配置区由 ConfigManagerInit 从上电 Flash 拉取后覆盖。 */
}


/*------------------------------------------------------------------------------
 *  读 0x1500~0x1508 共 9 个字（一次总线占用搬完）
 *----------------------------------------------------------------------------*/
void VmReadStatusArea(u8 *pBuf)
{
	sys_read_vp(VM_STATUS_BASE, pBuf, VM_STATUS_SPAN_WORDS);
}


/*------------------------------------------------------------------------------
 *  写一个点位状态到 VP 0x3500 + idx*2
 *  第三参数是字数：1 字 = 2 字节；u16 在 C51 中就是高字节在前。
 *----------------------------------------------------------------------------*/
void VmWriteInputPoint(u8 u8Index, u8 u8Value)
{
	static idata u16 s_u16Val;

	if (u8Index >= VM_INPUT_COUNT)
	{
		return;
	}

	s_u16Val = (u16)u8Value;
	sys_write_vp((u16)(VM_INPUT_BASE + (u16)u8Index * 2U),
	             (u8 *)&s_u16Val, 1);
}


/*------------------------------------------------------------------------------
 *  写运行上报到 VP 0x3510 + idx*2（idx = 0~5）
 *----------------------------------------------------------------------------*/
void VmWriteReportValue(u8 u8Index, u16 u16Value)
{
	static idata u16 s_u16Val;

	if (u8Index >= VM_REPORT_COUNT)
	{
		return;
	}

	s_u16Val = u16Value;
	sys_write_vp((u16)(VM_REPORT_BASE + (u16)u8Index * 2U),
	             (u8 *)&s_u16Val, 1);
}


void VmWriteBallAnim(u16 u16Value)
{
	static idata u16 s_u16Val;

	s_u16Val = u16Value;
	sys_write_vp(VM_BALL_ANIM_VP, (u8 *)&s_u16Val, 1);
}


/* 0x1602 与 0x1604 内容相同，分别写（中间 0x1603 保留不动） */
void VmWriteStatusBits(u16 u16Bits)
{
	static idata u16 s_u16Val;

	s_u16Val = u16Bits;
	sys_write_vp(VM_STATUS_EN_VP, (u8 *)&s_u16Val, 1);
	sys_write_vp(VM_STATUS_CN_VP, (u8 *)&s_u16Val, 1);
}


void VmWriteLinkLost(u8 u8Lost)
{
	static idata u16 s_u16Val;

	s_u16Val = (u8Lost != 0) ? 1 : 0;
	sys_write_vp(VM_LINK_LOST_VP, (u8 *)&s_u16Val, 1);
}


void VmWriteStateCode(u8 u8StateCode)
{
	static idata u16 s_u16Val;

	s_u16Val = (u16)u8StateCode;
	sys_write_vp(VM_STATE_CODE_VP, (u8 *)&s_u16Val, 1);
}


void VmReadRtc(u8 *pBuf8)
{
	if (pBuf8 == 0)
	{
		return;
	}
	sys_read_vp(VM_RTC_SYS_VP, pBuf8, 4);
}


/*------------------------------------------------------------------------------
 *  配置区地址映射
 *      0~12  -> 0x2002 + idx*2   （0x2002~0x201A）
 *      13    -> 0x2030
 *      14    -> 0x2032
 *      15    -> 0x2036
 *----------------------------------------------------------------------------*/
u16 VmConfigAddr(u8 u8Index)
{
	if (u8Index < VM_CONFIG_CLEAN_COUNT)
	{
		return (u16)(VM_CONFIG_CLEAN_BASE + (u16)u8Index * 2U);
	}

	if (u8Index == 13U)
	{
		return 0x2030;
	}
	if (u8Index == 14U)
	{
		return 0x2032;
	}
	if (u8Index == 15U)
	{
		return 0x2036;
	}

	return 0;
}


u16 VmReadConfigValue(u8 u8Index)
{
	static idata u16 s_u16Val;
	u16 u16Addr;

	if (u8Index >= VM_CONFIG_COUNT)
	{
		return 0;
	}

	u16Addr = VmConfigAddr(u8Index);
	if (u16Addr == 0)
	{
		return 0;
	}

	sys_read_vp(u16Addr, (u8 *)&s_u16Val, 1);
	return s_u16Val;
}


void VmWriteConfigValue(u8 u8Index, u16 u16Value)
{
	u16 u16Addr;

	if (u8Index >= VM_CONFIG_COUNT)
	{
		return;
	}

	u16Addr = VmConfigAddr(u8Index);
	if (u16Addr == 0)
	{
		return;
	}

	sys_write_vp(u16Addr, (u8 *)&u16Value, 1);
}


void VmClearSaveFlag(void)
{
	static idata u8 s_au8Zero[2];

	s_au8Zero[0] = 0;
	s_au8Zero[1] = 0;
	sys_write_vp(VM_SAVE_FLAG_VP, s_au8Zero, 1);
}
